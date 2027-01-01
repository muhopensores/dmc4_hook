#include "MacroTraining.hpp"

#include "../Mods.hpp"
#include "ExceedLock.hpp"
#include "FreezeEnemies.hpp"
#include "HealthSettings.hpp"
#include "HideHud.hpp"
#include "InfDT.hpp"

namespace macro_hook {
namespace {
template <class T> T* instance() {
    if (!g_framework || !g_framework->get_mods()) return nullptr;
    const int index = mod_index::id<T>;
    const auto& mods = g_framework->get_mods()->get_mods();
    if (index < 0 || index >= static_cast<int>(mods.size())) return nullptr;
    return static_cast<T*>(mods[index].get());
}
} // namespace

const char* apply_training(Command cmd) {
    if (!g_framework || !g_framework->is_ready()) return "Training settings are not ready.";
    if (cmd.kind != Kind::DamageMultiplier && cmd.kind != Kind::ExceedLock && cmd.value != 0 && cmd.value != 1)
        return "Training switch expects ON or OFF.";
    const bool enabled = cmd.value == 1;
    switch (cmd.kind) {
    case Kind::HideHud: {
        auto* hud = instance<HideHud>();
        if (!hud) return "Hide HUD is unavailable.";
        // Reapplying Hide All would overwrite the button's own HUD preset.
        if (HideHud::mod_enabled_hide_all_hud != enabled) {
            HideHud::mod_enabled_hide_all_hud = enabled;
            hud->hide_all_hud(enabled);
        }
        break;
    }
    case Kind::FreezeEnemies: {
        auto* enemies = instance<FreezeEnemies>();
        if (!enemies) return "Freeze Enemies is unavailable.";
        if (FreezeEnemies::mod_enabled != enabled) {
            FreezeEnemies::mod_enabled = enabled;
            enemies->toggle(enabled);
        }
        break;
    }
    case Kind::InfiniteDt:
        if (!instance<InfDT>()) return "Infinite DT is unavailable.";
        InfDT::mod_enabled = enabled;
        break;
    case Kind::InfiniteHpPlayer:
    case Kind::InfiniteHpEnemy: {
        auto* health = instance<HealthSettings>();
        if (!health) return "Infinite HP is unavailable.";
        if (cmd.kind == Kind::InfiniteHpPlayer) {
            HealthSettings::player_invincible = enabled;
        } else if (HealthSettings::enemy_invincible != enabled) {
            HealthSettings::enemy_invincible = enabled;
            HealthSettings::cant_die = enabled;
            health->no_death_toggle(enabled);
        }
        HealthSettings::all_invincible = HealthSettings::player_invincible && HealthSettings::enemy_invincible;
        break;
    }
    case Kind::DamageMultiplier:
        if (cmd.value != -1 && !(cmd.value >= 0 && cmd.value <= 100))
            return "Damage multiplier expects OFF or a value from 0 to 100.";
        if (!instance<HealthSettings>()) return "Damage multiplier is unavailable.";
        if (cmd.value != -1) HealthSettings::outgoingDamageMultiplier = cmd.value;
        HealthSettings::damageMultiplierToggle = cmd.value != -1;
        break;
    case Kind::ExceedLock:
        if (cmd.value != -1 && cmd.value != 0 && cmd.value != 1 && cmd.value != 2 && cmd.value != 3)
            return "Exceed Lock expects OFF or a level from 0 to 3.";
        if (!instance<ExceedLock>()) return "Exceed Lock is unavailable.";
        if (cmd.value != -1) ExceedLock::exceedLockValue = static_cast<int>(cmd.value);
        ExceedLock::mod_enabled = cmd.value != -1;
        break;
    default:
        return "Unknown training action.";
    }
    return nullptr;
}
} // namespace macro_hook
