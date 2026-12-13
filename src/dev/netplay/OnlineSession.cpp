// The online session's file-local state and the facade's accessors.
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/OnlineSession.hpp"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <windows.h>
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/NetplayResync.hpp"
#include "dev/netplay/NetplayInput.hpp"
#include "dev/netplay/NetplayDemo.hpp"
#include "dev/netplay/RollbackState.hpp"
#include "dev/netplay/NetplayDiagnostics.hpp"
#include "dev/netplay/NetplaySimulation.hpp"
#include "dev/netplay/MainHook.hpp"
#include "dev/netplay/TestActions.hpp"
#include "dev/coop/CoopPads.hpp"
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/HeapSnapshot.hpp"
#include "dev/netplay/NetLink.hpp"
#include "dev/netplay/Lobby.hpp"
#include "sdk/sDevil4Main.hpp"
#include "sdk/Pad.hpp"
#include "sdk/Players.hpp"
#include "sdk/MissionMenu.hpp"
#include "sdk/sArea.hpp"
#include "sdk/Devil4.hpp"
#include "sdk/NetInput.hpp"
#include "sdk/PlayerTypes.hpp"
#include "sdk/CharacterSelect.hpp"
#include "dev/plugins/PluginHost.hpp"
#include "dev/coop/CoopPvp.hpp"
#include "dev/coop/Coop.hpp"
#include "mods/ArcadeMode.hpp"
#include "dev/netplay/SessionCheck.hpp"
#include "dev/netplay/SessionSave.hpp"
#include "dev/netplay/SessionSettings.hpp"
#include "sdk/LoadedFiles.hpp"
#include "sdk/HostRules.hpp"
#include "GuiFunctions.hpp"
#include "utility/ScreenLog.hpp"
#include "utility/CommandLineArgs.hpp"
#include "gekkonet.h"

namespace {

constexpr uint16_t kDefaultPort = 7000;
constexpr uint64_t kHostGoneMs = 3000;
constexpr uint32_t kEsc = 0x8000000u;   // sKeyboard::mState word 0
constexpr float kFrameMs = 1000.0f / 60.0f;

static_assert(lobby::kMaxPlayers <= coop::kMaxPlayers, "the lobby's players index coop::players");

uint8_t rules_bits()
{
    return (uint8_t)((coop_pvp::push ? lobby::kStartPush : 0) | (coop_pvp::hits ? lobby::kStartHits : 0) |
        (coop_pvp::players_first ? lobby::kStartPlayersFirst : 0) |
        (coop_pvp::dt_from_players ? lobby::kStartDtFromPlayers : 0));
}

uint8_t rules_bits(const lobby::Rules& r)
{
    return (uint8_t)((r.push ? lobby::kStartPush : 0) | (r.hits ? lobby::kStartHits : 0) |
        (r.players_first ? lobby::kStartPlayersFirst : 0) | (r.dt_from_players ? lobby::kStartDtFromPlayers : 0));
}

// A character name as text (a peer's bytes need not end in 0).
static std::string name_text(const lobby::CharacterName& name)
{
    return std::string(name.text, strnlen(name.text, lobby::kNameBytes));
}

// A character name from the wire as this machine's number. A name not registered here (a plugin this machine lacks)
// gives `fallback`, said on screen once per name: the host's Start refuses such a session (character_problems), so
// it shows only before the host's check has this machine's code list, or with the command line's fixed players.
static int character_here(const lobby::CharacterName& name, int fallback)
{
    if (name.empty()) {
        return fallback;
    }
    const int character = lobby::character_number(name);
    if (character >= 0) {
        return character;
    }
    static std::string said;
    const std::string text = name_text(name);
    if (said != text) {
        said = text;
        const std::string line = fmt::format("netplay: the character {} isn't on this machine (its plugin is missing)", text);
        probe_log(line.c_str());
        utility::screen(std::string(line), 0xFF4C4CFF);
    }
    return fallback;
}

// The "plugin <file> <hash>" line of a code list (session_check::code_text), "" when it has none for that file.
static std::string plugin_line(const std::string& code, const std::string& file)
{
    const std::string head = "plugin " + file + " ";
    for (size_t at = 0; at < code.size();) {
        size_t end = code.find('\n', at);
        if (end == std::string::npos) {
            end = code.size();
        }
        if (code.compare(at, head.size(), head) == 0) {
            return code.substr(at, end - at);
        }
        at = end + 1;
    }
    return {};
}

// diagnostics: what one presented frame of online play costs (the stats line every 600 frames)
struct FrameCost {
    double move_ms = 0.0, max_ms = 0.0, save_ms = 0.0, load_ms = 0.0, interval_ms = 0.0;
    int64_t last_start = 0;
    uint32_t frames = 0, ticks = 0, loads = 0;
};

FrameCost& frame_cost()
{
    static FrameCost c;
    return c;
}

struct FrameTimer {
    LARGE_INTEGER t0{};
    uint32_t serial0 = 0, saves0 = 0, loads0 = 0;

    FrameTimer()
    {
        QueryPerformanceCounter(&t0);
        FrameCost& c = frame_cost();
        if (c.last_start) {
            c.interval_ms += qpc_ms(c.last_start, t0.QuadPart);
        }
        c.last_start = t0.QuadPart;
        serial0 = g_tick_serial;
        saves0 = heap_snapshot::stats().saves;
        loads0 = heap_snapshot::stats().loads;
    }

    ~FrameTimer()
    {
        LARGE_INTEGER t1;
        QueryPerformanceCounter(&t1);
        FrameCost& c = frame_cost();
        const double ms = qpc_ms(t0.QuadPart, t1.QuadPart);
        c.move_ms += ms;
        if (ms > c.max_ms) {
            c.max_ms = ms;
        }
        c.ticks += g_tick_serial - serial0;
        const heap_snapshot::Stats& hs = heap_snapshot::stats();
        if (hs.saves != saves0) {
            c.save_ms += hs.last_save_ms;
        }
        c.loads += hs.loads - loads0;
        if (hs.loads != loads0) {
            c.load_ms += hs.last_load_ms;
        }
        ++c.frames;
    }
};

} // namespace

int g_local_control = -1;   // the control this machine plays in an online session
bool g_menu_paused = false;
bool g_host_gone = false;
bool g_to_mission_menu = false;
bool g_rules_fixed = false;   // the lobby: a run played together (or a session) is going

OnlineComponent g_online_component;

int online_control() { return g_local_control; }
bool online_rules_fixed() { return g_rules_fixed; }

void online_back_to_menu()
{
    // 0x8DB7C0) only files the request (sArea +0x3828), and sArea's move makes the change. Already in the Mission Menu:
    // nothing to do.
    constexpr uintptr_t kAGameVtable = 0x00B8FF60;    // aGame (0xB8FA7C is aDemoDigest's)
    constexpr uintptr_t kMission00Dti = 0x00E55E48;   // aMission00::DTI
    constexpr uintptr_t kChangeArea = 0x24;           // sArea vtable: changeArea(MtDTI*)
    if (!g_to_mission_menu) {
        return;
    }
    if (mission_menu::in_mission_menu()) {
        g_to_mission_menu = false;
        return;
    }
    sArea* area = devil4_sdk::get_sArea();
    const uintptr_t game = area ? (uintptr_t)area->aGamePtr : 0;
    if (!game || *(const uintptr_t*)game != kAGameVtable || !player_info::player(0)) {
        return;   // loading, or not in a stage yet: wait
    }
    probe_log("back to the Mission Menu (the game over screen's Mission Select)");
    using ChangeArea = void(__thiscall*)(sArea*, uintptr_t);
    const uintptr_t vtable = *(const uintptr_t*)area;
    (*(const ChangeArea*)(vtable + kChangeArea))(area, kMission00Dti);
    g_to_mission_menu = false;
}

OnlineComponent::OnlineComponent()
{
    for (size_t index = 0; index < MAX_PLAYERS; ++index) {
        peers[index].port = kDefaultPort + (uint16_t)index;
    }
    peers[0].is_local = true;
    demo_record = Demo::requested() == Demo::Mode::OnlineRecord;
}

void OnlineComponent::check_host_gone()
{
    if (host_lost_at && lobby::is_open() && lobby::local() > 0 && !lobby::peer(0).connected &&
        GetTickCount64() - host_lost_at > kHostGoneMs) {
        g_host_gone = true;
    }
    if (!g_host_gone) {
        return;
    }
    g_host_gone = false;
    host_lost_at = 0;
    probe_log("lobby: the host is gone: leaving, back to the Mission Menu");
    utility::screen("netplay: the host left: back to the Mission Menu", 0xFF4C4CFF);
    leave(LeaveKind::Menu);
}

void OnlineComponent::load_settings()
{
    const netplay_settings::Settings::OnlineSettings& os = netplay_settings::get().online;
    lobby_kind = os.join ? lobby::Kind::Join : lobby::Kind::Host;
    strncpy_s(join_address, os.address.c_str(), _TRUNCATE);
    host_port = os.port;
}

void OnlineComponent::save_settings()
{
    netplay_settings::Settings::OnlineSettings& os = netplay_settings::get().online;
    if (!armed_by_command_line) {
        os.join = lobby_kind == lobby::Kind::Join;
        os.address = join_address;
        os.port = host_port;
    }
}

OnlineComponent::GekkoPlayer& OnlineComponent::get_local_player()
{
    for (GekkoPlayer& player : peers) {
        if (player.is_local) {
            return player;
        }
    }
    assert(!"no local player set");
    return peers[0];
}

