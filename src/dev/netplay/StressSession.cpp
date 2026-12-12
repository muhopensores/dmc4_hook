#include "dev/netplay/StressSession.hpp"
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/HeapSnapshot.hpp"
#include "dev/netplay/NetplayDemo.hpp"
#include "dev/netplay/NetplayDiagnostics.hpp"
#include "dev/netplay/NetplayInput.hpp"
#include "dev/netplay/NetplayResync.hpp"
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/NetplaySimulation.hpp"
#include "dev/netplay/NetplayTestHarness.hpp"
#include "dev/netplay/RollbackState.hpp"
#include "sdk/sDevil4Main.hpp"
#include "gekkonet.h"
#include "utility/ScreenLog.hpp"
#include <cstdint>

StressTestComponent g_stress_component;

StressTestComponent::~StressTestComponent() = default;

#pragma region stress_session
// ---------------------------------------------------------------- stress session
//
// GekkoNet's StressSession needs no peers: every frame it rewinds the simulation by
// `check_distance` frames, re-runs it with the inputs recorded for those frames, and
// compares the checksum of the re-run state against the checksum recorded when the
// frame first ran (GekkoLib/src/stress_session.cpp:184 CheckForDesyncs). A mismatch
// raises GekkoDesyncDetected. That is the in-game test for BattleSnapshot: save/load
// has to put the battle back bit for bit, and whatever the snapshot misses shows up
// as a desync at the frame where the re-run first diverged.

// The stress session rewinds check_distance frames per presented frame; each stored rollback
// state is ~4 MiB and the rewind has to stay well inside the 128-frame input ring
// (InputBuffer::DEFAULT_BUFF_SIZE), so the UI clamps the distance.
void StressTestComponent::start_session(uint8_t num_players, uint8_t prediction_window)
{
    assert(ctx && "Sim context not set!");
    const uint32_t state_size = netplay_snapshot::state_bytes();
    if (state_size == 0) {
        spdlog::error("netplay: snapshot format outgrew its scratch, refusing a stress session");
        failed = true;
        return;
    }

    GekkoSession* new_session = nullptr;
    if (!gekko_create(&new_session, GekkoSessionType::GekkoStressSession)) {
        spdlog::error("netplay: gekko_create(GekkoStressSession) failed");
        failed = true;
        return;
    }

    GekkoConfig config{};
    config.num_players = 1;
    config.input_size = (unsigned int)sizeof(NetplayInputInfo);
    config.state_size = state_size;
    // the reopened session's first save captures the live stream; the stage pin (when this is a
    // stage start) is re-taken by CoopOnline::on_stage_start after this returns
    g_tick_rng_fresh = false;
    reset_desync_diff();
    config.check_distance = (unsigned int)(netplay_settings::get().stress.check_distance < 2 ? 2
        : (netplay_settings::get().stress.check_distance > kMaxCheckDistance ? kMaxCheckDistance
            : netplay_settings::get().stress.check_distance));
    config.desync_detection = true;
    gekko_start(new_session, &config);

    for (int player = 0; player < (int)config.num_players; ++player) {
        if (gekko_add_actor(new_session, GekkoLocalPlayer, nullptr) < 0) {
            spdlog::error(fmt::format("netplay: gekko_add_actor failed for player {}", player));
            gekko_destroy(&new_session);
            failed = true;
            return;
        }
        if (netplay_settings::get().stress.local_delay > 0) {
            gekko_set_local_delay(new_session, player, (unsigned char)netplay_settings::get().stress.local_delay);
        }
    }
    // No input prediction: the stress test then measures the snapshot alone, and a
    // misprediction cannot masquerade as a desync.
    gekko_set_input_prediction_window(new_session, 0);

    session = new_session;
    begin_heap_snapshot((int)config.check_distance);
    netplay_test::page_session_started((int)config.check_distance);
    utility::screen(fmt::format("stress session up: state {} input {} check {} delay {}",
        config.state_size, config.input_size, config.check_distance, netplay_settings::get().stress.local_delay));
}

void StressTestComponent::end_session()
{
    g_demo.finish();
    heap_snapshot::end();
    if (session) {
        gekko_destroy(&session);
        session = nullptr;
    }
    // the pin belongs to the session that took it; without this, plain ticks after a given-up
    // session would rewind the stream to the last saved state every frame
    clear_tick_rng_pin();
    failed = false;
    restart_streak = 0;
    ctx->g_resimulating = false;
    ctx->g_replaying_window = false;
}

