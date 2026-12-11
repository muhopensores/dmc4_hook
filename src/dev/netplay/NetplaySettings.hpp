#pragma once
// Every CoopOnline config key and direct test_switch read, in one typed schema loaded by
// CoopOnline::on_config_load. Only NetplaySettings.cpp calls test_switch for these.
#include <cstdint>
#include <string>
#include <vector>
#include "utility/Config.hpp"

namespace netplay_settings {

enum class RandomLive { Off, Buttons, Moves };

struct PauseTest { int frame = -1, control = -1, length = 0; };
struct DesyncTest { int frame = -1, control = -1, every = 0; };
struct StrayDraw { int control = -1, line = -1, every = 30; };
struct RngSkew { int amount = 0, control = -1; };

struct Settings {
    int mode = 0;
    bool prelude = false;

    struct OnlineSettings {
        bool join = false;
        std::string address = "127.0.0.1:7000";
        int port = 7000;
        bool split = false;
    } online;

    struct StressSettings {
        int check_distance = 8;
        int local_delay = 0;
        bool tick_probe = false;
    } stress;

    struct HeapSettings {
        bool restore = true;
        bool resource = false;
        bool sound = false;
    } heap;

    struct ProbeSettings {
        bool enabled = false;
        int depth = 8;
        int interval = 30;
        bool random_first = true;
    } probe;

    struct TestSettings {
        bool no_resync = false;
        bool no_reseed = false;
        bool no_route = false;
        bool net_split = false;
        RandomLive random_live = RandomLive::Off;
        PauseTest pause;
        DesyncTest desync;
        StrayDraw stray;
        RngSkew rng_skew;
        int room_every = 0;
        int spawn_every = 0;
        int spawn_most = 12;
        int leave_at = 0;
        int quit_at = 0;
        int restart_at = 0;
    } test;

    struct DiagSettings {
        bool shake_log = false;
        bool shl_log = false;
        bool emj_raw = false;
        bool cam_raw = false;
        bool unit_hash = false;
        int unit_upto = 1 << 30;
        int unit_keep = 300;
        std::string unit_raw;                 // normalized to ",<env>," when present
        std::vector<int> resync_lines = {23}; // present-but-empty env produces an empty vector
        uint32_t resync_log_vt = 0;
        bool rng_trace = false;
        bool rng_hist = false;
        uint32_t rng_stack = 0;
        int watch_from = 0;
        bool watch_perm = false;
        int perm_player = -1;                 // atoi(env) - 1
        bool watch_joint = false;
        int joint_line = 0;
        bool watch_frustum = false;
        bool watch_speed = false;
        bool rng_watch = false;
        bool probe_vary = false;
        bool probe_coop = false;
        int probe_settle = 120;
        bool watch_unit = false;              // presence matters even when offset is zero
        uint32_t watch_offset = 0;
        bool trace_models = false;
        bool trace_units = false;
    } diag;
};

using SwitchReader = const char* (*)(const char*);

Settings& get();
void load(const utility::Config& cfg);
void load_from(const utility::Config& cfg, SwitchReader read);
void save(utility::Config& cfg, int mode);

} // namespace netplay_settings