void OnlineComponent::start_session(uint8_t session_players, uint8_t session_prediction_window)
{
    g_place_players = true;
    if (auto_delay && auto_delay_next_session >= 2 && local_control >= 0 && local_control < MAX_PLAYERS) {
        peers[local_control].local_delay = (uint8_t)auto_delay_next_session;
    }
    auto_delay_next_session = -1;
    if (!large_address_aware()) {
        probe_log("this game exe has only 2 GB of memory: rollback can run out of it (play with DevilMayCry4_DX9_laa.exe)");
    }
    hold_fps_lock(true);
    local_prev_on = 0;
    auto_delay_frames = 0;
    auto_delay_cooldown = 0;
    auto_delay_lower_frames = 0;
    auto_delay_raise_frames = 0;
    assert(ctx && "Sim context not set!");
    if (session) {
        end_session();
    }
    num_players = session_players < 1 ? 1
        : (session_players > MAX_PLAYERS ? MAX_PLAYERS : session_players);
    prediction_window = session_prediction_window > kMaxPredictionWindow
        ? kMaxPredictionWindow : session_prediction_window;

    // Online play of more than one player runs through the Coop mod: coop control number i
    // is GekkoNet player i, and Coop::on_stage_start (which runs before this mod's) spawns
    // the extra players at the next stage start. The session restarts at every stage, so
    // entering the stage after configuring here is the intended flow.
    prepare_coop();
    if (num_players > 1 && !keyboard_owner_saved) {
        saved_keyboard_owner = coop_pads::keyboard_owner;
        keyboard_owner_saved = true;
        // The keyboard is read directly by cPeripheral::update inside the tick and is not
        // part of the pad input record, so its state differs between the machines and
        // every rollback window would desync. Pads only, per session.
        coop_pads::set_keyboard_owner(-1);
    }

    if (local_control < 0 || local_control >= num_players) {
        local_control = 0;
    }
    for (int index = 0; index < MAX_PLAYERS; ++index) {
        peers[index].is_local = index == local_control;
    }

    if (!gekko_create(&session, GekkoGameSession)) {
        spdlog::error("netplay: gekko_create(GekkoGameSession) failed");
        session = nullptr;
        return;
    }

    // The lockstep clock runs even in the menu (mode None ticks the simulation), so the
    // two machines reach the stage with different accumulated values - the netdump pairs
    // differed in exactly sim_time_us / mTimer / mFrameTimer, every frame, from frame 0.
    // Both sessions start at the stage's first tick, so both clocks start at zero.
    ctx->g_simTimeUs = 0;
    ctx->g_resimulating = false;
    ctx->g_replaying_window = false;
    reset_desync_diff();   // fresh diagnostics per session; also re-arms the first-desync window flush

    // A fresh session's first save must capture the live stream, not a pin left over from
    // the previous one; the stage seed itself is pinned by CoopOnline::on_stage_start after
    // this returns, so the first save still records the seed (see g_tick_rng_fresh).
    g_tick_rng_fresh = false;

    const uint32_t state_size = netplay_snapshot::state_bytes();
    if (state_size == 0) {
        spdlog::error("netplay: snapshot format outgrew its scratch, refusing a session");
        end_session();
        return;
    }
    begin_heap_snapshot(prediction_window);

    GekkoConfig config { 0 };
    config.desync_detection = true;
    config.input_size = (unsigned int)sizeof(NetplayInputInfo);
    config.state_size = state_size;
    config.max_spectators = 0;
    config.max_input_prediction_window = prediction_window;
    config.num_players = (unsigned int)num_players;
    // every frame is saved (rollback needs a state per frame) because limited_saving
    // defaults to false; GameSession never reads check_distance, only StressSession does

    gekko_start(session, &config);
    GekkoPlayer& local_pl = get_local_player();

    GekkoNetAdapter* adapter = gekko_default_adapter(local_pl.port);
    if (!adapter) {
        // gekko_default_adapter returns null when the UDP bind fails (gekkonet.cpp:313);
        // with no transport Poll returns early and the session would sit there forever
        utility::screen(fmt::format("netplay: UDP port {} is already in use, connect cancelled",
            local_pl.port), 0xFF4C4CFF);
        end_session();
        return;
    }
    gekko_net_adapter_set(session, net_link::wrap(adapter));
    lobby::on_session_start();
    host_rules::set_session(true);
    resync_reset();
    gekko_set_runahead(session, 0); // NOTE(): no runahead :harold:

    for (int index = 0; index < num_players; ++index) {
        GekkoPlayer& player = peers[index];
        if (player.is_local) {
            player.handle = gekko_add_actor(session, GekkoLocalPlayer, nullptr);
            if (player.local_delay > kMaxLocalDelay) {
                player.local_delay = kMaxLocalDelay;
            }
            gekko_set_local_delay(session, index, player.local_delay);
        }
        else {
            char buffer[MAX_PATH] = { 0 };
            // snprintf reports the untruncated length, so the size check below can actually
            // fire: sprintf would have overrun the buffer before it ran
            const int len = snprintf(buffer, sizeof buffer, "%s:%hu", player.address_cstr, player.port);
            if (len < 0) {
                fatal_msgbox("Failed to format ip:port for gekkonet asio");
            }
            if (len >= sizeof buffer) {
                fatal_msgbox("ip:port string format truncated, wtf did you type for an ip address");
            }

            GekkoNetAddress addr = {};
            addr.data = (void*)buffer;
            addr.size = std::strlen(buffer);
            g_rs_peers.emplace_back(buffer);

            player.handle = gekko_add_actor(session, GekkoRemotePlayer, &addr);
        }
        if (player.handle < 0) {
            // the remote address parser rejects an add (GameSession::AddActor) and then the
            // input block for that control never fills: every Advance would wait for it
            spdlog::error(fmt::format("netplay: gekko_add_actor failed for control {}", index));
            end_session();
            return;
        }
    }
    if (demo_record) {
        g_demo.start(Demo::Mode::OnlineRecord);
    } else if (Demo::requested() == Demo::Mode::OnlinePlay) {
        g_demo.start(Demo::Mode::OnlinePlay);
    }
}

void OnlineComponent::end_session()
{
    g_demo.finish();
    hold_fps_lock(false);
    // the pin belongs to the session that took it: a plain tick after a Disconnect must run
    // on the live stream, not rewind to the last saved one every frame
    clear_tick_rng_pin();
    heap_snapshot::end();
    g_pause_from_inputs = false;
    g_menu_paused = false;
    g_tick_pausers = 0;
    if (g_user_pad_saved) {
        g_user_pad_saved = false;
        if (sDevil4Pad* pad = game_pad()) {
            std::memcpy((uint8_t*)pad + 0x9D0, g_user_pad_words, sizeof g_user_pad_words);
        }
    }
    resync_reset();
    g_local_control = -1;
    net_link::wrap(nullptr);
    gekko_default_adapter_destroy();
    lobby::on_session_end();
    host_rules::set_session(false);
    gekko_destroy(&session);
    session = nullptr;
    coop::online_view = -1;
    reset_sim_speed();
    ctx->g_pace_scale = 1.0f;
    frames_ahead = 0.0f;
    ahead_average = 0.0f;
    wait_cooldown = 0;
    avg_ping_ms = 0;
    if (keyboard_owner_saved) {
        coop_pads::set_keyboard_owner(saved_keyboard_owner);
        keyboard_owner_saved = false;
    }
}

void OnlineComponent::before_move(sDevil4Main* main)
{
    if (session) {
        gekko_network_poll(session);
    }
}

// One presented frame of online play: submit the local pad, report desyncs, then run
// whatever GekkoNet answers with (advances include rollback re-runs). The move loop only
// dispatches this while a session exists; without one it ticks directly in
// devil4_main_move_loop.
void OnlineComponent::move(sDevil4Main* main)
{
#if defined(_DEBUG) || !defined(PUBLIC_BUILD)
    FrameTimer frame_timer;   // the cost line
#endif
    g_local_control = local_control;
    coop::online_view = (netplay_settings::get().online.split || netplay_settings::get().test.net_split) ? -1 : local_control;
    // Time sync: GekkoNet's frames-ahead reading swings frame to frame, so it is averaged; while this machine is on
    // average more than 1.5 frames ahead of its slowest peer it waits one whole frame (this frame's deadline twice as
    // long), at most every 8 frames, and the peer catches up a frame each time: a whole frame closes a gap of several
    // frames, where stretching every frame a little leaves the machine behind rolling back that far. Never speeds
    // the pacer up.
    frames_ahead = gekko_frames_ahead(session);
    ahead_average += (frames_ahead - ahead_average) * 0.1f;
    if (wait_cooldown > 0) {
        --wait_cooldown;
    }
    ctx->g_pace_scale = 1.0f;
    if (ahead_average > 1.5f && wait_cooldown == 0) {
        ctx->g_pace_scale = 0.5f;
        ahead_average -= 1.0f;   // the frame this wait gives back
        wait_cooldown = 8;
    }

    // Network readout, OnlineSession.cpp-style but on the screen overlay. Rollback stats
    // count how often the prediction actually had to rewind (and how deep).
    GekkoNetworkStats netstats {};
    float last_ping = 0.0f;
    avg_ping_ms = 0;
    for (int i = 0; i < num_players; ++i) {
        if (peers[i].is_local) {
            continue;
        }
        gekko_network_stats(session, peers[i].handle, &netstats);
        if (netstats.avg_ping > 0.0f && (int)netstats.avg_ping >= avg_ping_ms) {
            avg_ping_ms = (int)netstats.avg_ping;   // the worst of the others: the delay has to cover it
            last_ping = netstats.last_ping;
        }
    }
    update_auto_delay();
    fit_heap_frames(avg_ping_ms);
    GekkoRollbackStats rollback {};
    gekko_rollback_stats(session, &rollback);
#if defined(_DEBUG) || !defined(PUBLIC_BUILD)
    {
        // diagnostics: the session's stats, resyncs and cost every 600 presented frames
        static int presented = 0;
        if (++presented % 600 == 0) {
            char text[320];
            snprintf(text, sizeof text, "stats: ping %.1f ms, frames ahead %.2f, rollbacks %u avg %.1f max %u, stalls %u",
                netstats.avg_ping, frames_ahead, (unsigned)rollback.total_count, rollback.avg_frames,
                (unsigned)rollback.max_frames, (unsigned)rollback.total_stalls);
            probe_log(text);
            const ResyncReadout rs = resync_readout();
            snprintf(text, sizeof text, "resyncs %u, already the same %u, refused %u (%s), mismatches after one %u, reseeds %u",
                rs.count, rs.same, rs.refused, rs.last_refusal, rs.expected, g_reseeds);
            probe_log(text);
            FrameCost& c = frame_cost();
            if (c.frames) {
                snprintf(text, sizeof text, "cost: %.1f fps (a frame %.2f ms), move loop %.2f ms, pacer wait %.2f ms, simulation %.2f ms (max %.1f), ticks %.2f a frame, save %.2f ms, loads %.2f a frame at %.2f ms",
                    c.interval_ms > 0.0 ? 1000.0 * c.frames / c.interval_ms : 0.0, c.interval_ms / c.frames, g_cost_loop_ms / c.frames,
                    g_cost_wait_ms / c.frames, c.move_ms / c.frames, c.max_ms,
                    (double)c.ticks / c.frames, c.save_ms / c.frames, (double)c.loads / c.frames, c.loads ? c.load_ms / c.loads : 0.0);
                g_cost_wait_ms = g_cost_loop_ms = 0.0;
                probe_log(text);
                // the saves since the last line: whole events, and the heap save's parts
                static double event_ms0 = 0.0, parts0[7] = {};
                static uint32_t events0 = 0, saves_before = 0;
                const heap_snapshot::Stats& hs = heap_snapshot::stats();
                const uint32_t events = Devil4State::s_save_events - events0;
                const uint32_t heap_saves = hs.saves - saves_before;
                if (events && heap_saves) {
                    double p[7];
                    for (int k = 0; k < 7; ++k) {
                        p[k] = (hs.save_part_ms[k] - parts0[k]) / heap_saves;
                        parts0[k] = hs.save_part_ms[k];
                    }
                    snprintf(text, sizeof text, "saves: %u, an event %.2f ms; the heap's %.2f ms: locks %.2f, other heaps' scan %.2f, "
                        "scan %.2f, copies %.2f, blobs %.2f, hold %.2f, rest %.2f",
                        events, (Devil4State::s_save_event_ms - event_ms0) / events, p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6],
                        p[0], p[1], p[2], p[3], p[4], p[5], p[6]);
                    probe_log(text);
                    // each kept heap's scans: ms and dirty pages a save, since the session began
                    int at = snprintf(text, sizeof text, "scans:");
                    for (int i = 0; i < hs.heap_count && at < (int)sizeof text - 48; ++i) {
                        const heap_snapshot::HeapStats& one = hs.heaps[i];
                        if (one.included && hs.saves) {
                            at += snprintf(text + at, sizeof text - at, " %s %.3f ms %.1f pages,", one.name,
                                one.scan_ms / hs.saves, (double)one.scan_pages / hs.saves);
                        }
                    }
                    probe_log(text);
                }
                event_ms0 = Devil4State::s_save_event_ms;
                events0 = Devil4State::s_save_events;
                saves_before = hs.saves;
            }
            const int64_t keep = c.last_start;
            c = FrameCost{};
            c.last_start = keep;
        }
    }
