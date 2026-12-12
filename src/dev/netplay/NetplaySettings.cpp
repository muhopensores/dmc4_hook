#include "utility/CommandLineArgs.hpp"
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "sdk/TestSwitch.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace netplay_settings {

static Settings g_settings;

Settings& get()
{
    return g_settings;
}

void load_from(const utility::Config& cfg, SwitchReader read)
{
    Settings next;
    // an absent address reload keeps the previous one: the parsed view starts from what is loaded now
    next.online.address = get().online.address;

    next.mode = cfg.get<int>("coop_online_mode").value_or(0);
    if (next.mode < 0 || next.mode > 2) {
        next.mode = 0;
    }
    next.prelude = utility::check_argument("-netplay-prelude");

    next.online.join = cfg.get<bool>("coop_online_join").value_or(false);
    if (const auto a = cfg.get("coop_online_host_address")) {
        next.online.address = *a;
    }
    next.online.port = std::clamp(cfg.get<int>("coop_online_port").value_or(7000), 1, 65535);
    next.online.split = cfg.get<bool>("netplay_split_screen").value_or(false);

    next.stress.check_distance = cfg.get<int>("coop_online_check_distance").value_or(8);
    if (next.stress.check_distance < 2) {
        next.stress.check_distance = 2;
    }
    if (next.stress.check_distance > kMaxCheckDistance) {
        next.stress.check_distance = kMaxCheckDistance;
    }
    next.stress.local_delay = cfg.get<int>("coop_online_local_delay").value_or(0);
    if (next.stress.local_delay < 0 || next.stress.local_delay > 7) {
        next.stress.local_delay = 0;
    }
    next.stress.tick_probe = cfg.get<bool>("coop_online_tick_probe").value_or(false);

    next.heap.restore = cfg.get<bool>("netplay_heap_restore").value_or(true);
    next.heap.resource = cfg.get<bool>("netplay_heap_resource").value_or(false);
    next.heap.sound = cfg.get<bool>("netplay_heap_sound").value_or(false);

    next.probe.enabled = cfg.get<bool>("netplay_probe").value_or(false);
    next.probe.depth = std::clamp(cfg.get<int>("netplay_probe_depth").value_or(8), 1, 30);
    next.probe.interval = std::clamp(cfg.get<int>("netplay_probe_interval").value_or(30), 1, 300);
    next.probe.random_first = cfg.get<bool>("netplay_probe_random_first").value_or(true);

    // presence switches: any value (even "0") is present
    if (read("DMC4_NO_RESYNC")) {
        next.test.no_resync = true;
    }
    if (read("DMC4_NO_RESEED")) {
        next.test.no_reseed = true;
    }
    if (read("DMC4_NO_ROUTE")) {
        next.test.no_route = true;
    }
    next.test.net_split = read("DMC4_NET_SPLIT") != nullptr;

    if (const char* v = read("DMC4_TEST_PAUSE")) {
        sscanf_s(v, "%d:%d:%d", &next.test.pause.frame, &next.test.pause.control, &next.test.pause.length);
    }
    if (const char* v = read("DMC4_TEST_DESYNC")) {
        sscanf_s(v, "%d:%d:%d", &next.test.desync.frame, &next.test.desync.control, &next.test.desync.every);
    }
    if (const char* v = read("DMC4_TEST_STRAY_DRAW")) {
        sscanf_s(v, "%d:%d:%d", &next.test.stray.control, &next.test.stray.line, &next.test.stray.every);
        if (next.test.stray.every <= 0) {
            next.test.stray.every = 30;
        }
    }
    if (const char* v = read("DMC4_TEST_RNG_SKEW")) {
        sscanf_s(v, "%d:%d", &next.test.rng_skew.amount, &next.test.rng_skew.control);
    }

    // RANDOM_LIVE: absent Off, present-empty Buttons, "moves" Moves, any other value Buttons
    if (const char* v = read("DMC4_RANDOM_LIVE")) {
        next.test.random_live = std::strcmp(v, "moves") == 0 ? RandomLive::Moves : RandomLive::Buttons;
    }

    if (const char* v = read("DMC4_TEST_ROOM")) {
        next.test.room_every = std::atoi(v);
    }
    if (const char* v = read("DMC4_TEST_SPAWN")) {
        next.test.spawn_every = std::atoi(v);
        const char* most = std::strchr(v, ':');
        next.test.spawn_most = most ? std::atoi(most + 1) : 12;
    }
    if (const char* v = read("DMC4_TEST_LEAVE")) {
        next.test.leave_at = std::atoi(v);
    }
    if (const char* v = read("DMC4_TEST_QUIT")) {
        next.test.quit_at = std::atoi(v);
    }
    if (const char* v = read("DMC4_TEST_RESTART")) {
        next.test.restart_at = std::atoi(v);
    }

    // DMC4_UNIT_RAW: normalized to ",<env>," when present (empty when absent)
    if (const char* v = read("DMC4_UNIT_RAW")) {
        next.diag.unit_raw = std::string(",") + v + ",";
    }

    // DMC4_RESYNC_LINES: absent {23}; present uses the current strtol loop, keeps only 0..31, and stops at
    // the first nonnumeric token (present-empty gives an empty vector)
    if (const char* e = read("DMC4_RESYNC_LINES")) {
        std::vector<int> lines;
        for (const char* s = e; *s;) {
            char* end = nullptr;
            const long n = std::strtol(s, &end, 10);
            if (end == s) {
                break;
            }
            if (n >= 0 && n < 32) {
                lines.push_back((int)n);
            }
            s = *end == ',' ? end + 1 : end;
        }
        next.diag.resync_lines = lines;
    }

    if (const char* v = read("DMC4_UNIT_HASH")) {
        next.diag.unit_hash = std::atoi(v) != 0;
    }
    if (const char* v = read("DMC4_UNIT_UPTO")) {
        next.diag.unit_upto = std::atoi(v);
    }
    if (const char* v = read("DMC4_UNIT_KEEP")) {
        next.diag.unit_keep = std::atoi(v);
    }

    // hex words
    if (const char* v = read("DMC4_RESYNC_LOG_VT")) {
        next.diag.resync_log_vt = (uint32_t)std::strtoul(v, nullptr, 16);
    }
    if (const char* v = read("DMC4_RNG_STACK")) {
        next.diag.rng_stack = (uint32_t)std::strtoul(v, nullptr, 16);
    }
    if (const char* v = read("DMC4_WATCH")) {
        next.diag.watch_unit = true;
        next.diag.watch_offset = (uint32_t)std::strtoul(v, nullptr, 16);
    }

    // presence + derived: WATCH_PERM's atoi - 1, WATCH_JOINT's line
    if (const char* v = read("DMC4_WATCH_PERM")) {
        next.diag.watch_perm = true;
        next.diag.perm_player = std::atoi(v) - 1;
    }
    if (const char* v = read("DMC4_WATCH_JOINT")) {
        next.diag.watch_joint = true;
        next.diag.joint_line = std::atoi(v);
    }

    // remaining presence/diagnostic switches
    next.diag.shake_log = read("DMC4_SHAKE_LOG") != nullptr;
    next.diag.shl_log = read("DMC4_SHL_LOG") != nullptr;
    next.diag.emj_raw = read("DMC4_EMJ_RAW") != nullptr;
    next.diag.cam_raw = read("DMC4_CAM_RAW") != nullptr;
    next.diag.rng_trace = read("DMC4_RNG_TRACE") != nullptr;
    next.diag.rng_hist = read("DMC4_RNG_HIST") != nullptr;
    next.diag.rng_watch = read("DMC4_RNG_WATCH") != nullptr;
    if (const char* v = read("DMC4_WATCH_FROM")) {
        next.diag.watch_from = std::atoi(v);
    }
    next.diag.watch_frustum = read("DMC4_WATCH_FRUSTUM") != nullptr;
    next.diag.watch_speed = read("DMC4_WATCH_SPEED") != nullptr;
    next.diag.probe_vary = read("DMC4_PROBE_VARY") != nullptr;
    next.diag.probe_coop = read("DMC4_PROBE_COOP") != nullptr;
    if (const char* v = read("DMC4_PROBE_SETTLE")) {
        next.diag.probe_settle = std::atoi(v);
    }
    next.diag.trace_models = read("DMC4_TRACE_PLMODELS") != nullptr;
    next.diag.trace_units = read("DMC4_TRACE_UNIT_ALLOCS") != nullptr;

    g_settings = next;
}

