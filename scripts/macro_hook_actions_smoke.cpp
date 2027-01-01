// From the repo root, in a VS developer shell:
// cl /std:c++20 /EHsc scripts/macro_hook_actions_smoke.cpp src/mods/MacroHookActions.cpp
#include "../src/mods/MacroHookActions.hpp"

#include <cstdio>

int main() {
    using macro_hook::Kind;
    struct Case {
        const char* command;
        const char* args;
        Kind kind;
        float value;
    };
    const Case cases[] = {
        {"CAMERA_RESET", "LEFT", Kind::CameraReset, 1},
        {"CAMERA_RESET", "RIGHT", Kind::CameraReset, 2},
        {"CAMERA_RESET", "AUTO", Kind::CameraReset, 3},
        {"CAMERA_RESET", "BACK", Kind::CameraReset, 0},
        {"CAMERA_RESET", "RIGHT LEFT", Kind::None},
        {"CAMERA_RESET", "", Kind::None},
        {"CHARACTER_SWITCH", "NERO", Kind::SwitchTo, 0},
        {"CHARACTER_SWITCH", "DANTE", Kind::SwitchTo, 1},
        {"CHARACTER_SWITCH", "SWITCH", Kind::None},
        {"RESTORE_ENEMY_HP", "TARGET", Kind::RestoreEnemyHp, 1},
        {"RESTORE_ENEMY_HP", "ALL", Kind::RestoreEnemyHp, 0},
        {"RESTORE_ENEMY_HP", "", Kind::None},
        {"RESET_BP_TIMER", "", Kind::ResetBpTimer, 0},
        {"RESET_BP_TIMER", "60", Kind::None},
        {"QUICKSILVER", "", Kind::Quicksilver, 0},
        {"TAUNT_SELECT", "GUITAR", Kind::TauntSelect, 0x9D},
        {"TAUNT_SELECT", "SHOWDOWN", Kind::TauntSelect, 0xA6},
        {"TAUNT_SELECT", "DEFAULT", Kind::TauntSelect, 0},
        {"TAUNT_SELECT", "0x9D", Kind::None},
        {"INFINITE_HP", "ENEMY ON", Kind::InfiniteHpEnemy, 1},
        {"INFINITE_HP", "PLAYER OFF", Kind::InfiniteHpPlayer, 0},
        {"INFINITE_HP", "ENEMY ON OFF", Kind::None},
        {"EXCEED_LOCK", "0", Kind::ExceedLock, 0},
        {"EXCEED_LOCK", "OFF", Kind::ExceedLock, -1},
        {"EXCEED_LOCK", "4", Kind::None},
        {"INFINITE_DT", "ON", Kind::InfiniteDt, 1},
        {"HIDE_HUD", "ON", Kind::HideHud, 1},
        {"HIDE_HUD", "OFF", Kind::HideHud, 0},
        {"FREEZE_ENEMIES", "OFF", Kind::FreezeEnemies, 0},
        {"DAMAGE_MULTIPLIER", "0.5", Kind::DamageMultiplier, 0.5f},
        {"DAMAGE_MULTIPLIER", "0", Kind::DamageMultiplier, 0},
        {"DAMAGE_MULTIPLIER", "OFF", Kind::DamageMultiplier, -1},
        {"DAMAGE_MULTIPLIER", "1.2X", Kind::None},
        {"DAMAGE_MULTIPLIER", "NAN", Kind::None},
        {"CAMERA_ANGLE", "INF", Kind::None},
        {"CAMERA_ANGLE", "4", Kind::None},
        {"CAMERA_DISTANCE", "-2000", Kind::CameraDistance, -2000},
        {"CAMERA_HEIGHT", "1001", Kind::None},
        {"CAMERA_FOV", "-46", Kind::None},
        {"CAMERA_FREEZE", "TRUE", Kind::None},
        {"CAMERA_AUTOCORRECT", "OFF", Kind::CameraAutocorrect, 0},
        {"LAST_ENEMY_ZOOM", "DEFAULT", Kind::LastEnemyZoom, 2},
    };

    macro_hook::Command action{};
    std::string error;
    for (const auto& test : cases) {
        const bool ok = macro_hook::parse_command(test.command, test.args, action, error);
        if (ok != (test.kind != Kind::None) || ok != error.empty() ||
            action.kind != test.kind || action.value != test.value) {
            std::fprintf(stderr, "Unexpected parse: %s %s (%s)\n", test.command, test.args, error.c_str());
            return 1;
        }
    }

    // Bare switch and ordinary inputs are handled by the existing parser.
    if (macro_hook::parse_command("CHARACTER_SWITCH", "", action, error) || !error.empty()) return 1;
    if (macro_hook::parse_command("TAP", "RESET_CAMERA", action, error) || !error.empty()) return 1;
    std::puts("Macro Hook command checks passed.");
}