#endif
    const bool local_pad_ok = coop_pads::connected(local_control);
    utility::screen(fmt::format(
        "net | P {:4.1f}ms PA {:4.1f}ms J {:4.1f}ms | S {:5.2f} R {:5.2f} KB/s | FA {:5.2f} | D {} W {} | RB {} avg {:.1f} max {} stalls {} | RS {} | pad{} {}",
        last_ping, netstats.avg_ping, netstats.jitter, netstats.kb_sent, netstats.kb_received,
        frames_ahead, peers[local_control].local_delay, prediction_window,
        rollback.total_count, rollback.avg_frames, rollback.max_frames, rollback.total_stalls,
        resync_readout().count,
        local_control, local_pad_ok ? "ok" : "NOT CONNECTED (Coop panel: player pad index)"),
        0xFFF6FF00);

    // The local human's pad; the peers' inputs arrive through the advance events and are
    // applied to their control's pad before every tick (pump_gekko_events).
    NetplayInputInfo input {};
    // this machine's own controller, whichever player it plays: what player 1 reads at home (a joiner is player 2 or
    // later, whose co-op pad is a second controller on the host's couch, not this machine's)
    fill_live_input_control(input, 0);
    // the mods' keys and the third-person aim of this machine's player (net_input)
    net_input::Record mod;
    net_input::capture(local_control, local_control >= 0 && local_control < coop::kMaxPlayers ?
        coop::players[local_control].unit : 0, mod);
    put_mod_input(input, mod);
    // The presses and releases from this controller's own last reading: the game's pad update compares the hardware
    // with what the pad held, and netplay writes the recorded inputs there before every tick (another player's, or
    // this one's from the input delay ago), so its trg / rel lost presses and repeated others.
    // A press and release within one frame reaches the pad as a trg without on: the pad's trg is kept for buttons
    // up now (a held button is where its trg can be a false repeat).
    const uint32_t pad_trg = input.mBtnTrg;
    input.mBtnTrg = (input.mBtnOn & ~local_prev_on) | (pad_trg & ~input.mBtnOn);
    input.mBtnRel = (local_prev_on & ~input.mBtnOn) | (pad_trg & ~input.mBtnOn & ~local_prev_on);
    input.mBtnRep = input.mBtnTrg;   // the pad's held-button repeat is for menus
    local_prev_on = input.mBtnOn;
    quantize_stick(input.mAnlgX, input.mAnlgY);
    quantize_stick(input.mAnlgRX, input.mAnlgRY);
    // playing with the host's save (its bindings): this player's buttons, in their own layout, as the host's
    if (session_save::borrowed() && local_control >= 0 && local_control < coop::kMaxPlayers) {
        if (const uintptr_t me = coop::players[local_control].unit) {
            const bool nero = *(const uint32_t*)(me + 0x1494) == 1;   // uPlayer::mPlayerID
            input.mBtnOn = session_save::to_host_layout(input.mBtnOn, nero);
            input.mBtnTrg = session_save::to_host_layout(input.mBtnTrg, nero);
            input.mBtnRel = session_save::to_host_layout(input.mBtnRel, nero);
            input.mBtnRep = session_save::to_host_layout(input.mBtnRep, nero);
        }
    }
    if (netplay_settings::get().test.random_live == netplay_settings::RandomLive::Moves) {
        random_move_input(input, local_control);
    }
    else if (netplay_settings::get().test.random_live != netplay_settings::RandomLive::Off) {
        random_online_input(input, local_control);
    }
    {
        // Esc or this player's Start toggles this machine's netplay pause (the game's own never runs in a session); Esc
        // is taken off the game's keyboard state, so nothing else acts on it on this machine alone
        bool toggle = (input.mBtnTrg & kPadStart) != 0;
        if (sKeyboard* kb = *(sKeyboard**)0x00E559C0) {
            toggle |= (kb->mState.trg[0] & kEsc) != 0;
            for (uint32_t* part : { kb->mState.on, kb->mState.old, kb->mState.trg, kb->mState.release, kb->mState.change, kb->mState.rep }) {
                part[0] &= ~kEsc;
            }
        }
        // Test switch DMC4_TEST_PAUSE=<frame>:<control>:<length>: that control presses Start once its machine has run
        // <frame>, and again <length> frames later
        toggle |= test_actions::pause(local_control);
        if (toggle) {
            g_menu_paused = !g_menu_paused;
        }
        if (g_tick_pausers) {
            char who[48] = "";
            int at = 0;
            for (int c = 0; c < num_players && at < (int)sizeof who - 12; ++c) {
                if (g_tick_pausers & (1u << c)) {
                    at += snprintf(who + at, sizeof who - at, "%s%s", at ? ", " : "", c == local_control ? "you" : "");
                    if (c != local_control) {
                        at += snprintf(who + at, sizeof who - at, "player %d", c + 1);
                    }
                }
            }
            utility::screen(fmt::format("Paused by {}{}", who,
                g_menu_paused ? " (Esc or Start to resume)" : ""), 0xFFFFFFFF);
        }
    }
    input.mFlags = local_pause_wanted() ? kInputPause : 0;
    input.mRules = local_control == 0 ? host_rules::in_force() : 0;
    g_pause_from_inputs = true;
    if (sDevil4Pad* pad = game_pad()) {
        // the user pad (sDevil4Pad::getUserPadId 0x485380: +0x9D4 set = the id at +0x9D0) is the one control 0's input
        // goes to, not the first one this machine has plugged in
        if (!g_user_pad_saved) {
            g_user_pad_saved = true;
            std::memcpy(g_user_pad_words, (const uint8_t*)pad + 0x9D0, sizeof g_user_pad_words);
        }
        *(int32_t*)((uint8_t*)pad + 0x9D0) = 0;
        *((uint8_t*)pad + 0x9D4) = 1;
    }
    // Demo playback: submit the recording's entry for the next advanced frame (peeked; the
    // cursor moves after the pump). When the file ends, the live pad built above resumes.
    if (const NetplayInputInfo* recorded = g_demo.online_play() ? g_demo.online_input() : nullptr) {
        input = *recorded;
    }
    gekko_add_local_input(session, local_control, &input);

    int event_count = 0;
    GekkoSessionEvent** events = gekko_session_events(session, &event_count);
    for (int i = 0; i < event_count; ++i) {
        if (events[i]->type == GekkoPlayerDisconnected || events[i]->type == GekkoPlayerConnected) {
            const bool gone = events[i]->type == GekkoPlayerDisconnected;
            char text[96];
            snprintf(text, sizeof text, "session: player %d %s at f%d", (gone ? events[i]->data.disconnected.handle
                : events[i]->data.connected.handle) + 1, gone ? "disconnected" : "connected", g_tick_frame);
            probe_log(text);
            if (gone && events[i]->data.disconnected.handle == 0 && local_control != 0) {
                g_host_gone = true;   // the actors were added in player order: handle 0 is player 1, the host
            }
        }
        if (events[i]->type == GekkoDesyncDetected) {
            const auto& desync = events[i]->data.desynced;
            if (resync_on_mismatch((int)desync.frame, local_control == 0)) {
                continue;
            }
            // the dump has to run for every event (the pairing is by checksum name); the
            // stress loop caps its screen text, this overlay only ever sees one frame's
            // events, so nothing here needs capping
            utility::screen(fmt::format("DESYNC f{} now {:08X} was {:08X}", desync.frame, desync.local_checksum, desync.remote_checksum),
                0xFF4C4CFF);
            {
                static int logged = 0;
                if (logged++ < 200) {
                    char text[96];
                    snprintf(text, sizeof text, "DESYNC f%d local %08X remote %08X", (int)desync.frame,
                        desync.local_checksum, desync.remote_checksum);
                    probe_log(text);
                }
            }
            dump_desync_states((int)desync.frame, desync.local_checksum, desync.remote_checksum);
            flush_latest_saves((int)desync.frame);
        }
    }

    const SessionPumpResult result = pump_gekko_events(session, main, *ctx, num_players);
    resync_step(main, *ctx, local_control == 0, prediction_window, num_players);

    // One demo entry per advanced frame on both sides: a stalled frame's submit is a
    // duplicate the input buffer drops, and playback moves one entry per forward tick.
    if (g_demo.online_play()) {
        g_demo.advance(static_cast<size_t>(result.forward_ticks));
    } else if (result.forward_ticks > 0) {
        g_demo.record(input);
    }

    // TEMP demo debug (remove): per-frame session/game stats while a recorded run plays back
    if (g_demo.online_play()) {
        const auto [used, total] = g_demo.progress();
        const uintptr_t p1 = player_info::player(0);
        const uintptr_t p2 = player_info::player(1);
        utility::screen(fmt::format(
            "demo {}/{} | f{} ticks {} fwd {} saves {} loads {} | on {:08X} trg {:08X} stick {:+.2f},{:+.2f} | p1 {:.1f},{:.1f} p2 {:.1f},{:.1f}",
            used, total, g_tick_frame, result.ticks, result.forward_ticks, result.saves, result.loads,
            input.mBtnOn, input.mBtnTrg, input.mAnlgX, input.mAnlgY,
            p1 ? *(const float*)(p1 + 0x30) : 0.0f, p1 ? *(const float*)(p1 + 0x38) : 0.0f,
            p2 ? *(const float*)(p2 + 0x30) : 0.0f, p2 ? *(const float*)(p2 + 0x38) : 0.0f),
            0xFFF6FF00);
    }

    if (result.forward_ticks > 1) {
        // diagnostics: more than one forward tick in a presented frame (the native prelude / tail ran once)
        static int logged = 0;
        if (logged++ < 40) {
            char text[120];
            snprintf(text, sizeof text, "pump: %d forward ticks, %d ticks, %d loads in one frame (last f%d)",
                result.forward_ticks, result.ticks, result.loads, g_tick_frame);
            probe_log(text);
        }
    }
    if (result.rollback_broke) {
        if (result.save_refused) {
            // A pack that does not fit or a capture that refuses leaves the ring
            // compromised for this window; the pump kept the frame counter aligned.
            utility::screen("online: a state save was refused; desyncs likely until the next stage",
                0xFF4C4CFF);
        } else {
            // A restore refused: a unit appeared or vanished inside the window (a coop revive
            // respawn does exactly that). The ring states no longer match the live unit set;
            // desyncs from here are expected until the next stage restarts the session.
            utility::screen("online: restore refused inside the window; desyncs likely until the next stage",
                0xFF4C4CFF);
        }
    }
}