void load(const utility::Config& cfg)
{
    load_from(cfg, &test_switch);
}

void save(utility::Config& cfg, int mode)
{
    Settings& s = get();
    cfg.set<int>("coop_online_mode", mode);
    cfg.set<bool>("coop_online_join", s.online.join);
    cfg.set("coop_online_host_address", s.online.address);
    cfg.set<int>("coop_online_port", s.online.port);
    cfg.set<bool>("netplay_split_screen", s.online.split);
    cfg.set<int>("coop_online_check_distance", s.stress.check_distance);
    cfg.set<int>("coop_online_local_delay", s.stress.local_delay);
    cfg.set<bool>("coop_online_tick_probe", s.stress.tick_probe);
    cfg.set<bool>("netplay_heap_restore", s.heap.restore);
    cfg.set<bool>("netplay_heap_resource", s.heap.resource);
    cfg.set<bool>("netplay_heap_sound", s.heap.sound);
    cfg.set<bool>("netplay_probe", s.probe.enabled);
    cfg.set<int>("netplay_probe_depth", s.probe.depth);
    cfg.set<int>("netplay_probe_interval", s.probe.interval);
    cfg.set<bool>("netplay_probe_random_first", s.probe.random_first);
    cfg.set<bool>("test_no_resync", s.test.no_resync);
    cfg.set<bool>("test_no_reseed", s.test.no_reseed);
    cfg.set<bool>("test_no_route", s.test.no_route);
    cfg.set<bool>("test_net_split", s.test.net_split);
    cfg.set("test_random_live", std::string(s.test.random_live == RandomLive::Moves ? "moves" : (s.test.random_live == RandomLive::Buttons ? "buttons" : "off")));
    cfg.set<int>("test_pause_frame", s.test.pause.frame);
    cfg.set<int>("test_pause_control", s.test.pause.control);
    cfg.set<int>("test_pause_length", s.test.pause.length);
    cfg.set<int>("test_desync_frame", s.test.desync.frame);
    cfg.set<int>("test_desync_control", s.test.desync.control);
    cfg.set<int>("test_desync_every", s.test.desync.every);
    cfg.set<int>("test_stray_control", s.test.stray.control);
    cfg.set<int>("test_stray_line", s.test.stray.line);
    cfg.set<int>("test_stray_every", s.test.stray.every);
    cfg.set<int>("test_rng_skew_amount", s.test.rng_skew.amount);
    cfg.set<int>("test_rng_skew_control", s.test.rng_skew.control);
    cfg.set<int>("test_room_every", s.test.room_every);
    cfg.set<int>("test_spawn_every", s.test.spawn_every);
    cfg.set<int>("test_spawn_most", s.test.spawn_most);
    cfg.set<int>("test_leave_at", s.test.leave_at);
    cfg.set<int>("test_quit_at", s.test.quit_at);
    cfg.set<int>("test_restart_at", s.test.restart_at);
    cfg.set("coop_unit_raw", s.diag.unit_raw);
    std::string lines;
    for (size_t i = 0; i < s.diag.resync_lines.size(); ++i) {
        char part[16];
        snprintf(part, sizeof part, "%s%d", i ? "," : "", s.diag.resync_lines[i]);
        lines += part;
    }
    cfg.set("coop_resync_lines", lines);
    cfg.set<bool>("test_unit_hash", s.diag.unit_hash);
    cfg.set<int>("unit_upto", s.diag.unit_upto);
    cfg.set<int>("unit_keep", s.diag.unit_keep);
    char hex[16];
    snprintf(hex, sizeof hex, "%x", s.diag.resync_log_vt);
    cfg.set("coop_resync_log_vt", std::string(hex));
    cfg.set<bool>("diag_shake_log", s.diag.shake_log);
    cfg.set<bool>("diag_shl_log", s.diag.shl_log);
    cfg.set<bool>("diag_emj_raw", s.diag.emj_raw);
    cfg.set<bool>("diag_cam_raw", s.diag.cam_raw);
    cfg.set<bool>("diag_rng_trace", s.diag.rng_trace);
    cfg.set<bool>("diag_rng_hist", s.diag.rng_hist);
    snprintf(hex, sizeof hex, "%x", s.diag.rng_stack);
    cfg.set("coop_rng_stack", std::string(hex));
    cfg.set<int>("diag_watch_from", s.diag.watch_from);
    cfg.set<bool>("diag_watch_perm", s.diag.watch_perm);
    cfg.set<int>("diag_perm_player", s.diag.perm_player);
    cfg.set<bool>("diag_watch_joint", s.diag.watch_joint);
    cfg.set<int>("diag_joint_line", s.diag.joint_line);
    cfg.set<bool>("diag_watch_frustum", s.diag.watch_frustum);
    cfg.set<bool>("diag_watch_speed", s.diag.watch_speed);
    cfg.set<bool>("diag_rng_watch", s.diag.rng_watch);
    cfg.set<bool>("diag_probe_vary", s.diag.probe_vary);
    cfg.set<bool>("diag_probe_coop", s.diag.probe_coop);
    cfg.set<int>("diag_probe_settle", s.diag.probe_settle);
    snprintf(hex, sizeof hex, "%x", s.diag.watch_offset);
    cfg.set("coop_watch_offset", std::string(hex));
    cfg.set<bool>("diag_trace_models", s.diag.trace_models);
    cfg.set<bool>("diag_trace_units", s.diag.trace_units);
}

} // namespace netplay_settings
