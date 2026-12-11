#include "CoopOnline.hpp"
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/HeapSnapshot.hpp"
#include "dev/netplay/Lobby.hpp"
#include "dev/netplay/MainHook.hpp"
#include "dev/netplay/NetplayDemo.hpp"
#include "dev/netplay/NetplayDiagnostics.hpp"
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/NetplaySimulation.hpp"
#include "dev/netplay/NetplayTestHarness.hpp"
#include "dev/netplay/OnlineSession.hpp"
#include "dev/netplay/RollbackProbe.hpp"
#include "dev/netplay/SessionSave.hpp"
#include "dev/netplay/StressSession.hpp"
#include "dev/netplay/TestActions.hpp"
#include "sdk/MtRandom.hpp"
#include "sdk/PlayerTypes.hpp"
#include "utility/ScreenLog.hpp"

// The Mod facade: the required correctness hooks, the settings load/save order, and the
// per-frame callbacks that dispatch to the active component. Everything else lives in the
// netplay_* modules (see COOP_ONLINE_REFACTOR_PLAN.md).
void CoopOnline::on_gui_frame(int display) {
    help_marker(_("CoopOnlineHelpMarker"));

    const char* mode_names[] = { "None", "Online (gekkonet)", "Stress test (rollback verify)" };
    int mode = (int)g_mode;
    if (ImGui::Combo(_("Netplay testing"), &mode, mode_names, 3)) {
        select_mode((NetplayMode)mode);
    }
    ImGui::SameLine();
    help_marker(_("Online play is set up in the Co-op panel (Co-op: Online). Stress test: rolls back and simulates "
                  "again on one machine to check the rollback"));
    draw_rollback_ui();
    if (g_netplay && g_mode == NetplayMode::Stress) {
        g_netplay->draw_ui();
    }
}

std::optional<std::string> CoopOnline::on_initialize() {
    if (!player_types::hook_installed) {   // player 1 built by us when a start names it (sdk/PlayerTypes.hpp)
        if (install_hook_absolute(player_types::kSite, hook1, &player_types::detour, &player_types::jmp_ret, 6)) {
            player_types::hook_installed = true;
        } else {
            spdlog::error("CoopOnline: failed to hook aRoom::setRoom's player 1 (0x40D899)");
        }
    }
    if (!session_save::install()) {   // saving keeps this machine's own save while it plays with the host's
        spdlog::error("CoopOnline: failed to hook sSave::getData (0x49F8F0)");
    }
    if (auto res = install_simulation_hooks(this)) {
        return res;
    }
    if (auto res = install_main_hooks(this)) {
        return res;
    }
    utility::screen(fmt::format("netplay state_size: {} bytes", netplay_snapshot::state_bytes()));
    return std::nullopt;
}

void CoopOnline::on_frame(fmilliseconds& dt) {
    player_types::enforce();   // the start's player 1 (Bloody Palace), from the room area's first frame
    test_actions::on_frame();  // DMC4_TEST_LEAVE / DMC4_TEST_RESTART: deferred outside the session's tick
    online_back_to_menu();
    if (g_netplay) {
        g_netplay->on_frame();
    }
    //spdlog::hehe_draw();
    //spdlog::hehe_flush();
}

void CoopOnline::on_config_load(const utility::Config& cfg) {
    {
        static bool attempted = false;
        if (!attempted) {
            attempted = true;
            netplay_test::configure_from_command_line();
        }
    }
    netplay_settings::load(cfg);
    install_diagnostics();
    if (!select_mode_from_args() && !g_netplay) {
        select_mode((NetplayMode)netplay_settings::get().mode);
    }
    if (g_mode == NetplayMode::Online) {
        g_online_component.load_settings();
    }
    heap_snapshot::set_optional_heaps(netplay_settings::get().heap.resource, netplay_settings::get().heap.sound);
    if (!netplay_settings::get().probe.enabled) {
        probe_stop();
    }
    test_actions::configure();
    if (netplay_settings::get().prelude) {
        utility::screen(fmt::format("netplay: tail replay on (bisect full {})",
            replay_tail_full() ? "on" : "off"), 0xFF9ACDFF);
    }
    if (g_mode == NetplayMode::Online) {
        g_online_component.arm_from_command_line();
    }
}

void CoopOnline::on_config_save(utility::Config& cfg) {
    if (g_mode == NetplayMode::Online) {
        g_online_component.save_settings();
    }
    netplay_settings::save(cfg, (int)g_mode);
}

void CoopOnline::on_stage_start() {
    trace_player_models("stage start");
    set_water_watch();
    // Safety net: a stage can load before on_config_load ran, so re-check the arguments.
    if (!g_netplay) {
        select_mode_from_args();
    }
    if (!netplay_test::wait_for_recorder()) {
        g_stress_component.failed = true;
        netplay_test::page_failed();
        netplay_test::complete("harness_error", 0);
        return;
    }
    probe_stop();
    if (g_netplay) {
        static constexpr uint32_t kStageRngSeed = 0xB16B00B5;
        mt_random_init(kStageRngSeed, mt_random_global());
        g_netplay->on_stage_start();
    } else if (const auto demo = Demo::requested(); Demo::is_raw(demo)) {
        g_demo.start(demo);
    }
    // The stage seed is the pin, taken here and not inside start_session so no end_session in
    // between can clear it: the session's first save runs before any tick (g_tick_rng_fresh)
    // and records this seed, whatever the machines' differing connect waits drew before it.
}

void CoopOnline::on_stage_end() {
    trace_player_models("stage end");
    probe_stop();
    if (g_netplay) {
        g_netplay->on_stage_end();
    }
    g_demo.finish();
    netplay_test::complete(g_stress_component.desyncs ? "desync" : "stage_end",
        g_stress_component.desyncs);
}

namespace coop_online {

bool online()
{
    return g_mode == NetplayMode::Online;
}

void set_online(bool on)
{
    if (on) {
        select_mode(NetplayMode::Online);
    } else if (g_mode == NetplayMode::Online) {
        select_mode(NetplayMode::None);
    }
}

bool rules_from_host()
{
    return online() && lobby::is_open() && !lobby::host();
}

bool rules_fixed()
{
    return online() && online_rules_fixed();
}

bool session_armed()
{
    return online() && g_online_component.session_wanted();
}

int local_player()
{
    return online() ? g_online_component.local_control : 0;
}

const char* player_status(int player)
{
    if (!online() || !lobby::is_open()) {
        return "";
    }
    if (player == g_online_component.local_control) {
        return _("this machine");
    }
    const lobby::Peer& p = lobby::peer(player);
    if (!p.connected) {
        return _("waiting");
    }
    if (p.build != lobby::build_id()) {
        return _("connected, another build");
    }
    return p.where == lobby::Where::Stage ? _("connected, in a stage")
        : p.where == lobby::Where::MissionMenu ? _("connected, in the Mission Menu") : _("connected");
}

void draw_panel()
{
    if (online()) {
        g_online_component.draw_ui();
    }
}

} // namespace coop_online