void OnlineComponent::after_move(sDevil4Main* main) {}

void OnlineComponent::on_frame()
{
    if (coop_prep_pending) {
        coop_prep_pending = false;
        prepare_coop();
    }
    if (lobby_pending) {
        lobby_pending = false;
        if (!open_lobby()) {
            connect_requested = false;   // the port is taken: nothing to connect through
        }
        test_actions::rng_skew(local_control);
    }
    lobby_frame();
    test_actions::on_frame();
    if (g_to_mission_menu) {
        g_to_mission_menu = false;
        online_back_to_menu();
    }
}

// The extra players exist by now (Coop::on_stage_start runs first); a session started in
// an earlier stage carries stale saved states, so restart at every stage. Both machines
// have to be in the same stage - GekkoNet syncs from wherever each side starts. Nothing
// runs until Connect armed it: no session in the main menu.
// A session starts at a stage the host started for everyone (do_start armed it on every machine), or with the -plN
// command line; any other stage is single player.
// The input delay from the ping (auto_delay). A machine waits (a stall) when the others' input for a frame arrives
// later than its input delay plus the prediction window, so the delay covers the one-way trip (half the round
// trip), about two frames of sending and pacing and one of jitter, past the window: 2 (the least) up to ~200 ms,
// ~3 at 250 ms, ~10 at 500 ms. The window stays put: a rollback re-simulates every frame back to the guess, ~6 ms a
// frame here, so deeper ones cost hitches instead. It grows at once and shrinks once it could be 2 frames lower for
// 5 s on end, and a raise of 1-2 frames waits until the need has lasted 1 s (the measured ping wobbles by 50 ms at a
// steady 500: no flapping); the next room's session starts from it. A raise is 3 frames at most and 0.5 s apart, and
// the session's first second isn't read (the ping of the sync handshake spikes: 864 ms at a steady 500 ms, which put
// the delay at 21 for a moment). The change shows in this machine's inputs (the last one repeated, or some dropped:
// GekkoNet's InputBuffer::SetDelay), so every machine plays the same.
void OnlineComponent::update_auto_delay()
{
    if (!auto_delay || !session || local_control < 0 || local_control >= MAX_PLAYERS || avg_ping_ms <= 0) {
        return;
    }
    if (auto_delay_cooldown > 0) {
        --auto_delay_cooldown;
    }
    if (++auto_delay_frames < 60) {
        return;
    }
    const int need = (int)std::ceil(avg_ping_ms * 0.5f / kFrameMs + 3.0f) - (int)prediction_window;
    const int target = std::clamp(need, 2, (int)kMaxLocalDelay);
    GekkoPlayer& me = peers[local_control];
    bool change = false;
    int next = target;
    if (target > me.local_delay) {
        // 3 frames short or more: at once; 1-2 frames (the ping's wobble at a steady link): once it lasts 1 s
        ++auto_delay_raise_frames;
        change = auto_delay_cooldown == 0 && (target >= me.local_delay + 3 || auto_delay_raise_frames >= 60);
        next = std::min(target, (int)me.local_delay + 3);
        auto_delay_lower_frames = 0;
    } else if (target <= me.local_delay - 2) {
        // never lowered in a session: GekkoNet drops queued inputs to lower it, which the other machines may already
        // hold for those frames (a session played with the delay going 8 -> 5 split at the next frame); the next
        // session (every stage start) begins with it
        if (++auto_delay_lower_frames >= 300 && auto_delay_next_session != target) {
            auto_delay_next_session = target;
            char text[96];
            snprintf(text, sizeof text, "input delay %d -> %d frames from the next stage (ping %d ms)", (int)me.local_delay,
                target, avg_ping_ms);
            probe_log(text);
        }
    } else {
        auto_delay_lower_frames = 0;
    }
    if (target <= me.local_delay) {
        auto_delay_raise_frames = 0;
    }
    if (!change) {
        return;
    }
    char text[96];
    snprintf(text, sizeof text, "input delay %d -> %d frames (ping %d ms)", (int)me.local_delay, next, avg_ping_ms);
    probe_log(text);
    me.local_delay = (uint8_t)next;
    auto_delay_lower_frames = 0;
    auto_delay_raise_frames = 0;
    auto_delay_cooldown = 30;
    gekko_set_local_delay(session, me.handle, me.local_delay);
}

bool OnlineComponent::session_wanted() const
{
    if (!connect_requested) {
        return false;
    }
    if (lobby_kind == lobby::Kind::Fixed) {
        return true;   // the command line's own start (-arcade), every machine at once
    }
    return lobby::local() >= 0 && num_players >= 2 && ArcadeMode::launches_taken() != launch_mark;
}

// Player 1 is the start's character: a plugin character the host picked (character_select at the start), or in
// Bloody Palace the menu's base (the same); a stage where it isn't can't play together: said on screen (uPlayer
// mPlayerID +0x1494: 0 Dante, 1 Nero).
void OnlineComponent::check_start_character() const
{
    const uintptr_t p1 = player_info::player(0);
    if (lobby_kind == lobby::Kind::Fixed || !p1) {
        return;
    }
    std::string text;
    if (!last_start.player1.empty()) {
        const int want = lobby::character_number(last_start.player1);
        const int here = player_types::of(p1);
        if (want >= 0 && here == want) {
            return;
        }
        const char* here_name = player_types::name(here);
        text = fmt::format("netplay: player 1 is {} here, but the start says {}: this stage won't play the same as the "
            "others'", here_name ? here_name : "?", name_text(last_start.player1));
    } else {
        if (!last_start.bloody_palace) {
            return;
        }
        const bool want_nero = last_start.character >= 4;
        const bool nero = *(const uint32_t*)(p1 + 0x1494) == 1;
        if (nero == want_nero) {
            return;
        }
        text = fmt::format("netplay: player 1 is {} here, but the start says {}: this stage won't play the same as the "
            "others'", nero ? "Nero" : "Dante", want_nero ? "Nero" : "Dante");
    }
    probe_log(text.c_str());
    utility::screen(std::move(text), 0xFF4C4CFF);
}

void OnlineComponent::on_stage_start()
{
    if (!session_wanted()) {
        return;
    }
    run_started = true;
    check_start_character();
    hold_synced_lines(true);   // until the session's first tick
    if (session) {
        end_session();
    }
    start_session((uint8_t)num_players, prediction_window);
}

void OnlineComponent::on_stage_end()
{
    end_session();
    hold_synced_lines(false);
}

// Launch-line arming: -netplay -plN local|<address> [-plNport <port>], e.g.
//   A: -netplay -pl0 local -pl0port 7000 -pl1 127.0.0.1 -pl1port 7001
//   B: -netplay -pl0 127.0.0.1 -pl0port 7000 -pl1 local -pl1port 7001
// -plN "local" makes this machine play control N; otherwise the token is the peer
// address of that control. -plNport sets control N's port (defaults 7000+N). Any -plN
// arms the connect and enables coop for that player count; the session itself starts at
// the next stage load. (-mutex and -arcade/-character/-difficulty/-mission on the same
// line are handled by MultipleGameInstances and ArcadeMode.)
void OnlineComponent::arm_from_command_line()
{
    char value[MAX_PATH] = {};
    // -host [-port <port>]: this machine hosts; -join <ip:port>: it joins that host, which hands out the players
    const bool host_arg = utility::check_argument("-host");
    if (host_arg || utility::get_argument("-join", value, sizeof value)) {
        if (host_arg) {
            lobby_kind = lobby::Kind::Host;
            const int port = utility::get_argument("-port");
            if (port > 0 && port < 65536) {
                host_port = (uint16_t)port;
            }
            auto_start_players = std::clamp(utility::get_argument("-players"), 0, (int)lobby::kMaxPlayers);
            if (utility::check_argument("-bp")) {
                start_kind = 1;
                start_floor = std::clamp(utility::get_argument("-bp"), 1, 101);
            } else if (utility::get_argument("-mission") > 0) {
                start_kind = 0;
                start_mission = std::clamp(utility::get_argument("-mission"), 1, 20);
            }
            if (utility::get_argument("-difficulty") >= 0) {
                start_difficulty = std::clamp(utility::get_argument("-difficulty"), 0, 6);
            }
            auto_start_character = utility::get_argument("-character");
            char player1_arg[64] = {};
            if (utility::get_argument("-p1char", player1_arg, sizeof player1_arg)) {
                start_pick = player1_arg;   // player 1 as a registered character by name (-p1char Vergil)
            }
        } else {
            lobby_kind = lobby::Kind::Join;
            strncpy_s(join_address, value, _TRUNCATE);
        }
        armed_by_command_line = true;
        lobby_pending = true;   // the session starts with the host's start for everyone, as from the panel
        ArcadeMode::hold_own_start(true);   // -arcade's own start would run before the lobby opens
        utility::screen(host_arg ? fmt::format("netplay: hosting on port {} (command line)", host_port)
                                : fmt::format("netplay: joining {} (command line)", join_address), 0xFF9ACDFF);
        return;
    }
    int highest = -1;
    int local = -1;
    for (int control = 0; control < MAX_PLAYERS; ++control) {
        char name[16];
        sprintf_s(name, "-pl%d", control);
        if (!utility::get_argument(name, value, sizeof value)) {
            continue;
        }
        highest = control;
        if (_stricmp(value, "local") == 0) {
            local = control;
        }
        else {
            strncpy_s(peers[control].address_cstr, value, _TRUNCATE);
        }
        sprintf_s(name, "-pl%dport", control);
        if (utility::get_argument(name, value, sizeof value)) {
            peers[control].port = (uint16_t)atoi(value);
        }
        sprintf_s(name, "-pl%dchar", control);
        char character_arg[64] = {};
        if (utility::get_argument(name, character_arg, sizeof character_arg)) {
            // a registry number, or a name ("Vergil", "pl030"): a name is the same character on every machine, a
            // number follows the order plugins load in
            char* end = nullptr;
            const long number = std::strtol(character_arg, &end, 10);
            const int character = end != character_arg && *end == 0 ? (int)number : player_types::find(character_arg);
            if (character >= 0 && character < player_types::count()) {
                coop::players[control].character = character;
            }
        }
    }
    if (highest < 0) {
        return;
    }
    if (local >= 0) {
        local_control = local;
    }
    netplay_settings::get().online.split = utility::check_argument("-onlinesplit");
    const int c = utility::get_argument("-localdelay");
    if (c >= 0) {
        peers[local_control].local_delay = c;
    }
    num_players = highest + 1;
    lobby_kind = lobby::Kind::Fixed;
    armed_by_command_line = true;
    connect_requested = true;
    coop_prep_pending = true;
    lobby_pending = true;
    utility::screen(fmt::format("netplay: armed from the command line, {} players, local {}",
        num_players, local_control), 0xFF9ACDFF);
}

