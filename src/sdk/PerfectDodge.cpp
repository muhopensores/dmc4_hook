#include "PerfectDodge.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <memory>
#include <type_traits>
#include <vector>

namespace perfect_dodge {
namespace {

constexpr uintptr_t kDamageMessage = 0x8057F0;   // uPlCmnShl000::damageMessage (vtable slot 36), thiscall, 2 args
constexpr uintptr_t kCreate = 0x805860;          // uPlCmnShl000::create(owner), cdecl
constexpr uintptr_t kOwner = 0x17B0;             // uPlCmnShl000: the player it watches for
constexpr uintptr_t kIsHit = 0x17B4;             // ... set by damageMessage on a touch
constexpr uintptr_t kAge = 0x1790;               // ... its age in frames (update adds m_delta_time; it dies at +0x1794)
constexpr uintptr_t kGroupManager = 0x98;        // cCollisionGroup::mpCollisionMgr
constexpr uintptr_t kReportActor = 0xD8;         // uCollisionMgr::mpReportActor

struct Entry {
    Listener listener;
    void* user;
};
std::vector<Entry> g_listeners;
std::unique_ptr<FunctionHook> g_hook;
int g_installed = 0;   // 0 not tried, 1 in, -1 failed

using DamageMessage = void(__fastcall*)(uintptr_t sensor, void* unused_edx, uintptr_t group, uint32_t argument);

uintptr_t attacker_of(uintptr_t group) {
    if (!group) return 0;
    const uintptr_t manager = *reinterpret_cast<const uintptr_t*>(group + kGroupManager);
    return manager ? *reinterpret_cast<const uintptr_t*>(manager + kReportActor) : 0;
}

void __fastcall detour_damage_message(uintptr_t sensor, void* unused_edx, uintptr_t group, uint32_t argument) {
    const bool was_hit = *reinterpret_cast<const uint8_t*>(sensor + kIsHit) != 0;
    g_hook->get_original<std::remove_pointer_t<DamageMessage>>()(sensor, unused_edx, group, argument);
    if (was_hit || *reinterpret_cast<const uint8_t*>(sensor + kIsHit) == 0) return;
    const uintptr_t player = *reinterpret_cast<const uintptr_t*>(sensor + kOwner);
    if (!player || *reinterpret_cast<const float*>(sensor + kAge) > kWindow) return;
    const uintptr_t attacker = attacker_of(group);
    for (const Entry& entry : g_listeners) entry.listener(player, attacker, entry.user);
}

} // namespace

bool install() {
    if (g_installed) return g_installed > 0;
    g_hook = std::make_unique<FunctionHook>(kDamageMessage, (void*)&detour_damage_message);
    if (!g_hook->create()) {
        spdlog::error("PerfectDodge: no hook at {:x}", kDamageMessage);
        g_hook.reset();
        g_installed = -1;
        return false;
    }
    g_installed = 1;
    return true;
}

bool add_listener(Listener listener, void* user) {
    if (!listener || !install()) return false;
    g_listeners.push_back({listener, user});
    return true;
}

bool spawn_sensor(uintptr_t player) {
    if (!player) return false;
    reinterpret_cast<void(__cdecl*)(uintptr_t)>(kCreate)(player);
    return true;
}

} // namespace perfect_dodge