void StressTestComponent::move(sDevil4Main* main)
{
    // The move loop only dispatches this while a session exists; the pump drives the ticks.

    // UpdateSession creates these events by comparing the saves from the preceding presented
    // update. Report them before handling any new SaveEvent so the samples are that exact pair.
    int event_count = 0;
    GekkoSessionEvent** events = gekko_session_events(session, &event_count);
    for (int i = 0; i < event_count; ++i) {
        GekkoSessionEvent* event = events[i];
        if (event->type != GekkoDesyncDetected) {
            continue;
        }
        auto& desync = event->data.desynced;
        ++desyncs;
        netplay_test::desync((int)desync.frame, desync.local_checksum,
            desync.remote_checksum, desyncs);
        dump_desync_states((int)desync.frame, desync.local_checksum, desync.remote_checksum);
        utility::screen(fmt::format("DESYNC f{} now {:08X} was {:08X}",
            desync.frame, desync.local_checksum, desync.remote_checksum), 0xFF4C4CFF);
        spdlog::error(fmt::format("netplay: desync at frame {}: re-run {:08X} != saved {:08X}",
            desync.frame, desync.local_checksum, desync.remote_checksum));
    }

    NetplayInputInfo live_input{};
    if (g_demo.stress_play()) {
        live_input = g_demo.peek();
    } else {
        fill_live_input(live_input, game_pad());
    }
    gekko_add_local_input(session, 0, &live_input);
    const SessionPumpResult result = pump_gekko_events(session, main, *ctx, 1);
    if (g_demo.stress_play()) {
        g_demo.advance(static_cast<size_t>(result.forward_ticks));
    } else if (result.forward_ticks > 0) {
        // one record per advanced frame: a stalled frame's submit is a duplicate the input
        // buffer drops, and playback consumes one record per forward tick
        g_demo.record(live_input);
    }

    if (result.rollback_broke) {
        gekko_destroy(&session);
        session = nullptr;
        if (result.save_refused) {
            // A pack that does not fit or a capture that refuses is a real defect, not a state transition.
            utility::screen("stress session stopped: a state save was refused", 0xFF4C4CFF);
            spdlog::error("netplay: stress session abandoned after a refused save");
            failed = true;
            return;
        }
        // The live unit set no longer matches what that frame saved - a unit spawned or
        // despawned inside the rollback window, and restore cannot recreate units. Rollback
        // cannot cross that transition, so reopen a session at the live frame and keep the
        // stress test running inside the new window.
        utility::screen(fmt::format("stress session reopened at the live frame (restore refused, {} of {})",
            restart_streak + 1, kRestartLimit), 0xFF4C4CFF);
        spdlog::error("netplay: stress session reopened after a refused restore");
        if (++restart_streak > kRestartLimit) {
            utility::screen("stress session stopped: unrestorable every frame", 0xFF4C4CFF);
            failed = true;
            return;
        }
        start_session(1, 0);
        return;
    }
    restart_streak = 0;

    utility::screen(fmt::format("stress: ticks {} saves {} loads {} desyncs {}",
        result.ticks, result.saves, result.loads, desyncs), 0xFF9ACDFF);
}

void StressTestComponent::after_move(sDevil4Main* main)
{
    if (failed) {
        netplay_test::page_failed();
        netplay_test::complete("session_failed", desyncs);
    } else if (desyncs != 0) {
        netplay_test::page_failed();
        netplay_test::complete("desync", desyncs);
    }
}

void StressTestComponent::draw_ui()
{
    int check_distance = netplay_settings::get().stress.check_distance;
    ImGui::InputInt("check distance", &check_distance);
    if (check_distance < 2) {
        check_distance = 2;
    }
    if (check_distance > kMaxCheckDistance) {
        check_distance = kMaxCheckDistance;
    }
    netplay_settings::get().stress.check_distance = check_distance;
    int local_delay = netplay_settings::get().stress.local_delay;
    ImGui::InputInt("local delay", &local_delay);
    if (local_delay < 0 || local_delay > 7) {
        local_delay = 0;
    }
    netplay_settings::get().stress.local_delay = local_delay;

    if (!session) {
        if (ImGui::Button("Start stress session")) {
            start_session(1, 0);
            if (failed) {
                netplay_test::complete("session_failed", desyncs);
            }
        }
    }
    else if (ImGui::Button("End stress session")) {
        end_session();
    }
    ImGui::Text("desyncs: %u   restarts: %d", desyncs, restart_streak);
    if (g_demo.stress_play()) {
        const auto [used, total] = g_demo.progress();
        ImGui::Text("demo stress: %zu/%zu frames%s", used, total, used == total ? " (neutral inputs)" : "");
    }
}

void StressTestComponent::on_stage_start()
{
    if (failed) {
        return;
    }
    if (!session) {
        start_session(1, 0);
    }
    if (failed) {
        netplay_test::complete("session_failed", desyncs);
        return;
    }

    const Demo::Mode mode = Demo::requested();
    if (mode == Demo::Mode::StressRecord || mode == Demo::Mode::StressPlay) {
        g_demo.start(mode);
    }
}

#pragma endregion