// The online part of the Co-op panel (Coop::on_gui_frame draws the players and the rules above it).
void OnlineComponent::draw_ui()
{
    const bool open = lobby::is_open();
    if (!open) {
        sync_player_count();   // the Co-op panel's Players count, above
        int role = lobby_kind == lobby::Kind::Join ? 1 : 0;
        ImGui::RadioButton(_("Host"), &role, 0);
        ImGui::SameLine();
        ImGui::RadioButton(_("Join"), &role, 1);
        ImGui::SameLine();
        gui::help_marker(_("Host: you are player 1, the others join you, and the players and the rules are yours. Join: "
                           "type the host's address; the host tells your machine which player it plays and where the "
                           "others are"));
        lobby_kind = role == 1 ? lobby::Kind::Join : lobby::Kind::Host;
        if (lobby_kind == lobby::Kind::Host) {
            ImGui::SetNextItemWidth(Mod::sameLineItemWidth / 2.0f);
            ImGui::InputScalar(_("Port"), ImGuiDataType_U16, &host_port);
            ImGui::SameLine();
            gui::help_marker(_("The UDP port the others join on (they type your address and this port). It has to reach "
                               "this machine: forward it on the router, or play over a virtual LAN (Tailscale, ZeroTier, "
                               "Radmin)"));
            if (ImGui::Button(_("Open the lobby"))) {
                open_lobby();
            }
            ImGui::SameLine();
            gui::help_marker(_("Opens the port and waits for the others to join. Players join in order (player 2, 3, 4); "
                               "someone who joins during a stage plays from the next one"));
        } else {
            ImGui::SetNextItemWidth(Mod::sameLineItemWidth);
            ImGui::InputText(_("Host's address"), join_address, sizeof join_address);
            ImGui::SameLine();
            gui::help_marker(_("The host's address and port, e.g. 100.64.0.5:7000: its address on the virtual LAN, or its "
                               "public address with the port forwarded"));
            ImGui::PushID("join_button");   // the role's "Join" radio above has the same label
            if (ImGui::Button(_("Join"))) {
                open_lobby();
            }
            ImGui::PopID();
            ImGui::SameLine();
            gui::help_marker(_("Finds the host. Everything else (which player you play, the others, the rules) comes "
                               "from the host"));
        }
    } else {
        if (lobby::local() < 0) {
            ImGui::Text(_("Joining %s: waiting for the host"), join_address);
        } else if (lobby::kind() == lobby::Kind::Fixed) {
            ImGui::Text(_("Player %d of %d (command line)"), local_control + 1, num_players);
        } else if (lobby::host()) {
            ImGui::Text(_("Hosting on port %u: %d players"), (unsigned)lobby::port(), num_players);
        } else {
            ImGui::Text(_("You play player %d of %d"), local_control + 1, num_players);
        }
        int here = 1;
        for (int i = 0; i < num_players; ++i) {
            if (i != local_control && lobby::peer(i).connected) {
                ++here;
            }
        }
        if (session) {
            ImGui::Text(_("In a session: ping %d ms, frames ahead %.2f, input delay %d"), avg_ping_ms, frames_ahead,
                local_control >= 0 && local_control < MAX_PLAYERS ? (int)peers[local_control].local_delay : 0);
        } else if (lobby::local() >= 0 && num_players < 2) {
            ImGui::TextUnformatted(_("Waiting for players to join"));
        } else if (lobby::all_connected()) {
            ImGui::TextUnformatted(_("Everyone is here"));
        } else if (lobby::local() >= 0) {
            ImGui::Text(_("Waiting for the other players (%d of %d here)"), here, num_players);
        }
        draw_code_check();
        if (lobby::host()) {
            draw_start_picker();
        } else if (lobby::local() >= 0) {
            ImGui::TextDisabled(_("Player 1 starts the stage: wait in the Mission Menu"));
        }
        if (ImGui::Button(_("Leave"))) {
            leave(LeaveKind::Menu);
        }
        ImGui::SameLine();
        gui::help_marker(_("Ends the session and closes the port. In a stage played together, this machine goes back "
                           "to the Mission Menu (a guest also does when the host leaves)"));
    }

    bool split = netplay_settings::get().online.split;
    ImGui::Checkbox(_("Split screen online"), &split);
    netplay_settings::get().online.split = split;
    ImGui::SameLine();
    gui::help_marker(_("Off: each machine shows only its own player's view, full screen, with that player's HUD. On: every "
                  "player's view on each screen, as in local co-op. Only changes what is drawn"));

#if defined(_DEBUG) || !defined(PUBLIC_BUILD)
    // timing values for test runs (dev builds): a public build keeps the defaults
    if (ImGui::TreeNode(_("Advanced"))) {
        if (open) {
            ImGui::BeginDisabled();
        }
        ImGui::SetNextItemWidth(Mod::sameLineItemWidth / 2.0f);
        ImGui::InputScalar(_("Prediction window"), ImGuiDataType_U8, &prediction_window);
        if (prediction_window > kMaxPredictionWindow) {
            prediction_window = kMaxPredictionWindow;
        }
        ImGui::SameLine();
        gui::help_marker(_("How many frames this machine may run ahead of the other players' input before it waits "
                      "for it (rolling back when the guess was wrong)"));
        ImGui::Checkbox(_("Automatic input delay"), &auto_delay);
        ImGui::SameLine();
        gui::help_marker(_("The input delay follows the ping during a session: just enough that this machine doesn't "
                           "wait for the others' input (2 frames on a LAN, about 3 at 250 ms, 10 at 500 ms). Off: the "
                           "Local delay below"));
        if (auto_delay) {
            ImGui::BeginDisabled();
        }
        ImGui::SetNextItemWidth(Mod::sameLineItemWidth / 2.0f);
        ImGui::InputScalar(_("Local delay"), ImGuiDataType_U8, &peers[local_control].local_delay);
        if (peers[local_control].local_delay > kMaxLocalDelay) {
            peers[local_control].local_delay = kMaxLocalDelay;
        }
        ImGui::SameLine();
        gui::help_marker(_("Frames this machine's input waits before it's used: more delay, fewer rollbacks and "
                           "fewer waits"));
        if (auto_delay) {
            ImGui::EndDisabled();
        }
        if (open) {
            ImGui::EndDisabled();
        }
        if (ImGui::Checkbox(_("Record online demo"), &demo_record)) {
            if (demo_record) {
                g_demo.start(Demo::Mode::OnlineRecord);
            } else {
                g_demo.finish();
            }
        }
        ImGui::SameLine();
        gui::help_marker(_("Writes this machine's inputs to inputs_online_<pid>.demo when the session ends"));
        ImGui::TreePop();
    }
#endif
}

// The online rows follow the Co-op panel's Players count while no lobby is open.
// The code check: each guest's list against the host's (on the host), the host's against this one's (a guest).
void OnlineComponent::check_code()
{
    const std::string& mine = session_check::code_text();
    std::string theirs;
    for (int i = 0; i < num_players && i < lobby::kMaxPlayers; ++i) {
        CodeCheck& c = code_check[i];
        const bool have = lobby::host() ? i > 0 && lobby::guest_blob(i, lobby::Blob::Code, theirs)
                                        : i == 0 && lobby::host_blob(lobby::Blob::Code, theirs);
        if (!have || (c.known && theirs == c.seen)) {
            continue;
        }
        char who[24];
        snprintf(who, sizeof who, i == 0 ? "the host" : "player %d", i + 1);
        c.known = true;
        c.seen = theirs;
        c.differs = session_check::differences(mine, theirs, who);
        char text[200];
        snprintf(text, sizeof text, "lobby: code of %s %s", who, c.differs.empty() ? "matches" : "differs:");
        probe_log(text);
        std::string list;
        for (const std::string& s : c.differs) {
            probe_log(("  " + s).c_str());
            list += (list.empty() ? "" : ", ") + s;
        }
        if (!c.differs.empty()) {
            utility::screen(i == 0 ? fmt::format("netplay: your code differs from the host's: {}: the games can go out "
                                                "of sync (see the lobby)", list)
                                  : fmt::format("netplay: {}'s code differs: {}: the games can go out of sync (see the "
                                                "lobby)", who, list),
                0xFF4CB4FF);
        }
    }
}

// Between sessions, every two seconds: this machine's files out, the others' checked against this disk.
void OnlineComponent::check_files()
{
    if (--files_refresh > 0) {
        return;
    }
    files_refresh = 120;
    std::string texts[lobby::kMaxPlayers];
    bool have[lobby::kMaxPlayers] = {};
    std::vector<std::string> also;
    for (int i = 0; i < num_players && i < lobby::kMaxPlayers; ++i) {
        have[i] = lobby::host() ? i > 0 && lobby::guest_blob(i, lobby::Blob::Files, texts[i])
                                : i == 0 && lobby::host_blob(lobby::Blob::Files, texts[i]);
        if (have[i]) {
            const std::vector<std::string> theirs = loaded_files::paths(texts[i]);
            also.insert(also.end(), theirs.begin(), theirs.end());
        }
    }
    const std::string mine = "files\n" + loaded_files::text(also);   // never empty: an empty blob isn't sent
    if (mine != files_sent) {
        files_sent = mine;
        lobby::set_blob(lobby::Blob::Files, mine);
    }
    for (int i = 0; i < num_players && i < lobby::kMaxPlayers; ++i) {
        if (!have[i]) {
            continue;
        }
        char who[24];
        snprintf(who, sizeof who, i == 0 ? "the host" : "player %d", i + 1);
        std::vector<std::string> differs = loaded_files::differences(texts[i], who);
        FileCheck& f = file_check[i];
        if (f.known && differs == f.differs) {
            continue;
        }
        const bool news = !differs.empty() && differs != f.differs;
        f.known = true;
        f.differs = std::move(differs);
        const int listed = (int)std::count(texts[i].begin(), texts[i].end(), '\n') - 1;
        char text[160];
        snprintf(text, sizeof text, "lobby: files of %s (%d): %s", who, listed,
            f.differs.empty() ? "the same" : (std::to_string(f.differs.size()) + " differ:").c_str());
        probe_log(text);
        for (size_t k = 0; k < f.differs.size() && k < 60; ++k) {
            probe_log(("  " + f.differs[k]).c_str());
        }
        if (news) {
            utility::screen(fmt::format("netplay: {} of the loose files differ from {}'s: the games can go out of sync "
                                       "where they're used (see the lobby)", f.differs.size(), who), 0xFF4CB4FF);
        }
    }
}

// The host: every guest's file list arrived and was checked (the command line's start waits for it, so the lobby has
// said what differs before the stage loads).
bool OnlineComponent::files_known() const
{
    for (int i = 1; i < num_players && i < lobby::kMaxPlayers; ++i) {
        if (!file_check[i].known) {
            return false;
        }
    }
    return true;
}

