#include "Plugins.hpp"
#include "PluginHost.hpp"
#include "PluginRender.hpp"
#include "../../ModFramework.hpp"
#include "../../sdk/FrameHooks.hpp"
#include "../../sdk/Bindings.hpp"
#include "../../sdk/SlowTime.hpp"
#include "../../sdk/HostRules.hpp"
#include "../../sdk/CharacterSelect.hpp"
#include "../../sdk/StageSelect.hpp"
#include "../../sdk/PlayerTypes.hpp"
#include <spdlog/spdlog.h>
#include <shellapi.h>
#include <cstring>
#include <filesystem>

bool Plugins::mod_enabled = true;

namespace {

const char* const folder = "plugins";

void on_game_frame(void*) { plugins::frame(); }

} // namespace

// The frame hook is the shared one (sdk/FrameHooks, FRAME_END = sDevil4Main::move after checkAttackMain 0x8AF03F):
// the debug server runs its game-thread jobs from the same site.
std::optional<std::string> Plugins::on_initialize() {
    if (!frame_hooks::install() || !frame_hooks::add(frame_hooks::FRAME_END, on_game_frame, nullptr, "Plugins")) {
        spdlog::error("Plugins: no frame hook; plugins' frame callbacks won't run");
        return "Failed to init Plugins (frame hook)";
    }
    plugins::render_install();   // api->render's on_opaque, from PostFX's opaque callback
    // online co-op: slow time slows everyone's world, so every machine plays by the host's two settings (sdk/HostRules)
    host_rules::add("slow_time_universal", slow_time::universal_enabled);
    host_rules::add("slow_time_world", slow_time::world_enabled);
    slow_time::install_test();   // DMC4_TEST_SLOW (netplay tests)
    // a button set per character (Vibed/Rebinding/README.md): plugin characters read their own, not their base's
    if (!bindings::install()) spdlog::error("Plugins: per-character button sets not installed (sdk/Bindings)");
    return Mod::on_initialize();
}

void Plugins::on_frame(fmilliseconds& dt) { plugins::render_present(g_framework->get_d3d9_device()); }

void Plugins::on_reset() { plugins::render_reset(); }

void Plugins::on_gui_frame(int display) {
    if (display != DISPLAY_SYSTEM_A) return;
    ImGui::PushID("Plugins");
    ImGui::Checkbox(_("Plugin DLLs (Plugins)"), &mod_enabled);
    ImGui::SameLine();
    help_marker(_("Loads the plugin DLLs in the game folder's plugins folder when the game starts (turning this off "
                  "takes effect at the next start). Plugins are code, like dmc4_hook itself: only use ones you trust. A plugin "
                  "that crashes is stopped and shows where; restart the game after fixing it. Making one: "
                  "plugin_sdk\\include\\dmc4_plugin.h and plugin_sdk\\example in the hook's repo."));
    ImGui::SameLine();
    if (ImGui::Button(_("Open folder"))) {            // made when missing, so a first-time user has somewhere to put a file
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        ShellExecuteA(nullptr, "open", std::filesystem::absolute(folder, ec).string().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (ImGui::TreeNode(_("Plugins"))) {
        plugins::draw();
        ImGui::TreePop();
    }
    {   // player 1's character (sdk/CharacterSelect; the game's Mission Menu character prompt sets it too)
        const char* current = character_select::player1();
        if (ImGui::BeginCombo(_("Player 1"), *current ? current : _("The game's choice"))) {
            if (ImGui::Selectable(_("The game's choice"), !*current)) character_select::set_player1("");
            for (int character = 0; character < player_types::count(); ++character) {
                if (character == player_types::kNero || character == player_types::kDante) continue;
                const char* name = player_types::name(character);
                if (ImGui::Selectable(name, _stricmp(name, current) == 0)) character_select::set_player1(name);
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        help_marker(_("A plugin character for player 1, in place of the one the mission or the Mission Menu picks "
                      "(it plays that character's role: Vergil is a Dante). The game's choice = Nero or Dante as usual."));
    }
    if (host_rules::from_host()) ImGui::BeginDisabled();   // a guest online: the host's values
    ImGui::Checkbox(_("Slow time: everything"), &host_rules::ui(slow_time::universal_enabled));
    ImGui::SameLine();
    ImGui::Checkbox(_("Slow time: the world"), &host_rules::ui(slow_time::world_enabled));
    if (host_rules::from_host()) ImGui::EndDisabled();
    ImGui::SameLine();
    help_marker(_("Witch time for plugin characters that use it (Vergil, on a perfect dodge): everything slows for a "
                  "moment, him too, then the enemies and the stage stay slow for the rest of 3 seconds while he moves at "
                  "full speed and leaves after-images. Each part can be turned off; online, the host's settings apply."));
    ImGui::PopID();
}

void Plugins::on_config_load(const utility::Config& cfg) {
    mod_enabled = cfg.get<bool>("plugins_enabled").value_or(true);
    character_select::install();
    stage_select::install();
    character_select::load(cfg);
    slow_time::universal_enabled = cfg.get<bool>("slow_time_universal").value_or(true);
    slow_time::world_enabled = cfg.get<bool>("slow_time_world").value_or(true);
    if (mod_enabled) plugins::load_all(folder, cfg);
}

void Plugins::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("plugins_enabled", mod_enabled);
    character_select::save(cfg);
    cfg.set<bool>("slow_time_universal", host_rules::own(slow_time::universal_enabled));
    cfg.set<bool>("slow_time_world", host_rules::own(slow_time::world_enabled));
    plugins::save_config(cfg);
}
