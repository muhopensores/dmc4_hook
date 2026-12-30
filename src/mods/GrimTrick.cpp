#include "GrimTrick.hpp"
#include "../sdk/BossMoves.hpp"
#include "../sdk/Devil4.hpp"
#include "../sdk/GripLockOn.hpp"
#include "../sdk/PlayerExt.hpp"
#include "../sdk/PlayerTypes.hpp"
#include "../sdk/MtDTI.hpp"
#include <cmath>
#include <cstring>

// Dante's Air Trick is moveActionLower's action 38, sub_7CAEA0 (eax = the player), by phase (+0x1504):
//   0 the start: motion 272 (271 on the ground), its effect, the lock-on target's point kept, the turn toward it
//   1 at the motion's free0 the warp: a speed that covers the distance (as far as its parameters reach) in its frames
//   2 the warp, 3 the arrival's effect and the fall
// With a Grim Grip as the target phase 0 stays the game's; from free0 on it is SE's Grim Trick instead (Vergil's,
// moveAct_AirTrick_GrimTrick 0x4D1FD0): not a warp but a flight in a straight line, faster the farther the grip is,
// until he has passed it, then the fall with the speed he has. Vibed/RE/grim_grip_lockon.md.

bool GrimTrick::mod_enabled = true;

namespace {

constexpr uintptr_t kAirTrick = 0x7CAEA0;       // push ebp / mov ebp, esp / and esp, -16 (6 bytes)
uintptr_t air_trick_jmp_ret = 0;
// Dante's checkAtckSub 0x7B7350, attack 0x5D (esi = the player): his tricks since the last landing (+0x14D50) let him, or not
constexpr uintptr_t kTrickRow = 0x7B74E7;       // mov edx, [esi] / mov eax, [edx+218h] (8 bytes)
uintptr_t trick_row_jmp_ret = 0;
uintptr_t trick_row_begin = 0x7B7519;           // past the count: push 38, the action begins

// uPlayer / uPlayerDante fields this move reads and writes (sub_7CAEA0's own)
constexpr uintptr_t kPosition = 0x30, kDelta = 0x10, kVelocity = 0xEC0, kAcceleration = 0xED0, kPhase = 0x1504;
constexpr uintptr_t kActLimit = 0x1550, kActStat = 0x1554, kStyle = 0x156C;
constexpr uintptr_t kMoveSpeed = 0x1E1C, kMoveAcceleration = 0x1E20, kFree0 = 0x2A54;

// SE's rPlayerParamVergil::mAirTrick.GrimTrick_*: 35 cm a tick at 5 m to 75 at 35 m; 0.95 of the speed kept after it
constexpr float kSpeedLeast = 35.0f, kSpeedMost = 75.0f, kNear = 500.0f, kFar = 3500.0f, kSpeedKept = 0.95f;
constexpr float kFallBlend = 20.0f, kPlayersGravity = 1000000.0f;
constexpr float kGraceUp = 1.0f, kGraceDown = 8.0f;   // ticks before the floor may end it (8 when he flies down)
constexpr float kLongest = 150.0f, kHeldLongest = 6.0f, kHeldShare = 0.3f;   // ours: something in the way ends it

template <typename T> T& at(uintptr_t object, uintptr_t offset) { return *reinterpret_cast<T*>(object + offset); }

bool is_grip(uintptr_t unit) {
    if (!unit) return false;
    for (const MtDTI* dti = static_cast<const MtDTI*>(devil4_sdk::get_DTI(reinterpret_cast<void*>(unit))); dti; dti = dti->mp_parent)
        if (dti->m_name && std::strcmp(dti->m_name, "uStageSetSnatch") == 0) return true;
    return false;
}

// a grip is a target for him in Trickster only: in the other styles it would just take the lock-on from the enemies
bool may_use_grips(uintptr_t player) {
    return GrimTrick::mod_enabled && at<int>(player, kStyle) == boss_moves::STYLE_TRICKSTER;
}

// uPlayer::setActionFall 0x7AA410 (eax = the player, edi = the jump type, xmm1 = the gravity, 1000000 = the player's; stack:
// the blend, the speed y, the drag, keep-facing; retn 10h), type 8 (after an attack) as Nero's flight to a grip ends
void fall(uintptr_t player) {
    const uintptr_t set_action_fall = 0x7AA410;
    const float drag = 0.98f, speed_y = at<float>(player, kVelocity + 4), blend = kFallBlend, gravity = kPlayersGravity;
    __asm {
        pushad
        push 1
        push drag
        push speed_y
        push blend
        mov eax, player
        mov edi, 8
        movss xmm1, gravity
        call set_action_fall
        popad
    }
}

// uPlayer::isLand 0x7BF8E0 (eax = the player; al)
bool on_floor(uintptr_t player) {
    const uintptr_t is_land = 0x7BF8E0;
    uint8_t answer = 0;
    __asm {
        pushad
        mov eax, player
        call is_land
        mov answer, al
        popad
    }
    return answer != 0;
}

void set_action_land(uintptr_t player) { reinterpret_cast<void(__fastcall*)(uintptr_t, int)>(0x7AA6A0)(player, 0); }

void set_flight(uintptr_t player, const player_ext::DanteExt& own) {
    float* velocity = &at<float>(player, kVelocity);
    float* acceleration = &at<float>(player, kAcceleration);
    for (int axis = 0; axis < 3; ++axis) {
        velocity[axis] = own.grim_velocity[axis];
        acceleration[axis] = 0.0f;
    }
    at<float>(player, kMoveSpeed) = std::hypot(own.grim_velocity[0], own.grim_velocity[2]);
    at<float>(player, kMoveAcceleration) = 0.0f;
}

void start_flight(uintptr_t player, player_ext::DanteExt& own) {
    const float* position = &at<float>(player, kPosition);
    const float way[3] = {own.grim_point[0] - position[0], own.grim_point[1] - position[1], own.grim_point[2] - position[2]};
    const float distance = std::sqrt(way[0] * way[0] + way[1] * way[1] + way[2] * way[2]);
    if (distance < 1.0f) {
        fall(player);
        own.grim_on = 0;
        return;
    }
    const float speed = std::fmax((kSpeedMost - kSpeedLeast) / (kFar - kNear) * (distance - kNear) + kSpeedLeast, kSpeedLeast);
    for (int axis = 0; axis < 3; ++axis) own.grim_velocity[axis] = way[axis] * speed / distance;
    std::memcpy(own.grim_last, position, sizeof own.grim_last);
    own.grim_time = own.grim_held = 0.0f;
    at<uint32_t>(player, kActLimit) &= ~1u;                                          // as the game's warp: off the floor,
    at<uint32_t>(player, kActStat) = (at<uint32_t>(player, kActStat) & ~3u) | 2u;    // in the air
    grip_lockon::snatch(player, own.grim_grip);   // the grip's flash and sound; one on a pad runs its scripted jump
    set_flight(player, own);
    at<int>(player, kPhase) = 2;
}

void fly(uintptr_t player, player_ext::DanteExt& own) {
    const float* position = &at<float>(player, kPosition);
    const float step = at<float>(player, kDelta);
    float ahead = 0.0f, moved = 0.0f, speed = 0.0f;
    for (int axis = 0; axis < 3; ++axis) {
        ahead += (own.grim_point[axis] - position[axis]) * own.grim_velocity[axis];
        moved += (position[axis] - own.grim_last[axis]) * (position[axis] - own.grim_last[axis]);
        speed += own.grim_velocity[axis] * own.grim_velocity[axis];
    }
    const bool held = own.grim_time > 0.0f && std::sqrt(moved) < kHeldShare * std::sqrt(speed) * step;
    own.grim_held = held ? own.grim_held + step : 0.0f;
    std::memcpy(own.grim_last, position, sizeof own.grim_last);
    const bool down = own.grim_velocity[1] < 0.0f;
    if (down && own.grim_time > kGraceDown && on_floor(player)) {
        own.grim_on = 0;
        set_action_land(player);
        return;
    }
    if ((ahead <= 0.0f && own.grim_time > kGraceUp) || own.grim_time > kLongest || own.grim_held > kHeldLongest) {
        own.grim_on = 0;
        at<float>(player, kMoveSpeed) *= kSpeedKept;
        fall(player);
        return;
    }
    own.grim_time += step;
    set_flight(player, own);
}

// the grip he's locked onto, if he may use it; `point`: its lock-on point. getLockOnTarget (vtable slot 170) as the move itself
// asks it: a cLockOnTarget, +8 the unit, +0x10 the point
uintptr_t grip_target(uintptr_t player, float* point) {
    if (!grip_lockon::allowed(player)) return 0;
    using LockOnTarget = uintptr_t(__fastcall*)(uintptr_t, int, int, int, int);
    const uintptr_t target = reinterpret_cast<LockOnTarget>(at<uintptr_t*>(player, 0)[170])(player, 0, 1, 0, 0);
    if (!target || !is_grip(at<uintptr_t>(target, 8))) return 0;
    if (point) std::memcpy(point, &at<float>(target, 0x10), 3 * sizeof(float));
    return at<uintptr_t>(target, 8);
}

// a grip takes no trick and needs none left (the user, 2026-12-30: "so it doesn't consume his trick count so he can chain them")
extern "C" int __cdecl trick_row_free(uintptr_t player) { return grip_target(player, nullptr) ? 1 : 0; }

naked void trick_row_detour(void) {
    __asm {
        pushad
        push esi
        call trick_row_free
        add esp, 4
        test eax, eax
        popad                 // keeps the flags
        jnz no_count
        mov edx, [esi]
        mov eax, [edx+218h]
        jmp dword ptr [trick_row_jmp_ret]
    no_count:
        jmp dword ptr [trick_row_begin]
    }
}

// before the game's own state function: 1 = this tick is ours
extern "C" int __cdecl grim_trick_tick(uintptr_t player) {
    player_ext::DanteExt* own = player_ext::dante(player);
    if (!own) return 0;
    const int phase = at<int>(player, kPhase);
    if (phase == 0) {
        own->grim_on = 0;
        own->grim_grip = grip_target(player, own->grim_point);
        own->grim_on = own->grim_grip ? 1 : 0;
        return 0;
    }
    if (!own->grim_on) return 0;
    if (phase == 1) {
        if (at<uint8_t>(player, kFree0) != 1) return 0;
        start_flight(player, *own);
    } else if (phase == 2) {
        fly(player, *own);
    } else {
        own->grim_on = 0;
        return 0;
    }
    return 1;
}

naked void air_trick_detour(void) {
    __asm {
        pushad
        push eax
        call grim_trick_tick
        add esp, 4
        test eax, eax
        popad                 // keeps the flags
        jnz ours
        push ebp
        mov ebp, esp
        and esp, 0FFFFFFF0h
        jmp dword ptr [air_trick_jmp_ret]
    ours:
        ret
    }
}

} // namespace

