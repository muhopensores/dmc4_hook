#include "BlownRate.hpp"
#include "../utility/FunctionHook.hpp"
#include "Rollback.hpp"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#undef naked
#define naked __declspec(naked)

namespace blown_rate {
namespace {
// the entry of an .atk (entries = cAttackStatus*[num], each +0xC kAttackStatus*) a group's attack status (+0xFC) is: by
// pointer, else by content: plugin API attack_sphere's shells read the entry into a kAttackStatus of their own, and by
// pointer alone neither its ATKX slow nor its blown rate ever applied (Ryu's Wind Path kick and Izuna launch,
// 2026-12-16). -1 = none
int entry_index(const uintptr_t* entries, int num, uintptr_t src) {
    for (int i = 0; i < num; ++i) {
        if (entries[i] && *(const uintptr_t*)(entries[i] + 0x0C) == src) return i;
    }
    for (int i = 0; i < num; ++i) {
        const uintptr_t status = entries[i] ? *(const uintptr_t*)(entries[i] + 0x0C) : 0;
        if (status && std::memcmp((const void*)status, (const void*)src, 0x58) == 0) return i;   // an entry's 0x58 bytes
    }
    return -1;
}
} // namespace

namespace {

struct Rate {
    std::string path;   // lower case, backslashes
    int entry;
    float rate;
};
std::vector<Rate> g_rates;   // set by character files (game thread, at a class's make)

// The rate each enemy took from its last blown hit (SE's uDamage::mBlownSpeedYRate), 1.0 = no slot. Keyed by the
// defending actor, which the launch states have; the uDamage clears it when uDamage::init runs for a new enemy.
struct Slot {
    uintptr_t actor;
    uintptr_t damage;
    float rate;
    uint32_t pad;
};
constexpr int kSlots = 64;
Slot g_slots[kSlots];
uint32_t g_next;   // the slot a new enemy takes when none is free (the oldest by turn)

std::string norm(const char* p) {
    std::string s = p ? p : "";
    for (char& c : s) {
        c = c == '/' ? '\\' : (char)std::tolower((unsigned char)c);
    }
    return s;
}

// The .atk's own copy of SE's members: the "ATKX" block after the entries (Vibed/RE/blown_speed_rate.md "In the .atk").
// The game's loader 0x464930 reads the whole file into rAttackStatusData +0x6C and walks only the header's count (u16 at
// +6) of 0x58-byte entries from +8, so a block after them is kept and ignored. Block: "ATKX", u16 version (1), u16 count,
// u32 record size (0x14), then a record per entry: f32 mSlowRate, s32 mSlowTimer, s32 mClothDam, f32 mBlownSpdYRate, u8
// mEm12NoCounter, 3 pad. cResource +0x50 = the file's size.
bool file_rate(uintptr_t atk, int index, float& rate) {
    const uint8_t* buf = *(const uint8_t* const*)(atk + 0x6C);
    const uint32_t size = *(const uint32_t*)(atk + 0x50);
    if (!buf || size < 8) {
        return false;
    }
    const uint32_t tail = 8 + *(const uint16_t*)(buf + 6) * 0x58u;
    if (size < tail + 12 || std::memcmp(buf + tail, "ATKX", 4) != 0) {
        return false;
    }
    const uint16_t version = *(const uint16_t*)(buf + tail + 4), n = *(const uint16_t*)(buf + tail + 6);
    const uint32_t stride = *(const uint32_t*)(buf + tail + 8);
    if (version < 1 || stride < 0x10 || stride > 0x100 || index < 0 || index >= n ||
        (uint64_t)size < (uint64_t)tail + 12 + (uint64_t)n * stride) {
        return false;
    }
    rate = *(const float*)(buf + tail + 12 + (uint32_t)index * stride + 0x0C);
    return rate >= 0.0f && rate < 100.0f;
}

// the rate of the hit's attack entry: the group's source entry (cCollisionGroup +0xFC mpAttackStatusSrc) found in its
// collision manager's .atk (group +0x98 mpCollisionMgr; manager +0x28C the rAttackStatusData uCollisionMgr::init
// 0x50BDD0 keeps; rAttackStatusData +0x60 mNum, +0x64 cAttackStatus**, each +0xC kAttackStatus*; cResource path +0x04)
float rate_of(uintptr_t group) {
    if (!group) {
        return 1.0f;
    }
    const uintptr_t src = *(const uintptr_t*)(group + 0xFC);
    const uintptr_t mgr = *(const uintptr_t*)(group + 0x98);
    const uintptr_t atk = mgr ? *(const uintptr_t*)(mgr + 0x28C) : 0;
    if (!src || !atk) {
        return 1.0f;
    }
    const int num = *(const int*)(atk + 0x60);
    const uintptr_t* entries = *(const uintptr_t* const*)(atk + 0x64);
    if (!entries || num <= 0 || num > 4096) {
        return 1.0f;
    }
    const int index = entry_index(entries, num, src);
    if (index < 0) {
        return 1.0f;
    }
    char path[65];
    std::memcpy(path, (const char*)(atk + 0x04), 64);
    path[64] = 0;
    const std::string p = norm(path);
    for (const Rate& r : g_rates) {   // a character file's <attack> wins
        if (r.entry == index && r.path == p) {
            return r.rate;
        }
    }
    float rate = 1.0f;
    return file_rate(atk, index, rate) ? rate : 1.0f;
}

void __stdcall capture(uintptr_t group, uintptr_t enemy, uintptr_t damage) {
    if (!enemy) {
        return;
    }
    const float rate = rate_of(group);
    Slot* free_slot = nullptr;
    for (Slot& s : g_slots) {
        if (s.actor == enemy) {
            if (rate == 1.0f) {
                s = Slot{};
            } else {
                s.rate = rate;
                s.damage = damage;
            }
            return;
        }
        if (!s.actor && !free_slot) {
            free_slot = &s;
        }
    }
    if (rate == 1.0f) {
        return;
    }
    if (!free_slot) {
        free_slot = &g_slots[g_next++ % kSlots];
    }
    *free_slot = Slot{enemy, damage, rate, 0};
}

void __stdcall forget(uintptr_t damage) {   // uDamage::init: a new enemy starts at 1.0, as SE's init sets it
    for (Slot& s : g_slots) {
        if (s.damage == damage) {
            s = Slot{};
        }
    }
}

// ---- the hooks ----
uintptr_t ret_capture, ret_init;

// uDamage::calc 0x51C46F, the blown branch (`cmp byte [esi+99h], 0` = mResetBlownReq, then blownMessage): esi = the
// uDamage, ebx = the attack's cCollisionGroup, [esp+0Ch] = the defending actor (blownMessage's this)
naked void detour_capture() {
    __asm {
        cmp byte ptr [esi+0x99], 0
        jne skip
        pushad
        pushfd
        sub esp, 0x80
        movdqu [esp], xmm0
        movdqu [esp+0x10], xmm1
        movdqu [esp+0x20], xmm2
        movdqu [esp+0x30], xmm3
        movdqu [esp+0x40], xmm4
        movdqu [esp+0x50], xmm5
        movdqu [esp+0x60], xmm6
        movdqu [esp+0x70], xmm7
        push esi                              // damage
        push dword ptr [esp+0x80+0x24+0x0C+4] // enemy: the original [esp+0Ch] (0x80 xmm, 0x24 pushad + flags, the push)
        push ebx                              // group
        call capture
        movdqu xmm0, [esp]
        movdqu xmm1, [esp+0x10]
        movdqu xmm2, [esp+0x20]
        movdqu xmm3, [esp+0x30]
        movdqu xmm4, [esp+0x40]
        movdqu xmm5, [esp+0x50]
        movdqu xmm6, [esp+0x60]
        movdqu xmm7, [esp+0x70]
        add esp, 0x80
        popfd
        popad
    skip:
        jmp dword ptr [ret_capture]
    }
}

// uDamage::init 0x51B6D0 (this = eax), at its entry: nothing in xmm is live
naked void detour_init() {
    __asm {
        pushad
        pushfd
        push eax
        call forget
        popfd
        popad
        jmp dword ptr [ret_init]
    }
}

// [actor + offset] *= the actor's rate, if it has one. Args on the stack: actor, then offset (ret 8); every register,
// the flags and the x87 stack kept (xmm7 saved).
naked void scale() {
    __asm {
        pushfd
        push eax
        push ecx
        push edx
        sub esp, 16
        movdqu [esp], xmm7
        mov edx, [esp+36]          // actor (16 xmm7 + 12 regs + 4 flags + 4 return)
        lea ecx, g_slots
        mov eax, 64                // kSlots
    next_slot:
        cmp [ecx], edx
        je found
        add ecx, 16
        dec eax
        jnz next_slot
        jmp done
    found:
        mov eax, [esp+40]          // offset
        movss xmm7, dword ptr [edx+eax]
        mulss xmm7, dword ptr [ecx+8]
        movss dword ptr [edx+eax], xmm7
    done:
        movdqu xmm7, [esp]
        add esp, 16
        pop edx
        pop ecx
        pop eax
        popfd
        ret 8
    }
}

// One stub per launch store: hooked on the instruction after it (the trampoline runs that one), the enemy in esi or ebx.
#define SITE(name, reg, off)                          \
    uintptr_t ret_##name;                             \
    naked void site_##name() {                        \
        __asm push off                                \
        __asm push reg                                \
        __asm call scale                              \
        __asm jmp dword ptr [ret_##name]              \
    }

SITE(em000, esi, 0x1B44)   // uEm000Base::damageHighTime sub_5503F0: mVel2.y stored at 0x550494
SITE(em005, esi, 0xEC4)    // uEm005::dmgHighTime 0x56E310: vel.y at 0x56E40E (after the rotation)
SITE(em008, esi, 0x1FD4)   // uEm008_009Base::damageHighTime sub_58E950: mVel2.y at 0x58E9E7
SITE(em010, ebx, 0xEC4)    // uEm010::damageHighTime sub_5A9980: vel.y at 0x5A9A4F
SITE(em010d, ebx, 0xEC4)   // uEm010::dieHighTime 0x5AA110: 0x5AA238
SITE(em011, esi, 0xEC4)    // uEm011::damageHighTime 0x5C1520: 0x5C1847
SITE(em011o, esi, 0xEC4)   // uEm011::damageHighTimeOut sub_5C1880: 0x5C1939 (before its yaw turn, which keeps y)
SITE(em012, ebx, 0xEC4)    // uEm012::damageHighTime 0x5D6480: 0x5D6583
SITE(em013, esi, 0xEC4)    // uEm013 die blown (main case 0x23) sub_5EAD00: 0x5EB0CA, after the rotation
SITE(em017, esi, 0x81E4)   // uEm017::dmgHighTime sub_628CC0: mVel2.y at 0x628D86 (copied to vel.y later)
SITE(em029, ebx, 0xEC4)    // uEm029::dmgHighTime sub_6FFF20: 0x6FFFE4
SITE(em030, ebx, 0xEC4)    // uEm030::dmgHighTime sub_70AE70: 0x70AF34
SITE(em035, esi, 0xEC4)    // uEm035::damageHighTime sub_71EDF0: the join after 0x71EF38 / the x1.3 store 0x71EF79

struct Site {
    uintptr_t at;   // the instruction after the store (em035: the join of its two stores)
    void (*detour)();
    uintptr_t* ret;
    const char* what;
};
const Site kSites[] = {
    {0x55049C, &site_em000, &ret_em000, "em000 base"},   {0x56E416, &site_em005, &ret_em005, "em005"},
    {0x58E9EF, &site_em008, &ret_em008, "em008 / 009"},  {0x5A9A55, &site_em010, &ret_em010, "em010"},
    {0x5AA23E, &site_em010d, &ret_em010d, "em010 die"},  {0x5C184F, &site_em011, &ret_em011, "em011"},
    {0x5C1941, &site_em011o, &ret_em011o, "em011 out"},  {0x5D6589, &site_em012, &ret_em012, "em012"},
    {0x5EB0D2, &site_em013, &ret_em013, "em013 die"},    {0x628D8E, &site_em017, &ret_em017, "em017"},
    {0x6FFFEA, &site_em029, &ret_em029, "em029"},        {0x70AF3A, &site_em030, &ret_em030, "em030"},
    {0x71EF8A, &site_em035, &ret_em035, "em035"},
};

std::vector<std::unique_ptr<FunctionHook>> g_hooks;
int g_installed = 0;   // 0 not tried, 1 in, -1 failed

bool hook(uintptr_t at, void* detour, uintptr_t* ret, const char* what) {
    auto h = std::make_unique<FunctionHook>(at, detour);
    if (!h->create()) {
        spdlog::error("BlownRate: no hook at {:x} ({})", at, what);
        return false;
    }
    *ret = h->get_original();
    g_hooks.push_back(std::move(h));
    return true;
}

} // namespace

bool install() {
    if (g_installed) {
        return g_installed > 0;
    }
    bool ok = hook(0x51C46F, (void*)&detour_capture, &ret_capture, "uDamage::calc blown branch") &&
              hook(0x51B6D0, (void*)&detour_init, &ret_init, "uDamage::init");
    if (ok) {
        int sites = 0;
        for (const Site& s : kSites) {
            sites += hook(s.at, (void*)s.detour, s.ret, s.what) ? 1 : 0;
        }
        spdlog::info("BlownRate: capture in, {} of {} launch sites", sites, (int)(sizeof kSites / sizeof kSites[0]));
        // rollback netplay: the rates enemies took go with the frames
        rollback::add_range("BlownRate enemies", g_slots, sizeof g_slots);
        rollback::add_range("BlownRate turn", &g_next, sizeof g_next);
    }
    g_installed = ok ? 1 : -1;
    return ok;
}

bool atkx_slow(uintptr_t group, float& rate, int& timer) {
    if (!group) {
        return false;
    }
    const uintptr_t src = *(const uintptr_t*)(group + 0xFC);
    const uintptr_t mgr = *(const uintptr_t*)(group + 0x98);
    const uintptr_t atk = mgr ? *(const uintptr_t*)(mgr + 0x28C) : 0;
    if (!src || !atk) {
        return false;
    }
    const int num = *(const int*)(atk + 0x60);
    const uintptr_t* entries = *(const uintptr_t* const*)(atk + 0x64);
    if (!entries || num <= 0 || num > 4096) {
        return false;
    }
    const int index = entry_index(entries, num, src);
    const uint8_t* buf = *(const uint8_t* const*)(atk + 0x6C);
    const uint32_t size = *(const uint32_t*)(atk + 0x50);
    if (index < 0 || !buf || size < 8) {
        return false;
    }
    const uint32_t tail = 8 + *(const uint16_t*)(buf + 6) * 0x58u;
    if (size < tail + 12 || std::memcmp(buf + tail, "ATKX", 4) != 0) {
        return false;
    }
    const uint16_t version = *(const uint16_t*)(buf + tail + 4), n = *(const uint16_t*)(buf + tail + 6);
    const uint32_t stride = *(const uint32_t*)(buf + tail + 8);
    if (version < 1 || stride < 0x10 || stride > 0x100 || index >= n ||
        (uint64_t)size < (uint64_t)tail + 12 + (uint64_t)n * stride) {
        return false;
    }
    const uint8_t* rec = buf + tail + 12 + (uint32_t)index * stride;   // f32 mSlowRate, s32 mSlowTimer, ...
    rate = *(const float*)rec;
    timer = *(const int32_t*)(rec + 4);
    return rate >= 0.0f && rate < 100.0f;
}

void set(const char* atk_path, int entry, float rate) {
    if (!atk_path || entry < 0) {
        return;
    }
    const std::string p = norm(atk_path);
    auto it = std::find_if(g_rates.begin(), g_rates.end(), [&](const Rate& r) { return r.entry == entry && r.path == p; });
    if (rate == 1.0f) {
        if (it != g_rates.end()) {
            g_rates.erase(it);
        }
        return;
    }
    if (it != g_rates.end()) {
        it->rate = rate;
    } else {
        g_rates.push_back({p, entry, rate});
    }
    install();
}

} // namespace blown_rate
