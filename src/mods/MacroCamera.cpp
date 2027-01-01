#include "MacroCamera.hpp"
#include "CameraSettings.hpp"
#include "Macro.hpp"
#include "../Mods.hpp"

#include <atomic>
#include <cmath>

namespace macro_hook {
namespace {
CameraSettings* settings() {
    if (!g_framework || !g_framework->get_mods()) return nullptr;
    const auto& mods = g_framework->get_mods()->get_mods();
    const int index = mod_index::id<CameraSettings>;
    if (index < 0 || static_cast<size_t>(index) >= mods.size()) return nullptr;
    return static_cast<CameraSettings*>(mods[index].get());
}

struct ResetRequest {
    cCameraPlayer* camera{};
    uPlayer_old* player{};
    int direction{};
};
std::atomic<ResetRequest> pending{};

bool reset_input_active() {
    // input_active also stays true for release frames after stopping.
    return Macro::mod_enabled && Macro::playback_enabled && Macro::input_active && !Macro::clear_input_frames;
}
} // namespace

namespace camera_detail {
int consume_reset(cCameraPlayer* camera, uPlayer_old* player) {
    auto request = pending.load();
    if (!request.player || request.player != player || request.camera != camera || !reset_input_active())
        return -1;
    return pending.compare_exchange_strong(request, ResetRequest{}) ? request.direction : -1;
}
} // namespace camera_detail

const char* arm_camera_reset(int direction, cCameraPlayer* camera, uPlayer_old* player) {
    if (direction < 0 || direction > 3) return "Invalid camera reset direction.";
    if (!CameraSettings::camera_reset_continue || !CameraSettings::camera_reset_keyboard_continue)
        return "Camera reset hooks are unavailable.";
    if (!reset_input_active() || !camera || !player) return "Camera reset requires an active player camera.";
    ResetRequest empty{};
    if (!pending.compare_exchange_strong(empty, ResetRequest{camera, player, direction}))
        return "Camera reset is already pending.";
    return nullptr;
}

const char* apply_camera(Command cmd) {
    if (!std::isfinite(cmd.value)) return "Camera value must be finite";
    auto* camera = settings();
    if (!camera) return "Camera settings are unavailable";
    const auto set_toggle = [camera](bool& setting, bool enabled, void (CameraSettings::*toggle)(bool)) {
        if (setting == enabled) return;
        setting = enabled;
        (camera->*toggle)(enabled);
    };
    const float value = cmd.value;
    switch (cmd.kind) {
    case Kind::CameraFreeze:
        if (value != 0 && value != 1) return "Invalid camera freeze switch";
        set_toggle(CameraSettings::pause_camera_enabled, value == 1, &CameraSettings::toggle_pause_camera);
        return nullptr;
    case Kind::CameraAutocorrect:
        if (value != 0 && value != 1) return "Invalid camera autocorrect switch";
        set_toggle(CameraSettings::camera_lockon_corrects, value == 0, &CameraSettings::toggle_camera_lockon_corrects);
        set_toggle(CameraSettings::camera_auto_correct_towards_cam_enabled, value == 0, &CameraSettings::toggle_attack_towards_cam);
        return nullptr;
    case Kind::LastEnemyZoom: {
        if (value != 0 && value != 1 && value != 2) return "Invalid last enemy zoom mode";
        const bool disable = value == 0;
        const bool force = value == 1;
        if (CameraSettings::disable_last_enemy_zoom == disable && CameraSettings::force_last_enemy_zoom == force)
            return nullptr;
        // Both GUI switches own the same patch. DEFAULT clears it.
        CameraSettings::disable_last_enemy_zoom = disable;
        CameraSettings::force_last_enemy_zoom = force;
        if (force) camera->toggle_force_last_enemy_zoom(true);
        else camera->toggle_disable_last_enemy_zoom(disable);
        return nullptr;
    }
    case Kind::CameraHeight:
        if (value < -1000 || value > 1000) return "Camera height outside [-1000, 1000]";
        CameraSettings::camera_height = value;
        break;
    case Kind::CameraDistance:
        if (value < -2000 || value > 2000) return "Camera distance outside [-2000, 2000]";
        CameraSettings::camera_distance = CameraSettings::camera_distance_lockon = value;
        break;
    case Kind::CameraAngle:
        if (value < -3.141593f || value > 3.141593f) return "Camera angle outside [-pi, pi] radians";
        CameraSettings::camera_angle = CameraSettings::camera_angle_lockon = value;
        break;
    case Kind::CameraFov:
        if (value < -45 || value > 60) return "Camera FOV outside [-45, 60]";
        CameraSettings::camera_fov = CameraSettings::camera_fov_in_battle = value;
        break;
    default:
        return "Unsupported camera command";
    }
    // Only the offset hooks require the camera settings master switch.
    CameraSettings::mod_enabled = true;
    return nullptr;
}

bool camera_pending() {
    return pending.load().player != nullptr;
}

bool cancel_camera_reset() {
    return pending.exchange(ResetRequest{}).player != nullptr;
}
} // namespace macro_hook
