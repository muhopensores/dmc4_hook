#include "Clones.hpp"
#include "Devil4.hpp"
#include "OwnObject.hpp"
#include "PlayerShells.hpp"
#include "PlayerTypes.hpp"
#include "PlayerClasses.hpp"
#include "uPlayer.hpp"
#include "sUnit.hpp"
#include "FrameHooks.hpp"
#include "../mods/CharSwitcher.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <memory>
#include <vector>

#undef naked
#define naked __declspec(naked)

namespace clones {
namespace {

constexpr int kLinePlayer = 13;
constexpr uintptr_t kInputTickAt = 0x7A7EA2;   // uPlayer::main, after `call uPlayer::cInterface::update` (edi = player)
// uPlayer +0x1405, co-op's control number (cPeripheral padding no game code reads; Coop / CoopPads / netplay find
// "player N" by it, 0 = player 1): a clone is no player, so none. With the constructor's 0 every clone counted as player 1
// wherever a unit is matched by it (a clone taken for player 1 online, "p0 is doppel again", 2026-12-13); values of
// kMaxPlayers and up map to no player there (CoopPads control_of). Not 0xFF: CoopPads' keyboard owner byte uses it for
// "nobody", and a clone at 0xFF took the keyboard's input then
constexpr uintptr_t kControlNumber = 0x1405;
constexpr uint8_t kNoControl = 0xFE;

template <typename T> T& at(uintptr_t p, uintptr_t off) { return *reinterpret_cast<T*>(p + off); }

struct Tick {
    InputTick fn;
    void* user;
};
std::vector<Tick> g_ticks;
std::unique_ptr<FunctionHook> g_hook;
uintptr_t g_ret = 0;

void despawn_now(uintptr_t clone);

void __stdcall input_tick(uintptr_t pl) {
    if (const uintptr_t owner = own_object::clone_owner(pl)) {
        // its owner went first (a co-op player dropped, a despawn order): it goes too, before anything reads the owner
        if (!devil4_sdk::check_exists_in_moveline((void*)owner, kLinePlayer)) {
            despawn_now(pl);
            return;
        }
        float pos[3], yaw = 0.0f;
        if (own_object::take_clone_place(pl, pos, &yaw)) {   // its first tick after setup: beside its owner
            for (int i = 0; i < 3; ++i) at<float>(pl, 0x30 + 4 * i) = pos[i];   // uCoord::mPos
            at<float>(pl, 0x170C) = yaw;                                        // the turn's target and now
            at<float>(pl, 0x1710) = yaw;
        }
        at<uint8_t>(pl, 0x150B) = 1;   // mIsInvincible: uPlayer::isNoDamage
        at<uint8_t>(pl, kControlNumber) = kNoControl;   // kept so, should anything write it
        // it locks onto what its owner holds (its own pick, from its place and facing, often took another enemy; the
        // user, 2026-12-12): a held lock is kept by updateLockOn, which only picks when none is held
        const uPlayer* owner_player = reinterpret_cast<const uPlayer*>(owner);
        uPlayer* clone_player = reinterpret_cast<uPlayer*>(pl);
        clone_player->mLockOn.isLockOn = owner_player->mLockOn.isLockOn;
        clone_player->mLockOn.pTarget = owner_player->mLockOn.pTarget;
        clone_player->mLockOn.pParent = owner_player->mLockOn.pParent;
    }
    for (const Tick& t : g_ticks) t.fn(pl, t.user);
}

// 8 bytes `movq xmm0, qword ptr [edi+141Ch]` replaced; the trampoline runs them and goes on at 0x7A7EAA. The callbacks
// are C++: the xmm registers are kept around them.
naked void detour() {
    __asm {
        pushad
        sub esp, 0x80
        movdqu [esp], xmm0
        movdqu [esp + 0x10], xmm1
        movdqu [esp + 0x20], xmm2
        movdqu [esp + 0x30], xmm3
        movdqu [esp + 0x40], xmm4
        movdqu [esp + 0x50], xmm5
        movdqu [esp + 0x60], xmm6
        movdqu [esp + 0x70], xmm7
        push edi
        call input_tick
        movdqu xmm0, [esp]
        movdqu xmm1, [esp + 0x10]
        movdqu xmm2, [esp + 0x20]
        movdqu xmm3, [esp + 0x30]
        movdqu xmm4, [esp + 0x40]
        movdqu xmm5, [esp + 0x50]
        movdqu xmm6, [esp + 0x60]
        movdqu xmm7, [esp + 0x70]
        add esp, 0x80
        popad
        jmp dword ptr [g_ret]
    }
}

bool install() {
    if (g_hook) return true;
    auto h = std::make_unique<FunctionHook>(kInputTickAt, (void*)&detour);
    if (!h->create()) {
        spdlog::error("Clones: no hook at {:x} (the input tick)", kInputTickAt);
        return false;
    }
    g_ret = h->get_original();
    g_hook = std::move(h);
    return true;
}

// its shells end, then cUnit::kill (vtable 12: the unit goes at the move line's next pass)
void despawn_now(uintptr_t clone) {
    // f = the netplay session tick (frame_hooks::tick_frame, -1 offline): lines up with netplay's save / load lines
    spdlog::info("Clones: despawn {:x} (owner {:x}) f{}", clone, own_object::clone_owner(clone), frame_hooks::tick_frame());
    uint32_t shells[64];
    const int count = player_shells::list(-1, clone, shells, 64);
    for (int index = 0; index < count; ++index) player_shells::end(shells[index]);
    using Kill = void(__fastcall*)(uintptr_t, void*);
    reinterpret_cast<Kill>((*reinterpret_cast<const uintptr_t* const*>(clone))[12])(clone, nullptr);
}

} // namespace

uintptr_t spawn(uintptr_t owner, const float* pos3, float yaw) {
    if (!owner || own_object::form(owner) < 0) return 0;   // own-object players only, set up
    void* u = player_types::make(player_types::of(owner));
    if (!u) return 0;
    own_object::mark_clone((uintptr_t)u, owner, pos3, yaw);
    at<uint8_t>((uintptr_t)u, kControlNumber) = kNoControl;   // no player's control number
    // no CharSwitcher::external_spawn_requested: its setGameSystem detour skips own-object clones before it reads the
    // flag, so the flag set here was never cleared, and the next real player (a Bloody Palace floor's new player 1)
    // took it: sMediator's player stayed null and every reader crashed (cPeripheral::update 0x7AFEDB,
    // uDevilCamera::checkPlayerJumpPoint 0x532439; a friend's report, 2026-12-15)
    // a clone runs its owner's code on its owner's line, whose units tick on job threads side by side: that code (the
    // plugins' and ours) was written for one player at a time, and an owner moves his clones about. One after another from
    // here on (nothing sets the bit again; one player alone loses nothing by it)
    if (sUnit* units = devil4_sdk::get_sUnit()) units->mMoveLine[kLinePlayer].mParallel = 0;
    devil4_sdk::sUnit_spawn(u, kLinePlayer);
    spdlog::info("Clones: spawn {:x} of {:x} f{}", (uintptr_t)u, owner, frame_hooks::tick_frame());
    return (uintptr_t)u;
}

bool alive(uintptr_t clone) {
    return clone && devil4_sdk::check_exists_in_moveline((void*)clone, kLinePlayer) && own_object::clone_owner(clone);
}

void despawn(uintptr_t clone) {
    if (alive(clone)) despawn_now(clone);
}

// any actor may be asked (the push test): only a class object (known by its vtable) is read further
uintptr_t owner_of(uintptr_t unit) {
    return unit && player_classes::fields(unit) ? own_object::clone_owner(unit) : 0;
}

bool add_input_tick(InputTick fn, void* user) {
    if (!fn || !install()) return false;
    g_ticks.push_back({fn, user});
    return true;
}

} // namespace clones
