#include "KnockDirection.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <cmath>
#include <cstdint>
#include <memory>

#undef naked
#define naked __declspec(naked)

namespace knock_direction {
namespace {

constexpr uintptr_t kTypeRead = 0x4A9C1A;      // mov eax, [eax+0F4h] (the group's mBlownAngleType)
constexpr uintptr_t kAfterBranches = 0x4A9D59; // x / y / z in xmm0 / xmm3 / xmm1 -> stored, normalised
constexpr uintptr_t kGetAngle = 0xA32CC0;      // uCoord::getAngle(MtVector3* out), thiscall, returns out
constexpr uintptr_t kWorldPos = 0xD0;          // uCoord: the world matrix's translation (what type 0 subtracts)
constexpr uintptr_t kMediator = 0xE558B8;      // static_mediator_ptr: sMediator*, +0x24 = player 1
constexpr uintptr_t kMediatorPlayer1 = 0x24;

enum KnockType { kTowardPlayer = 2, kAwayUnlessInverted = 3, kTowardAttacker = 4, kAwayFromAttacker = 5 };

using GetAngle = float* (__thiscall*)(uintptr_t coord, float* out);

const float* world_pos(uintptr_t coord) { return reinterpret_cast<const float*>(coord + kWorldPos); }

// the direction for SE's types 2-5 (not normalised: the game does it)
extern "C" void __cdecl knock_vector(int knock_type, uintptr_t attacker, uintptr_t victim, float* out) {
    const float* attacker_pos = world_pos(attacker);
    const float* victim_pos = world_pos(victim);
    switch (knock_type) {
    case kTowardPlayer: {   // dmc4_hook's own 2 (the Lucifer air throw's pull, once mods/PullKnockback): toward player 1
        const uintptr_t mediator = *reinterpret_cast<const uintptr_t*>(kMediator);
        const uintptr_t player = mediator ? *reinterpret_cast<const uintptr_t*>(mediator + kMediatorPlayer1) : 0;
        const float* toward = player ? world_pos(player) : attacker_pos;
        for (int axis = 0; axis < 3; ++axis) {
            out[axis] = toward[axis] - victim_pos[axis];
        }
        return;
    }
    case kTowardAttacker:
        for (int axis = 0; axis < 3; ++axis) {
            out[axis] = attacker_pos[axis] - victim_pos[axis];
        }
        return;
    case kAwayUnlessInverted:
    case kAwayFromAttacker:
    default:
        for (int axis = 0; axis < 3; ++axis) {
            out[axis] = victim_pos[axis] - attacker_pos[axis];
        }
        return;
    }
}

uintptr_t ret_type_read;
uintptr_t after_branches = kAfterBranches;

// at 0x4A9C1A: eax = the attacking cCollisionGroup, ecx = the attacker's model (non-null here), edi = the victim; edx
// is free (the original writes it before reading it)
naked void detour_type_read() {
    __asm {
        mov edx, [eax+0xF4]
        cmp edx, 2
        jl original
        cmp edx, 5
        jg original
        push eax
        push ecx
        sub esp, 12            // the vector
        mov eax, esp
        push eax
        push edi
        push ecx
        push edx
        call knock_vector
        add esp, 16
        movss xmm0, [esp]
        movss xmm3, [esp+4]
        movss xmm1, [esp+8]
        add esp, 12
        pop ecx
        pop eax
        jmp dword ptr [after_branches]
    original:
        jmp dword ptr [ret_type_read]
    }
}

std::unique_ptr<FunctionHook> g_hook;
int g_installed = 0;   // 0 not tried, 1 in, -1 failed

} // namespace

bool install() {
    if (g_installed) {
        return g_installed > 0;
    }
    g_hook = std::make_unique<FunctionHook>(kTypeRead, (void*)&detour_type_read);
    if (!g_hook->create()) {
        spdlog::error("KnockDirection: no hook at {:x}", kTypeRead);
        g_hook.reset();
        g_installed = -1;
        return false;
    }
    ret_type_read = g_hook->get_original();
    spdlog::info("KnockDirection: SE's knock types 2-5 in");
    g_installed = 1;
    return true;
}

} // namespace knock_direction