// The host: every guest's code list arrived and was checked (differences don't hold the start, the lobby shows them,
// except a plugin whose character is in use: character_problems).
bool OnlineComponent::code_known() const
{
    for (int i = 1; i < num_players && i < lobby::kMaxPlayers; ++i) {
        if (!code_check[i].known) {
            return false;
        }
    }
    return true;
}

// The host: its settings as they are now (Blob::Settings), sent when they changed.
void OnlineComponent::refresh_host_settings()
{
    if (!session_settings::enabled()) {
        return;
    }
    std::string text = session_settings::host_text();
    if (text == settings_sent) {
        return;
    }
    if (!settings_sent.empty()) {
        std::string list;
        int n = 0;
        for (const std::string& s : session_settings::differences(settings_sent, text)) {
            if (++n <= 8) {
                list += (list.empty() ? "" : ", ") + s;
            }
        }
        char line[400];
        snprintf(line, sizeof line, "lobby: settings changed (%d): %s%s", n, list.c_str(), n > 8 ? ", ..." : "");
        probe_log(line);
    }
    settings_hash = lobby::text_hash(text);
    settings_sent = std::move(text);
    lobby::set_blob(lobby::Blob::Settings, settings_sent);
}

// A guest: the host's settings, when they arrive or change (between runs only).
void OnlineComponent::take_host_settings()
{
    std::string text;
    if (!session_settings::enabled() || !lobby::host_blob(lobby::Blob::Settings, text)) {
        return;
    }
    const uint32_t h = lobby::text_hash(text);
    if (h == settings_hash) {
        return;
    }
    settings_hash = h;
    session_settings::Report r;
    if (!session_settings::apply(text, r)) {
        probe_log("lobby: the host's settings didn't read");
        utility::screen(_("netplay: the host's settings couldn't be read here: the stage can't start"), 0xFF4C4CFF);
        return;
    }
    lobby::set_settings_applied(h);
    std::string list;
    for (const std::string& s : r.changed) {
        list += (list.empty() ? "" : ", ") + s;
    }
    char line[120];
    snprintf(line, sizeof line, "lobby: playing by the host's settings: %zu mods changed%s", r.changed.size(),
        list.empty() ? "" : ":");
    probe_log(line);
    if (!list.empty()) {
        probe_log(("  " + list).c_str());
    }
    for (const std::string& s : r.refused) {
        probe_log(("  not taken: " + s).c_str());
    }
    if (!r.changed.empty()) {
        utility::screen(fmt::format("netplay: you play by the host's settings ({} mods changed)", r.changed.size()),
            0xFF9ACDFF);
    }
    if (!r.refused.empty()) {
        utility::screen(fmt::format("netplay: {} of the host's settings didn't take here (the netplay log names them)",
            r.refused.size()), 0xFF4C4CFF);
    }
}

// The host: every guest plays by its settings as they are now.
bool OnlineComponent::settings_ok() const
{
    if (!session_settings::enabled()) {
        return true;
    }
    for (int i = 1; i < num_players && i < lobby::kMaxPlayers; ++i) {
        if (lobby::settings_applied(i) != settings_hash) {
            return false;
        }
    }
    return true;
}

// The code check's lines in the panel: what differs, per machine.
void OnlineComponent::draw_code_check()
{
    if (!large_address_aware()) {
        // not a difference between machines (the check leaves the 4 GB patch out), but this machine's rollback can
        // run out of memory on a long link and stop restoring frames
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
            _("This game exe has only 2 GB of memory: play with DevilMayCry4_DX9_laa.exe"));
        ImGui::PopTextWrapPos();
        ImGui::SameLine();
        gui::help_marker(_("Online play keeps the last frames of the game in memory to roll back to. The plain exe can "
                           "use 2 GB, and on a long link that runs out: rollbacks then stop working and the players go "
                           "out of sync. DevilMayCry4_DX9_laa.exe is the same game with the 4 GB patch (in the game "
                           "folder). Every machine can use it; the code check doesn't count the patch"));
    }
    for (int i = 0; i < num_players && i < lobby::kMaxPlayers; ++i) {
        const CodeCheck& c = code_check[i];
        if (i == local_control || (!lobby::host() && i != 0) || !c.known || c.differs.empty()) {
            continue;
        }
        std::string list;
        for (size_t k = 0; k < c.differs.size(); ++k) {
            list += (k ? ", " : "") + c.differs[k];
        }
        ImGui::PushTextWrapPos(0.0f);   // the list can be longer than the panel
        if (i == 0) {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), _("Your code differs from the host's: %s"), list.c_str());
        } else {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), _("Player %d's code differs: %s"), i + 1, list.c_str());
        }
        ImGui::PopTextWrapPos();
        ImGui::SameLine();
        gui::help_marker(_("Every machine should run the same game exe, the same dmc4_hook.dll file and the same running "
                           "plugins, compared by their contents: two builds of one version still differ, so share one "
                           "build's files. The 4 GB patch of the exe doesn't count. The stage still starts (unless it's "
                           "the plugin of a character in the session), but the games can go out of sync wherever the "
                           "code differs. Nothing is sent: the one who differs gets the files themselves"));
    }
    for (int i = 0; i < num_players && i < lobby::kMaxPlayers; ++i) {
        const FileCheck& f = file_check[i];
        if (i == local_control || (!lobby::host() && i != 0) || f.differs.empty()) {
            continue;
        }
        ImGui::PushTextWrapPos(0.0f);
        if (i == 0) {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), _("%d of your loose files differ from the host's"),
                (int)f.differs.size());
        } else {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), _("%d of player %d's loose files differ from yours"),
                (int)f.differs.size(), i + 1);
        }
        ImGui::PopTextWrapPos();
        ImGui::SameLine();
        std::string help = _("Loose files under nativePC that one game loaded and the other lacks or has with other "
                             "contents: stage collision and schedulers, placements, motions, attack and defence "
                             "tables, chains, the MoveDef and ModelExtension lists. Every machine simulates everything, "
                             "so the games go out of sync where such a file is used. Copy the files across (mod "
                             "manager packages included) and restart the game; nothing is sent. The stage still "
                             "starts.");
        help += "\n";
        for (size_t k = 0; k < f.differs.size() && k < 24; ++k) {
            help += "\n" + f.differs[k];
        }
        if (f.differs.size() > 24) {
            help += "\n...";
        }
        gui::help_marker(help.c_str());
    }
    if (!session_settings::enabled() || !lobby::all_connected()) {
        return;
    }
    if (lobby::host()) {
        for (int i = 1; i < num_players && i < lobby::kMaxPlayers; ++i) {
            if (lobby::settings_applied(i) != settings_hash) {
                ImGui::TextDisabled(_("Player %d: your settings are on their way"), i + 1);
                ImGui::SameLine();
                gui::help_marker(_("Every machine plays by the host's settings: the stage can start once every "
                                   "player has them. What only changes what a player sees or hears stays theirs"));
            }
        }
    } else {
        ImGui::TextDisabled(session_settings::borrowed() || settings_hash ? _("You play by the host's settings")
                                                                         : _("The host's settings are on their way"));
        ImGui::SameLine();
        gui::help_marker(_("Every machine plays by the host's settings: the greyed controls are the host's. Your own "
                           "come back when you leave, and Save Config keeps writing yours. What only changes what you "
                           "see or hear (graphics, displays, the HUD, the window, tools, pads) stays yours"));
    }
}

// The host's roster (Host / Join): which player this machine plays, how many there are, and where the others are.
void OnlineComponent::take_roster()
{
    if (lobby::local() >= 0) {
        local_control = lobby::local();
    }
    const int n = lobby::players();
    if (n >= 1) {
        num_players = std::min(n, (int)MAX_PLAYERS);
        if (Coop* coop = get_coop_mod()) {
            coop->player_num = (unsigned)std::clamp(num_players, 2, (int)MAX_PLAYERS);
        }
    }
    for (int i = 0; i < (int)MAX_PLAYERS; ++i) {
        if (i == local_control) {
            peers[i].port = lobby::port();
            continue;
        }
        const std::string a = lobby::address(i);
        const size_t colon = a.rfind(':');
        if (colon == std::string::npos) {
            continue;
        }
        strncpy_s(peers[i].address_cstr, a.substr(0, colon).c_str(), _TRUNCATE);
        peers[i].port = (uint16_t)std::atoi(a.c_str() + colon + 1);
    }
    char text[120];
    snprintf(text, sizeof text, "lobby: roster %u, player %d of %d", lobby::roster_serial(), lobby::local() + 1,
        lobby::players());
    probe_log(text);
    if (lobby::local() > 0) {
        utility::screen(fmt::format("netplay: you play player {} of {}", lobby::local() + 1, lobby::players()), 0xFF9ACDFF);
    }
}

void OnlineComponent::sync_player_count()
{
    if (Coop* coop = get_coop_mod()) {
        num_players = std::clamp((int)coop->player_num, 2, (int)MAX_PLAYERS);
    }
    local_control = std::clamp(local_control, 0, num_players - 1);
}