std::optional<std::string> GrimTrick::on_initialize() {
    if (!player_ext::hook_installed) {   // one installer: whichever mod needs per-player state first
        if (!install_hook_absolute(player_ext::kSetupSite, setup_hook, &player_ext::detour_setup, &player_ext::jmp_ret_setup, 6) ||
            !install_hook_absolute(player_ext::kDtorSite, dtor_hook, &player_ext::detour_dtor, &player_ext::jmp_ret_dtor, 6)) {
            spdlog::error("Failed to init GrimTrick mod (player state)\n");
            return "Failed to init GrimTrick mod";
        }
        player_ext::hook_installed = true;
    }
    if (!install_hook_absolute(kAirTrick, air_trick_hook, &air_trick_detour, &air_trick_jmp_ret, 6) ||
        !install_hook_absolute(kTrickRow, trick_row_hook, &trick_row_detour, &trick_row_jmp_ret, 8)) {
        spdlog::error("Failed to init GrimTrick mod\n");
        return "Failed to init GrimTrick mod";
    }
    if (!grip_lockon::allow(player_types::kDante, -1, may_use_grips)) return "Failed to init GrimTrick mod (Grim Grips)";
    return Mod::on_initialize();
}

void GrimTrick::on_gui_frame(int display) {
    if (display == DISPLAY_DANTE_A) {
        ImGui::Checkbox(_("Grim Trick"), &mod_enabled);
        ImGui::SameLine();
        help_marker(_("In Trickster Dante can lock onto Grim Grips, and Air Trick flies him through them without using up a trick"));
    }
}

void GrimTrick::on_config_load(const utility::Config& cfg) {
    mod_enabled = cfg.get<bool>("grim_trick").value_or(true);
}

void GrimTrick::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("grim_trick", mod_enabled);
}
