#include "Rebinding.hpp"
#include "KeyConfig.hpp"
#include "../../sdk/Bindings.hpp"
#include <spdlog/spdlog.h>

bool Rebinding::mod_enabled = true;

std::optional<std::string> Rebinding::on_initialize() { return Mod::on_initialize(); }

void Rebinding::on_gui_frame(int display) {
    if (display != DISPLAY_SYSTEM_A) return;
    ImGui::PushID("Rebinding");
    if (ImGui::Checkbox(_("Per-character buttons (Rebinding)"), &mod_enabled) && mod_enabled) key_config::install();
    ImGui::SameLine();
    help_marker(_("Every character has its own buttons: Nero's and Dante's as the game keeps them, the others' (plugin "
                  "characters) in dmc4_hook_bindings.ini. Options > keyboard / controller config: the character row "
                  "goes through every character, and a plugin character's page lists its own actions too (e.g. "
                  "Vergil's Doppelganger). Press a button while holding a game action's button (lock-on, ...) to bind "
                  "an action to that pair. Turning this off takes effect at the next start."));
    ImGui::PopID();
}

void Rebinding::on_config_load(const utility::Config& cfg) {
    mod_enabled = cfg.get<bool>("rebinding_enabled").value_or(true);
    if (mod_enabled && !key_config::install()) spdlog::error("Rebinding: not installed");
}

void Rebinding::on_config_save(utility::Config& cfg) { cfg.set<bool>("rebinding_enabled", mod_enabled); }