void OnlineComponent::draw_start_picker()
{
    static const char* kinds[] = { "Mission", "Bloody Palace" };
    static const char* difficulties[] = { "Human", "Devil Hunter", "Son of Sparda", "Dante Must Die",
        "Legendary Dark Knight", "Heaven or Hell", "Hell and Hell" };
    static const char* characters[] = { "Nero", "Dante", "Super Nero", "Super Dante" };
    ImGui::SetNextItemWidth(Mod::sameLineItemWidth);
    ImGui::Combo(_("Start"), &start_kind, kinds, IM_ARRAYSIZE(kinds));
    ImGui::SameLine();
    gui::help_marker(_("What every machine starts when you press Start for everyone below, from its Mission Menu"));
    ImGui::SetNextItemWidth(Mod::sameLineItemWidth);
    if (start_kind == 0) {
        ImGui::InputInt(_("Mission"), &start_mission, 1, 1);
        start_mission = std::clamp(start_mission, 1, 20);
        ImGui::SameLine();
        gui::help_marker(_("The mission every machine starts (1-20)"));
        ImGui::SetNextItemWidth(Mod::sameLineItemWidth);
        ImGui::Combo(_("Difficulty"), &start_difficulty, difficulties, IM_ARRAYSIZE(difficulties));
        ImGui::SameLine();
        gui::help_marker(_("The mission's difficulty, the same for everyone"));
    } else {
        ImGui::InputInt(_("Floor"), &start_floor, 1, 10);
        start_floor = std::clamp(start_floor, 1, 101);
        ImGui::SameLine();
        gui::help_marker(_("The Bloody Palace floor every machine starts from (1-101)"));
    }
    // the menu's four, then every registered character beyond the bases (a plugin's), by name
    std::vector<const char*> items(std::begin(characters), std::end(characters));
    for (int character = 0; character < player_types::count(); ++character) {
        if (character != player_types::kNero && character != player_types::kDante && player_types::name(character)) {
            items.push_back(player_types::name(character));
        }
    }
    int current = std::clamp(start_character, 0, (int)IM_ARRAYSIZE(characters) - 1);
    for (size_t item = IM_ARRAYSIZE(characters); item < items.size() && !start_pick.empty(); ++item) {
        if (_stricmp(items[item], start_pick.c_str()) == 0) {
            current = (int)item;
        }
    }
    ImGui::SetNextItemWidth(Mod::sameLineItemWidth);
    if (ImGui::Combo(_("Player 1 as"), &current, items.data(), (int)items.size())) {
        if (current < (int)IM_ARRAYSIZE(characters)) {
            start_character = current;
            start_pick.clear();
        } else {
            start_pick = items[current];
        }
    }
    ImGui::SameLine();
    gui::help_marker(_("Your character (players 2-4 pick theirs above). Characters added by plugins are listed after "
                       "the game's: every machine needs the same plugin DLL to start"));
    bool everyone_ready = lobby::all_connected();
    for (int i = 0; i < num_players; ++i) {
        if (i != local_control && lobby::peer(i).where != lobby::Where::MissionMenu) {
            everyone_ready = false;
        }
    }
    const bool here_in_menu = mission_menu::in_mission_menu();
    const std::vector<std::string> problems = character_problems();
    const bool can_start = lobby::all_connected() && code_known() && settings_ok() && everyone_ready && here_in_menu &&
        problems.empty();
    if (!can_start) {
        ImGui::BeginDisabled();
    }
    if (ImGui::Button(_("Start for everyone"))) {
        start_for_everyone();
    }
    if (!can_start) {
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    gui::help_marker(_("Every machine starts it at once, from its Mission Menu: everyone, you included, has to be in "
                       "it (each player waits there). The stage and Player 1's character are the ones picked here, "
                       "on every machine; don't pick a mission or a character in the game's own menu"));
    if (start_id && !lobby::start_confirmed()) {
        ImGui::SameLine();
        ImGui::TextDisabled(_("(sending)"));
    } else if (lobby::all_connected() && !code_known()) {
        ImGui::SameLine();
        ImGui::TextDisabled(_("(waiting for everyone's code list)"));
    } else if (lobby::all_connected() && !settings_ok()) {
        ImGui::SameLine();
        ImGui::TextDisabled(_("(sending your settings)"));
    } else if (!here_in_menu && lobby::all_connected()) {
        ImGui::SameLine();
        ImGui::TextDisabled(_("(go to your Mission Menu first)"));
    } else if (!everyone_ready && lobby::all_connected()) {
        ImGui::SameLine();
        ImGui::TextDisabled(_("(not everyone is in the Mission Menu)"));
    }
    for (const std::string& problem : problems) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), _("Can't start: %s"), problem.c_str());
        ImGui::PopTextWrapPos();
    }
    if (!problems.empty()) {
        ImGui::SameLine();
        gui::help_marker(_("A character added by a plugin plays only where that plugin runs, and the same DLL file on "
                           "every machine: another build of it plays the character differently and the games go out of "
                           "sync. Share the plugin's DLL, or pick another character"));
    }
}

// The host: what keeps the session's characters from playing the same on every machine, one line each (none: Start
// can go). A guest's pick that isn't registered here, and for every plugin character in use (player 1's pick, players
// 2-4) a guest whose code list hasn't the same DLL of its plugin (session_check's "plugin <file> <hash>" lines). Other
// code differences only warn (draw_code_check).
std::vector<std::string> OnlineComponent::character_problems() const
{
    std::vector<std::string> problems;
    if (!lobby::is_open() || !lobby::host()) {
        return problems;
    }
    std::vector<int> in_use;
    const int pick = start_pick.empty() || auto_start_character >= 0 ? -1 : player_types::find(start_pick.c_str());
    if (pick >= 0) {
        in_use.push_back(pick);
    } else if (!start_pick.empty() && auto_start_character < 0) {
        problems.push_back(fmt::format("player 1's {} isn't on this machine", start_pick));
    }
    for (int i = 1; i < num_players && i < coop::kMaxPlayers && i < lobby::kMaxPlayers; ++i) {
        const lobby::Peer& peer = lobby::peer(i);
        if (i != local_control && peer.connected && !peer.character.empty() && lobby::character_number(peer.character) < 0) {
            problems.push_back(fmt::format("player {} plays {}, which isn't on this machine", i + 1, name_text(peer.character)));
        }
        in_use.push_back(coop::players[i].character);
    }
    const std::string& mine = session_check::code_text();
    std::vector<std::string> checked;
    for (const int character : in_use) {
        const std::string file = plugins::character_file(character);
        if (file.empty() || std::find(checked.begin(), checked.end(), file) != checked.end()) {
            continue;
        }
        checked.push_back(file);
        const std::string line = plugin_line(mine, file);
        const char* character_name = player_types::name(character);
        for (int i = 1; i < num_players && i < lobby::kMaxPlayers; ++i) {
            if (i == local_control || !code_check[i].known) {
                continue;   // a list not in yet holds the start anyway (code_known)
            }
            const std::string theirs = plugin_line(code_check[i].seen, file);
            if (theirs == line) {
                continue;
            }
            const char* what = theirs.empty() ? "doesn't run" : "has another build of";
            problems.push_back(fmt::format("player {} {} {} ({})", i + 1, what, file,
                character_name ? character_name : "?"));
        }
    }
    return problems;
}

// The lobby (Lobby.hpp): opened by Open the lobby / Join (or the command line), closed by Leave; between stages it
// keeps the port.
bool OnlineComponent::open_lobby()
{
    lobby::Config cfg;
    cfg.kind = lobby_kind;
    if (lobby_kind == lobby::Kind::Fixed) {
        sync_player_count();
        cfg.local = local_control;
        cfg.players = num_players;
        cfg.port = peers[local_control].port;
        for (int i = 0; i < num_players && i < lobby::kMaxPlayers; ++i) {
            if (i != local_control) {
                char address[MAX_PATH + 8];
                snprintf(address, sizeof address, "%s:%hu", peers[i].address_cstr, peers[i].port);
                cfg.address[i] = address;
            }
        }
    } else if (lobby_kind == lobby::Kind::Host) {
        cfg.port = host_port;
    } else {
        cfg.host_address = join_address;
        cfg.port = (uint16_t)(host_port + 1);   // the first port tried: the next free one is taken
    }
    if (!mission_menu::install()) {
        utility::screen("netplay: the Mission Menu can't be watched: Start for everyone won't see who is there", 0xFF4C4CFF);
    }
    if (!lobby::open(cfg)) {
        utility::screen(lobby_kind == lobby::Kind::Join ? fmt::format("netplay: no free UDP port from {}", cfg.port)
                                                       : fmt::format("netplay: UDP port {} is already in use", cfg.port),
            0xFF4C4CFF);
        return false;
    }
    roster_seen = lobby::roster_serial() - 1;   // taken at the next frame
    lobby::set_blob(lobby::Blob::Code, session_check::code_text());
    session_settings::apply_test_switch();
    settings_hash = 0;
    settings_sent.clear();
    settings_refresh = 0;
    if (lobby::host()) {
        refresh_host_settings();   // every machine plays by the host's settings
    }
    if (lobby_kind == lobby::Kind::Host) {
        lobby::set_blob(lobby::Blob::Save, session_save::own_text());   // the session plays with the host's save
    }
    if (lobby_kind != lobby::Kind::Fixed) {
        ArcadeMode::hold_own_start(true);   // every machine starts with the host's start
    }
    host_rules::set_role(lobby::host() ? host_rules::Role::Host : host_rules::Role::Guest);
    if (!lobby::host() && !rules_saved) {
        // the host's rules replace these while the lobby is open
        rules_saved = true;
        saved_rules.rules = rules_bits();
        for (int i = 0; i < coop::kMaxPlayers; ++i) {
            saved_rules.character[i] = coop::players[i].character;
        }
    }
    return true;
}

// The host: the start picker's stage, for every machine. false: not yet (the settings changed since the others took
// them: they go out first).
bool OnlineComponent::start_for_everyone()
{
    const uint32_t sent = settings_hash;
    refresh_host_settings();
    if (settings_hash != sent) {
        utility::screen(_("netplay: your settings changed: they go to the others first, then the stage can start"),
            0xFF9ACDFF);
        return false;
    }
    if (const std::vector<std::string> problems = character_problems(); !problems.empty()) {
        utility::screen(fmt::format("netplay: can't start: {}", problems.front()), 0xFF4C4CFF);
        return false;
    }
    static const int character_values[] = { 4, 0, 6, 2 };   // the Mission Menu's, for the picker's characters
    lobby::Start s;
    s.id = ++start_id;
    s.bloody_palace = start_kind == 1;
    s.difficulty = (uint8_t)start_difficulty;
    s.mission = (int16_t)start_mission;
    s.floor = (int16_t)start_floor;
    s.character = (uint8_t)(auto_start_character >= 0 ? auto_start_character
        : character_values[std::clamp(start_character, 0, (int)IM_ARRAYSIZE(character_values) - 1)]);
    const int pick = start_pick.empty() || auto_start_character >= 0 ? -1 : player_types::find(start_pick.c_str());
    if (pick >= 0 && pick != player_types::kNero && pick != player_types::kDante) {
        s.player1 = lobby::character_name(pick);
        s.character = player_types::is_nero_base(pick) ? 4 : 0;   // its base's plain row of the menu
    }
    for (int i = 0; i < coop::kMaxPlayers; ++i) {
        s.characters[i] = lobby::character_name(coop::players[i].character);
    }
    s.rules = lobby::kStartRules | rules_bits();
    lobby::start(s);
    do_start(s);
    return true;
}

// Every machine, the host's start in hand: the Mission Menu launches it and the session starts at that stage's load
// (where CoopOnline::on_stage_start seeds the random stream the same on every machine).
void OnlineComponent::do_start(const lobby::Start& s)
{
    g_rng_salt = mix32((uint32_t)s.id << 16 ^ (uint32_t)(uint16_t)s.mission << 8 ^ (uint32_t)(uint16_t)s.floor);
    if (!lobby::host()) {
        std::string host_save;
        const bool have = lobby::host_blob(lobby::Blob::Save, host_save);
        const bool applied = have && session_save::apply(host_save);
        probe_log(applied ? "lobby: playing with the host's save" : have ? "lobby: the host's save didn't fit, playing with this one's"
                                                                         : "lobby: the host's save hasn't arrived, playing with this one's");
        if (!applied) {
            utility::screen(_("netplay: the host's save data hasn't arrived: the players may not match"), 0xFF4C4CFF);
        }
    }
    for (int i = 1; i < coop::kMaxPlayers; ++i) {
        coop::players[i].character = character_here(s.characters[i], player_types::kNero);
    }
    coop::forget_carry();
    if (!lobby::host() && (s.rules & lobby::kStartRules)) {
        // the rules the host started with (the rules message may be a second behind), fixed for the run
        set_pvp_rules(s.rules);
    }
    run_locked = true;
    ArcadeMode::Launch launch;
    launch.difficulty = s.difficulty;
    launch.mission = s.mission;
    launch.bp_floor = s.bloody_palace ? s.floor : 0;
    launch.character = s.character;
    if (!ArcadeMode::arm_launch(launch)) {
        utility::screen("netplay: the Mission Menu's start couldn't be hooked", 0xFF4C4CFF);
        return;
    }
    connect_requested = true;
    coop_prep_pending = true;
    last_start = s;
    launch_mark = ArcadeMode::launches_taken();
    run_started = false;
    // Player 1 for this run, over this machine's own pick (character_select; applied at the frame's end): the host's
    // plugin character, else in Bloody Palace the menu's base (an area made earlier keeps its own player byte:
    // PlayerTypes.hpp), else the game's own choice.
    const std::string player1 = name_text(s.player1);
    if (!player1.empty()) {
        character_here(s.player1, -1);   // said on screen when it isn't registered here
    }
    character_select::set_player1(!player1.empty() ? player1.c_str()
        : s.bloody_palace ? (s.character >= 4 ? "Nero" : "Dante") : "", false);
    char text[160];
    snprintf(text, sizeof text, "lobby start %u: %s %d, difficulty %d, player 1 as %d%s%s", (unsigned)s.id,
        s.bloody_palace ? "Bloody Palace floor" : "mission", s.bloody_palace ? s.floor : s.mission, s.difficulty,
        s.character, player1.empty() ? "" : " ", player1.c_str());
    probe_log(text);
}

