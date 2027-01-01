#pragma once

#include <cstdint>
#include <string>

namespace macro_hook {
enum class Kind : unsigned char {
    None, CameraReset, CameraFreeze, CameraAutocorrect, LastEnemyZoom,
    CameraDistance, CameraHeight, CameraAngle, CameraFov,
    HideHud, FreezeEnemies, InfiniteDt, InfiniteHpPlayer, InfiniteHpEnemy,
    DamageMultiplier, ExceedLock, RestoreEnemyHp, ResetBpTimer,
    SwitchTo, TauntSelect, Quicksilver
};

struct Command {
    Kind kind{};
    float value{};
};

// An unrecognized command is left for the regular input parser.
bool parse_command(const std::string& name, const std::string& args, Command& out, std::string& error);
} // namespace macro_hook
