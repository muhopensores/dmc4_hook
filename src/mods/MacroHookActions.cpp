#include "MacroHookActions.hpp"

#include <charconv>
#include <cmath>
#include <sstream>

namespace macro_hook {
namespace {
struct Toggle {
    const char* name;
    Kind kind;
};

constexpr Toggle toggles[] = {
    {"CAMERA_FREEZE", Kind::CameraFreeze},
    {"CAMERA_AUTOCORRECT", Kind::CameraAutocorrect},
    {"HIDE_HUD", Kind::HideHud},
    {"FREEZE_ENEMIES", Kind::FreezeEnemies},
    {"INFINITE_DT", Kind::InfiniteDt},
};

struct Setting {
    const char* name;
    Kind kind;
    float low, high;
};

constexpr Setting settings[] = {
    {"CAMERA_HEIGHT", Kind::CameraHeight, -1000.0f, 1000.0f},
    {"CAMERA_DISTANCE", Kind::CameraDistance, -2000.0f, 2000.0f},
    {"CAMERA_ANGLE", Kind::CameraAngle, -3.141593f, 3.141593f},
    {"CAMERA_FOV", Kind::CameraFov, -45.0f, 60.0f},
    {"DAMAGE_MULTIPLIER", Kind::DamageMultiplier, 0.0f, 100.0f},
};
} // namespace

bool parse_command(const std::string& name, const std::string& args, Command& out, std::string& error) {
    out = {};
    error.clear();
    std::istringstream input(args);
    std::string first, second, extra;
    input >> first >> second >> extra;
    auto invalid = [&](const char* reason) {
        error = name + ": " + reason;
        return false;
    };
    auto set = [&](Kind kind, float value) {
        if (!extra.empty() || (name != "INFINITE_HP" && !second.empty())) {
            return invalid("too many arguments");
        }
        out = {kind, value};
        return true;
    };
    auto toggle = [&](Kind kind, const std::string& token) {
        if (token == "ON" || token == "OFF") return set(kind, token == "ON" ? 1.0f : 0.0f);
        return invalid("expected ON or OFF");
    };
    for (const auto& item : toggles) {
        if (name == item.name) return toggle(item.kind, first);
    }
    for (const auto& item : settings) {
        if (name != item.name) continue;
        if (item.kind == Kind::DamageMultiplier && first == "OFF") return set(item.kind, -1.0f);
        float value{};
        const auto end = first.data() + first.size();
        const auto result = std::from_chars(first.data(), end, value);
        if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(value) ||
            value < item.low || value > item.high) {
            return invalid("invalid or out-of-range value");
        }
        return set(item.kind, value);
    }
    if (name == "CAMERA_RESET") {
        if (first == "BACK") return set(Kind::CameraReset, 0);
        if (first == "LEFT") return set(Kind::CameraReset, 1);
        if (first == "RIGHT") return set(Kind::CameraReset, 2);
        if (first == "AUTO") return set(Kind::CameraReset, 3);
        return invalid("expected BACK, LEFT, RIGHT or AUTO");
    }
    if (name == "LAST_ENEMY_ZOOM") {
        if (first == "DEFAULT") return set(Kind::LastEnemyZoom, 2);
        if (first == "OFF" || first == "ON") return toggle(Kind::LastEnemyZoom, first);
        return invalid("expected ON, OFF or DEFAULT");
    }
    if (name == "INFINITE_HP") {
        if (first == "PLAYER") return toggle(Kind::InfiniteHpPlayer, second);
        if (first == "ENEMY") return toggle(Kind::InfiniteHpEnemy, second);
        return invalid("expected PLAYER or ENEMY followed by ON or OFF");
    }
    if (name == "EXCEED_LOCK") {
        if (first == "OFF") return set(Kind::ExceedLock, -1);
        if (first.size() == 1 && first[0] >= '0' && first[0] <= '3') return set(Kind::ExceedLock, float(first[0] - '0'));
        return invalid("expected 0 to 3 or OFF");
    }
    if (name == "RESTORE_ENEMY_HP") {
        if (first == "ALL" || first == "TARGET") return set(Kind::RestoreEnemyHp, first == "TARGET" ? 1.0f : 0.0f);
        return invalid("expected ALL or TARGET");
    }
    if (name == "CHARACTER_SWITCH" && !first.empty()) {
        if (first == "NERO" || first == "DANTE") return set(Kind::SwitchTo, first == "NERO" ? 0.0f : 1.0f);
        return invalid("expected NERO or DANTE");
    }
    if (name == "TAUNT_SELECT") {
        // Only named taunts, never unchecked move IDs from the debug list.
        if (first == "GUITAR") return set(Kind::TauntSelect, 0x9D);
        if (first == "SWORD_REV") return set(Kind::TauntSelect, 0x9A);
        if (first == "SHALL_WE_DANCE") return set(Kind::TauntSelect, 0x9C);
        if (first == "BYE_BYE") return set(Kind::TauntSelect, 0x99);
        if (first == "SHOWDOWN") return set(Kind::TauntSelect, 0xA6);
        if (first == "SHOOT_SKY") return set(Kind::TauntSelect, 0xAB);
        if (first == "HANDS_UP") return set(Kind::TauntSelect, 0xAE);
        if (first == "DEFAULT") return set(Kind::TauntSelect, 0);
        return invalid("unknown taunt name");
    }
    if (name == "RESET_BP_TIMER" || name == "QUICKSILVER") {
        if (!first.empty()) return invalid("takes no arguments");
        return set(name == "QUICKSILVER" ? Kind::Quicksilver : Kind::ResetBpTimer, 0);
    }
    return false;
}
} // namespace macro_hook