// to_menu: in a stage played together (a session or the start for everyone), go back to the Mission Menu after
// Test switch DMC4_TEST_RESTART: back to the Mission Menu, the lobby kept, and the command line's start once more.
void OnlineComponent::test_restart()
{
    auto_started = false;
    g_to_mission_menu = true;
}

void OnlineComponent::leave(LeaveKind kind)
{
    session_save::restore();
    session_settings::restore();   // a guest's own settings back
    settings_hash = 0;
    settings_sent.clear();
    files_sent.clear();
    for (FileCheck& f : file_check) {
        f = FileCheck{};
    }
    run_locked = false;
    locked_pick = -1;
    if (kind == LeaveKind::Menu && (session || connect_requested)) {
        g_to_mission_menu = true;
    }
    if (session) {
        // the others hear it now instead of after GekkoNet's 5 s timeout (the call flushes the message itself)
        for (int i = 0; i < num_players && i < MAX_PLAYERS; ++i) {
            if (peers[i].is_local) {
                gekko_disconnect_actor(session, peers[i].handle);
                break;
            }
        }
    }
    connect_requested = false;
    character_select::end_session();   // this machine's own pick for player 1 again
    hold_synced_lines(false);
    end_session();
    lobby::close();
    if (auto_delay && local_control >= 0 && local_control < MAX_PLAYERS) {
        peers[local_control].local_delay = 2;   // the next lobby's ping decides again
    }
    host_rules::set_role(host_rules::Role::None);
    ArcadeMode::hold_own_start(false);
    std::fill(std::begin(peer_was_connected), std::end(peer_was_connected), false);
    if (rules_saved) {
        rules_saved = false;
        set_pvp_rules(saved_rules.rules);
        for (int i = 0; i < coop::kMaxPlayers; ++i) {
            coop::players[i].character = saved_rules.character[i];
        }
    }
}

// Every frame, in menus too: this machine's hello, the host's rules out, or in.
void OnlineComponent::lobby_frame()
{
    session_settings::set_state(lobby::is_open(), lobby::host(), run_locked || session != nullptr);
    g_rules_fixed = lobby::is_open() && (run_locked || session != nullptr);
    if (!lobby::is_open()) {
        return;
    }
    if (connect_requested && run_started && lobby_kind != lobby::Kind::Fixed && mission_menu::in_mission_menu()) {
        connect_requested = false;   // the start is spent: the next one comes from the host's Start for everyone
        run_started = false;
        run_locked = false;
        if (locked_pick >= 0 && local_control >= 1 && local_control < coop::kMaxPlayers) {
            coop::players[local_control].character = locked_pick;   // the pick made during the run, now
        }
        locked_pick = -1;
        character_select::end_session();
        probe_log("lobby: back in the Mission Menu: the run played together is over");
    }
    const lobby::Where where = mission_menu::in_mission_menu() ? lobby::Where::MissionMenu
        : player_info::player(0) ? lobby::Where::Stage : lobby::Where::Elsewhere;
    if (run_locked) {
        for (int i = 1; i < coop::kMaxPlayers; ++i) {
            const int want = character_here(last_start.characters[i], player_types::kNero);
            if (coop::players[i].character != want) {
                if (i == local_control) {
                    locked_pick = coop::players[i].character;   // the panel's change: sent for the next start
                }
                coop::players[i].character = want;
            }
        }
    }
    lobby::set_self(lobby::character_name(run_locked && locked_pick >= 0 ? locked_pick
                                                                          : coop::players[local_control].character), where);
    lobby::update(session != nullptr);
    if (lobby::kind() != lobby::Kind::Fixed && lobby::roster_serial() != roster_seen) {
        roster_seen = lobby::roster_serial();
        take_roster();
        for (CodeCheck& c : code_check) {
            c = CodeCheck{};
        }
        for (FileCheck& f : file_check) {
            f = FileCheck{};
        }
        files_refresh = 0;
    }
    check_code();
    if (!session) {
        check_files();   // between sessions only (menus, loading): it reads the files
    }
    if (!run_locked && !session) {
        // the host's settings: fixed during a run, sent and taken between runs
        if (!lobby::host()) {
            take_host_settings();
        } else if (--settings_refresh <= 0) {
            settings_refresh = 30;   // half a second
            refresh_host_settings();
        }
    }
    if (lobby::host()) {
        // what holds Start for the characters, said once whenever it changes (the panel shows it too)
        static std::string problems_said;
        const std::vector<std::string> problems = character_problems();
        std::string problems_text;
        for (const std::string& problem : problems) {
            problems_text += (problems_text.empty() ? "" : "; ") + problem;
        }
        if (problems_text != problems_said) {
            problems_said = problems_text;
            const std::string line = problems_text.empty() ? std::string("lobby: the characters can start")
                                                           : "lobby: can't start: " + problems_text;
            probe_log(line.c_str());
            if (!problems_text.empty()) {
                utility::screen("netplay: can't start: " + problems_text, 0xFF4C4CFF);
            }
        }
        // the host's edits of the registered settings: a version every guest has is the one its input names
        host_rules::host_frame();
        const uint8_t v = host_rules::latest();
        bool everyone = true;
        for (int i = 1; i < num_players && i < lobby::kMaxPlayers; ++i) {
            if (lobby::peer(i).connected && lobby::peer(i).rules_version != v) {
                everyone = false;
            }
        }
        if (everyone) {
            host_rules::set_in_force(v);
        }
        if (auto_start_players > 1 && !auto_started && num_players >= auto_start_players && lobby::all_connected() &&
            code_known() && settings_ok() && files_known() && character_problems().empty() &&
            mission_menu::in_mission_menu()) {
            bool all_waiting = true;
            for (int i = 1; i < num_players; ++i) {
                all_waiting &= lobby::peer(i).where == lobby::Where::MissionMenu;
            }
            if (all_waiting && start_for_everyone()) {
                auto_started = true;
                probe_log("lobby: the command line's start, for everyone");
            }
        }
    }
    {
        for (int i = 0; i < lobby::kMaxPlayers; ++i) {
            const lobby::Peer& p = lobby::peer(i);
            if (p.connected != peer_was_connected[i]) {
                peer_was_connected[i] = p.connected;
                if (i == 0 && lobby::local() > 0) {
                    host_lost_at = p.connected ? 0 : GetTickCount64();
                }
                utility::screen(fmt::format("netplay: {} {}", i == 0 ? std::string("the host") : fmt::format("player {}", i + 1),
                    p.connected ? (p.build == lobby::build_id() ? "is here" : "is here, with another build of dmc4_hook")
                                : "left"), p.connected && p.build == lobby::build_id() ? 0xFF9ACDFF : 0xFF4C4CFF);
                char text[160];
                snprintf(text, sizeof text, "lobby: player %d %s (build %s, where %d, character %s)", i + 1,
                    p.connected ? "connected" : "left", p.build == lobby::build_id() ? "same" : "other", (int)p.where,
                    name_text(p.character).c_str());
                probe_log(text);
            }
        }
    }
    if (lobby::host()) {
        lobby::Rules r;
        r.players = (uint8_t)num_players;
        for (int i = 1; i < num_players && i < lobby::kMaxPlayers; ++i) {
            // each player picks their own character; the host spawns them so (from the next start, during a run)
            if (i != local_control && lobby::peer(i).connected && !run_locked) {
                // a name not registered here keeps the old pick: character_problems holds the start meanwhile
                if (const int pick = lobby::character_number(lobby::peer(i).character); pick >= 0) {
                    coop::players[i].character = pick;
                }
            }
            r.character[i] = lobby::character_name(coop::players[i].character);
        }
        r.push = coop_pvp::push;
        r.hits = coop_pvp::hits;
        r.players_first = coop_pvp::players_first;
        r.dt_from_players = coop_pvp::dt_from_players;
        lobby::set_rules(r);
        return;
    }
    lobby::Start s;
    if (lobby::take_start(s)) {
        do_start(s);
    }
    lobby::Rules r;
    if (!lobby::rules(r)) {
        return;
    }
    for (int i = 1; i < lobby::kMaxPlayers; ++i) {
        if (i != local_control && !run_locked) {
            coop::players[i].character = character_here(r.character[i], coop::players[i].character);
        }
    }
    if (!run_locked && !session) {
        // fixed during a run: every machine would take a change on another frame
        set_pvp_rules(rules_bits(r));
    }
}

void OnlineComponent::set_pvp_rules(uint8_t rules)
{
    coop_pvp::push = (rules & lobby::kStartPush) != 0;
    if (coop_pvp::hits != ((rules & lobby::kStartHits) != 0)) {
        coop_pvp::hits = (rules & lobby::kStartHits) != 0;
        coop_pvp::retry();
    }
    coop_pvp::players_first = (rules & lobby::kStartPlayersFirst) != 0;
    coop_pvp::dt_from_players = (rules & lobby::kStartDtFromPlayers) != 0;
}

GekkoSession* OnlineComponent::get_session() { return session; }

// Coop side of online play: control count and mod on, so Coop::on_stage_start spawns the
// extra players at the stage load. Cheap and idempotent; also run at Connect click time,
// so arming in the main menu is enough for the stage to spawn the players.
void OnlineComponent::prepare_coop()
{
    if (num_players <= 1) {
        return;
    }
    if (Coop* coop = get_coop_mod()) {
        coop->player_num = (unsigned int)num_players;
        if (!coop->mod_enabled) {
            // toggle() only installs the patches and preloads the player DTIs; the Coop
            // panel's checkbox is what normally sets mod_enabled, and every Coop detour
            // (and on_stage_start) gates on it. Netplay arms it here instead.
            coop->mod_enabled = true;
            coop->toggle(true);
        }
    } else {
        utility::screen("online coop needs the Coop mod registered", 0xFF4C4CFF);
    }
}












