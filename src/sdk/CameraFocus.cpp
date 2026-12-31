#include "CameraFocus.hpp"
#include "../utility/FunctionHook.hpp"
#include "Rollback.hpp"
#include <spdlog/spdlog.h>
#include <cmath>
#include <windows.h>
#include <memory>
#include <vector>

namespace camera_focus {
namespace {

constexpr uintptr_t kMain00 = 0x419130;          // cCameraPlayer::main00, free camera (this in edi, no stack arguments)
constexpr uintptr_t kMain01 = 0x419840;          // cCameraPlayer::main01, lock-on camera (stdcall this; retn 4)
constexpr uintptr_t kMediator = 0xE558B8;        // sMediator::mpInstance
constexpr uintptr_t kMediatorPlayer = 0x24;      // sMediator::mpPlayer
constexpr uintptr_t kFov = 0x4C;                 // cCameraBase::mFov (degrees, vertical)
constexpr uintptr_t kEndTarget = 0x210;          // cCameraPlayer::mEndTar
constexpr uintptr_t kEndPosition = 0x220;        // cCameraPlayer::mEndPos
constexpr int kMaxPoints = 8;
constexpr float kDegrees = 3.14159265f / 180.0f;

struct Entry {
    Provider provider;
    void* user;
};
std::vector<Entry> g_providers;
std::unique_ptr<FunctionHook> g_hook_free;
std::unique_ptr<FunctionHook> g_hook_lock_on;
uintptr_t g_original_free = 0;
int g_installed = 0;   // 0 not tried, 1 in, -1 failed

float* at_float(uintptr_t base, uintptr_t offset) { return reinterpret_cast<float*>(base + offset); }

// the eased extra distance per camera (players 1-4's follow cameras). Under rollback netplay it goes back with the
// frames (rollback::add_range): the cameras are simulated, so a re-run must ease from the same value
constexpr int kMaxCameras = 8;
struct Zoom {
    uintptr_t camera;
    float extra;   // cm past the game's distance, as shown
};
Zoom g_zooms[kMaxCameras] = {};

Zoom* zoom_of(uintptr_t camera, bool make) {
    Zoom* free_slot = nullptr;
    for (Zoom& zoom : g_zooms) {
        if (zoom.camera == camera) return &zoom;
        if (!free_slot && (!zoom.camera || zoom.extra <= 0.0f)) free_slot = &zoom;
    }
    if (!make || !free_slot) return nullptr;
    *free_slot = {camera, 0.0f};
    return free_slot;
}

// toward the wanted extra distance: kEaseOut / kEaseIn of the gap each tick, nothing within kHold of it (the enemy and
// the clone moving kept it pumping: the user, 2026-12-13: "zooming in/out can be quite abrupt and incessant")
float ease(float shown, float wanted) {
    const float gap = wanted - shown;
    if (gap > -kHold && gap < kHold) return shown;
    const float moved = shown + gap * (gap > 0.0f ? kEaseOut : kEaseIn);
    return moved < 0.5f ? 0.0f : moved;
}

void apply_extra(uintptr_t camera, float extra) {
    float* end_target = at_float(camera, kEndTarget);
    float* end_position = at_float(camera, kEndPosition);
    float back[3] = {end_position[0] - end_target[0], end_position[1] - end_target[1], end_position[2] - end_target[2]};
    const float game_distance = std::sqrt(back[0] * back[0] + back[1] * back[1] + back[2] * back[2]);
    if (game_distance < 1.0f || extra <= 0.0f) return;
    for (int axis = 0; axis < 3; ++axis) end_position[axis] += back[axis] / game_distance * extra;
}

// the extra distance this camera wants now (0: none)
float wanted_extra(uintptr_t camera) {
    const uintptr_t mediator = *reinterpret_cast<const uintptr_t*>(kMediator);
    const uintptr_t player = mediator ? *reinterpret_cast<const uintptr_t*>(mediator + kMediatorPlayer) : 0;
    if (!camera || !player || g_providers.empty()) return 0.0f;
    Point points[kMaxPoints + 2];
    int count = 0;
    for (const Entry& entry : g_providers) {
        if (count >= kMaxPoints) break;
        const int written = entry.provider(player, points + count, kMaxPoints - count, entry.user);
        if (written > 0) count += written < kMaxPoints - count ? written : kMaxPoints - count;
    }
    int framed = 0;
    for (int index = 0; index < count; ++index)
        if (points[index].weight > 0.0f) points[framed++] = points[index];
    if (framed == 0) return 0.0f;
    // only the distance changes: the camera keeps its own target (the player) and direction, and backs off until every
    // point is within the view's half height of it. Moving the target toward the points (the first versions) kept the
    // camera turning, as the game turns it toward its target every frame (the user, 2026-12-13: "get rid of panning")
    float* end_target = at_float(camera, kEndTarget);
    float* end_position = at_float(camera, kEndPosition);
    float back[3] = {end_position[0] - end_target[0], end_position[1] - end_target[1], end_position[2] - end_target[2]};
    const float game_distance = std::sqrt(back[0] * back[0] + back[1] * back[1] + back[2] * back[2]);
    if (game_distance < 1.0f) return 0.0f;
    // a point fits when its distance off the view line (x kMargin) is within the view's half height at its depth: the
    // camera's distance plus how far past the target it lies. Measured as a plain radius (the first version), an enemy
    // ahead of him counted as far off to the side, and the camera backed off with all three already in view
    float fov = *at_float(camera, kFov);
    if (!(fov > 5.0f && fov < 170.0f)) fov = 55.0f;
    const float half_view = std::tan(fov * 0.5f * kDegrees);
    const float view[3] = {-back[0] / game_distance, -back[1] / game_distance, -back[2] / game_distance};
    float needed = 0.0f;
    for (int index = 0; index < framed; ++index) {
        float offset[3];
        for (int axis = 0; axis < 3; ++axis) offset[axis] = points[index].position[axis] - end_target[axis];
        const float along = offset[0] * view[0] + offset[1] * view[1] + offset[2] * view[2];
        float off_line_squared = 0.0f;
        for (int axis = 0; axis < 3; ++axis) {
            const float across = offset[axis] - along * view[axis];
            off_line_squared += across * across;
        }
        const float fits_at = std::sqrt(off_line_squared) * kMargin / half_view - along;
        needed = fits_at > needed ? fits_at : needed;
    }
    if (needed <= game_distance) return 0.0f;
    return needed - game_distance > kMaxPull ? kMaxPull : needed - game_distance;
}

// the hold (hold()): the player, until when (ms), and the camera's values from the update before it began
struct Hold {
    uintptr_t player;
    uint64_t until_ms;
    uintptr_t camera;
    bool held;                 // the snapshot is in use
    float follow;              // share of the game's move kept (0 = still)
    float centre[3];           // hold_centre: the point it glides to ...
    float centre_share;        // ... by this much of the gap an update (0 = none)
    float target[3], position[3];
};
Hold g_hold = {};
// every camera's values from its last update (the snapshot a hold starts from)
struct Last {
    uintptr_t camera;
    float target[3], position[3];
};
Last g_last[kMaxCameras] = {};

void hold_camera(uintptr_t camera) {
    float* end_target = at_float(camera, kEndTarget);
    float* end_position = at_float(camera, kEndPosition);
    const uintptr_t mediator = *reinterpret_cast<const uintptr_t*>(kMediator);
    const uintptr_t player = mediator ? *reinterpret_cast<const uintptr_t*>(mediator + kMediatorPlayer) : 0;
    const bool active = g_hold.player && g_hold.player == player && g_hold.until_ms > GetTickCount64();
    Last* last = nullptr;
    for (Last& entry : g_last)
        if (entry.camera == camera) { last = &entry; break; }
    if (active) {
        if (!g_hold.held || g_hold.camera != camera) {   // the hold begins: last update's values (before his move)
            g_hold.camera = camera;
            g_hold.held = true;
            for (int axis = 0; axis < 3; ++axis) {
                g_hold.target[axis] = last ? last->target[axis] : end_target[axis];
                g_hold.position[axis] = last ? last->position[axis] : end_position[axis];
            }
        }
        if (g_hold.centre_share > 0.0f) {   // the point into the middle: both move alike, so it doesn't turn
            for (int axis = 0; axis < 3; ++axis) {
                const float glide = (g_hold.centre[axis] - g_hold.target[axis]) * g_hold.centre_share;
                g_hold.target[axis] += glide;
                g_hold.position[axis] += glide;
            }
        }
        // the held values follow the game's by `follow` of the gap each update (0: they stay)
        for (int axis = 0; axis < 3; ++axis) {
            g_hold.target[axis] += (end_target[axis] - g_hold.target[axis]) * g_hold.follow;
            g_hold.position[axis] += (end_position[axis] - g_hold.position[axis]) * g_hold.follow;
            end_target[axis] = g_hold.target[axis];
            end_position[axis] = g_hold.position[axis];
        }
    } else {
        g_hold.held = false;
    }
    if (!last) {
        for (Last& entry : g_last)
            if (!entry.camera) { last = &entry; break; }
        if (!last) last = &g_last[0];
        last->camera = camera;
    }
    for (int axis = 0; axis < 3; ++axis) {
        last->target[axis] = end_target[axis];
        last->position[axis] = end_position[axis];
    }
}

void frame_points(uintptr_t camera) {
    if (!camera) return;
    hold_camera(camera);
    const float wanted = wanted_extra(camera);
    Zoom* zoom = zoom_of(camera, wanted > 0.0f);
    if (!zoom) return;
    zoom->extra = ease(zoom->extra, wanted);
    apply_extra(camera, zoom->extra);
}

void __stdcall after_free(uintptr_t camera) { frame_points(camera); }

__declspec(naked) void detour_main00() {
    __asm {
        call g_original_free   // edi = the camera, as the callers set it
        pushad
        push edi
        call after_free
        popad
        ret
    }
}

void __stdcall detour_main01(uintptr_t camera) {
    g_hook_lock_on->get_original<void __stdcall(uintptr_t)>()(camera);
    frame_points(camera);
}

bool install() {
    if (g_installed) return g_installed > 0;
    g_hook_free = std::make_unique<FunctionHook>(kMain00, (void*)&detour_main00);
    g_hook_lock_on = std::make_unique<FunctionHook>(kMain01, (void*)&detour_main01);
    if (!g_hook_free->create() || !g_hook_lock_on->create()) {
        spdlog::error("CameraFocus: no hooks at {:x} / {:x}", kMain00, kMain01);
        g_hook_free.reset();
        g_hook_lock_on.reset();
        g_installed = -1;
        return false;
    }
    g_original_free = reinterpret_cast<uintptr_t>(g_hook_free->get_original<void()>());
    rollback::add_range("CameraFocus zoom", g_zooms, sizeof g_zooms);
    g_installed = 1;
    return true;
}

} // namespace

bool hold(uintptr_t player, int frames, float follow) {
    if (!install()) return false;
    if (frames <= 0 || !player) {
        if (!player || g_hold.player == player) g_hold.until_ms = 0;
        return true;
    }
    if (g_hold.player != player) g_hold.held = false;
    g_hold.player = player;
    g_hold.follow = follow < 0.0f ? 0.0f : follow > 1.0f ? 1.0f : follow;
    g_hold.centre_share = 0.0f;
    g_hold.until_ms = GetTickCount64() + (uint64_t)frames * 1000 / 60 + 1;
    return true;
}

bool hold_centre(uintptr_t player, const float* point3, float share) {
    if (!player || !point3 || g_hold.player != player || g_hold.until_ms <= GetTickCount64()) return false;
    for (int axis = 0; axis < 3; ++axis) g_hold.centre[axis] = point3[axis];
    g_hold.centre_share = share < 0.0f ? 0.0f : share > 1.0f ? 1.0f : share;
    return true;
}

bool add_provider(Provider provider, void* user) {
    if (!provider || !install()) return false;
    g_providers.push_back({provider, user});
    return true;
}

} // namespace camera_focus
