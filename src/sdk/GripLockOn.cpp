#include "GripLockOn.hpp"
#include "PlayerTypes.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <map>
#include <memory>

#undef naked
#define naked __declspec(naked)

namespace grip_lockon {
namespace {

constexpr uintptr_t kCheckLenArea = 0x4510BC;   // cmp byte [eax+28h], 1 / jnz refuse (6 bytes)
constexpr uintptr_t kCheckLenRange = 0x4510C2;  // the snatch range test
constexpr uintptr_t kCheckLenRefuse = 0x45106E; // xor al, al / ret
constexpr uintptr_t kBasePlayerId = 0x88FBA0;   // mov esi, 1 / cmp [ecx+1494h], esi / jnz skip (11 bytes)
constexpr uintptr_t kBaseSaveBit = 0x88FBB1;    // call uPlayer::checkAtckBit (ecx player, esi 1)
constexpr uintptr_t kBaseSeal = 0x88FBBE;       // the mSealSnatchJump test after it
constexpr uintptr_t kBaseSkip = 0x8901A6;       // the pad stays asleep
constexpr uintptr_t kMediator = 0xE558B8;       // sMediator*, +0x24 = mpPlayer
constexpr uintptr_t kSnatching = 0x88E2C0;      // bool __usercall(player@eax): action 12 and attack 3
constexpr uintptr_t kSnatchingInline = 0x88EF16; // the same test inline, player in edi (14 bytes, two jnz)
constexpr uintptr_t kSnatchStart = 0x88EF28;    // the grip's snatch state 1
constexpr uintptr_t kSnatchNot = 0x88EF53;
constexpr uintptr_t kAction = 0x14F0;

std::map<int, int> g_characters;   // character -> its snatch action (-1 none)
std::unique_ptr<FunctionHook> g_check_len, g_base, g_snatching, g_snatching_inline;
int g_installed = 0;   // 0 not tried, 1 in, -1 failed

extern "C" int __cdecl mediator_player_allowed() {
    const uintptr_t mediator = *reinterpret_cast<const uintptr_t*>(kMediator);
    return mediator && allowed(*reinterpret_cast<const uintptr_t*>(mediator + 0x24)) ? 1 : 0;
}
extern "C" int __cdecl player_allowed(uintptr_t player) { return allowed(player) ? 1 : 0; }
// Nero's snatch, or an allowed character's own snatch action
extern "C" int __cdecl player_snatching(uintptr_t player) {
    if (!player) return 0;
    const int action = *reinterpret_cast<const int*>(player + kAction);
    if (action == 12 && *reinterpret_cast<const int*>(player + 0x1564) == 3) return 1;
    const auto it = g_characters.find(player_types::of(player));
    return it != g_characters.end() && it->second >= 0 && action == it->second ? 1 : 0;
}

uintptr_t check_len_range = kCheckLenRange, check_len_refuse = kCheckLenRefuse;
uintptr_t base_save_bit = kBaseSaveBit, base_seal = kBaseSeal, base_skip = kBaseSkip;
uintptr_t snatch_start = kSnatchStart, snatch_not = kSnatchNot;
uint8_t s_xmm[128];   // the snatch tests keep every xmm register across the C call
float s_xmm1 = 0.0f;   // checkLen keeps the target's distance in xmm1 across the call
int s_result = 0;

// at 0x4510BC: eax = the mission area object, xmm1 = the target's distance (live), nothing else needed
naked void detour_check_len() {
    __asm {
        cmp byte ptr [eax+28h], 1
        je allow
        movss s_xmm1, xmm1
        pushad
        call mediator_player_allowed
        mov s_result, eax
        popad
        movss xmm1, s_xmm1
        cmp s_result, 0
        jne allow
        jmp dword ptr [check_len_refuse]
    allow:
        jmp dword ptr [check_len_range]
    }
}

// at 0x88FBA0: ecx = the player (non-null), edi = the pad
naked void detour_base() {
    __asm {
        mov esi, 1
        sub esp, 128
        movdqu [esp], xmm0
        movdqu [esp+16], xmm1
        movdqu [esp+32], xmm2
        movdqu [esp+48], xmm3
        movdqu [esp+64], xmm4
        movdqu [esp+80], xmm5
        movdqu [esp+96], xmm6
        movdqu [esp+112], xmm7
        pushad
        push ecx
        call player_allowed
        add esp, 4
        mov s_result, eax
        popad
        movdqu xmm0, [esp]
        movdqu xmm1, [esp+16]
        movdqu xmm2, [esp+32]
        movdqu xmm3, [esp+48]
        movdqu xmm4, [esp+64]
        movdqu xmm5, [esp+80]
        movdqu xmm6, [esp+96]
        movdqu xmm7, [esp+112]
        add esp, 128
        cmp s_result, 0
        jne allowed_player
        cmp [ecx+1494h], esi
        jne skip
        jmp dword ptr [base_save_bit]
    allowed_player:
        jmp dword ptr [base_seal]
    skip:
        jmp dword ptr [base_skip]
    }
}

// sub_88E2C0 replaced: player in eax, the answer in al
naked void detour_snatching() {
    __asm {
        movdqu xmmword ptr [s_xmm], xmm0
        movdqu xmmword ptr [s_xmm + 16], xmm1
        movdqu xmmword ptr [s_xmm + 32], xmm2
        movdqu xmmword ptr [s_xmm + 48], xmm3
        movdqu xmmword ptr [s_xmm + 64], xmm4
        movdqu xmmword ptr [s_xmm + 80], xmm5
        movdqu xmmword ptr [s_xmm + 96], xmm6
        movdqu xmmword ptr [s_xmm + 112], xmm7
        push ecx
        push edx
        push eax
        call player_snatching
        add esp, 4
        pop edx
        pop ecx
        movdqu xmm0, xmmword ptr [s_xmm]
        movdqu xmm1, xmmword ptr [s_xmm + 16]
        movdqu xmm2, xmmword ptr [s_xmm + 32]
        movdqu xmm3, xmmword ptr [s_xmm + 48]
        movdqu xmm4, xmmword ptr [s_xmm + 64]
        movdqu xmm5, xmmword ptr [s_xmm + 80]
        movdqu xmm6, xmmword ptr [s_xmm + 96]
        movdqu xmm7, xmmword ptr [s_xmm + 112]
        ret
    }
}

// at 0x88EF16: edi = the player (non-null), esi = the grip
naked void detour_snatching_inline() {
    __asm {
        movdqu xmmword ptr [s_xmm], xmm0
        movdqu xmmword ptr [s_xmm + 16], xmm1
        movdqu xmmword ptr [s_xmm + 32], xmm2
        movdqu xmmword ptr [s_xmm + 48], xmm3
        movdqu xmmword ptr [s_xmm + 64], xmm4
        movdqu xmmword ptr [s_xmm + 80], xmm5
        movdqu xmmword ptr [s_xmm + 96], xmm6
        movdqu xmmword ptr [s_xmm + 112], xmm7
        pushad
        push edi
        call player_snatching
        add esp, 4
        mov s_result, eax
        popad
        movdqu xmm0, xmmword ptr [s_xmm]
        movdqu xmm1, xmmword ptr [s_xmm + 16]
        movdqu xmm2, xmmword ptr [s_xmm + 32]
        movdqu xmm3, xmmword ptr [s_xmm + 48]
        movdqu xmm4, xmmword ptr [s_xmm + 64]
        movdqu xmm5, xmmword ptr [s_xmm + 80]
        movdqu xmm6, xmmword ptr [s_xmm + 96]
        movdqu xmm7, xmmword ptr [s_xmm + 112]
        cmp s_result, 0
        jne snatching
        jmp dword ptr [snatch_not]
    snatching:
        jmp dword ptr [snatch_start]
    }
}

bool install() {
    if (g_installed) return g_installed > 0;
    g_check_len = std::make_unique<FunctionHook>(kCheckLenArea, (void*)&detour_check_len);
    g_base = std::make_unique<FunctionHook>(kBasePlayerId, (void*)&detour_base);
    g_snatching = std::make_unique<FunctionHook>(kSnatching, (void*)&detour_snatching);
    g_snatching_inline = std::make_unique<FunctionHook>(kSnatchingInline, (void*)&detour_snatching_inline);
    if (!g_check_len->create() || !g_base->create() || !g_snatching->create() || !g_snatching_inline->create()) {
        spdlog::error("GripLockOn: a hook failed ({:x} / {:x} / {:x} / {:x})", kCheckLenArea, kBasePlayerId, kSnatching,
                      kSnatchingInline);
        g_check_len.reset();
        g_base.reset();
        g_snatching.reset();
        g_snatching_inline.reset();
        g_installed = -1;
        return false;
    }
    spdlog::info("GripLockOn: Grim Grips open to the allowed characters");
    g_installed = 1;
    return true;
}

} // namespace

bool allow(int character, int snatch_action) {
    if (character < 0) return false;
    g_characters[character] = snatch_action;
    return install();
}

bool allowed(uintptr_t player) {
    if (!player || g_characters.empty()) return false;
    return g_characters.count(player_types::of(player)) != 0;
}

} // namespace grip_lockon
