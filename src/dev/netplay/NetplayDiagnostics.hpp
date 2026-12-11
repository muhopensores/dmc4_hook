#pragma once
// Desync evidence, RNG histories, memory watch, traces, and the fault logger.
#include <cstdint>
#include <vector>
#include <map>
#include "dev/netplay/NetplayRuntime.hpp"
#include "sdk/sDevil4Main.hpp"
#include "dev/netplay/BattleSnapshot.hpp"

// the most recent packed saves (a desync event's two checksums pick the pair to diff)
struct DesyncSample {
    int frame = 0;
    uint32_t checksum = 0;
    std::vector<unsigned char> bytes;
};

extern std::vector<DesyncSample> g_desync_samples;
extern int g_dump_count;             // netdump files written this process
extern bool g_dumped_history;        // the first desync also flushes the save window

void reset_desync_diff();
void note_saved_state(int frame, uint32_t checksum, const unsigned char* bytes, uint32_t len);
void dump_desync_states(int frame, uint32_t local, uint32_t remote);
void flush_latest_saves(int frame);
void probe_tick_determinism(sDevil4Main* main, const netplay_snapshot::BattleSnapshot& state, SimCtx& ctx);
void install_fault_logger();
void trace_player_models(const char* when);
void set_water_watch();
void install_diagnostics();

// the unit's identity word (its vtable low 16 bits), for the traces
uint32_t unit_tag(uintptr_t unit);
void hash_units(std::vector<uint32_t>& out);
extern std::map<int, std::vector<uint32_t>> g_unit_hashes;

// netplay_online_<pid>.log line
void probe_log(const char* text);
void __stdcall log_style(uint32_t from, uint32_t type, uint32_t a, uint32_t b, uint32_t c);

// DMC4_WATCH=<hex offset in the Unit heap>: writes at that address logged
extern uintptr_t g_watch_address;
extern volatile LONG g_watch_hits;
extern int g_watch_from;
extern bool g_watch_frustum;
extern bool g_watch_speed;
extern bool g_watch_perm;
extern int g_watch_perm_player;
extern bool g_watch_joint;
extern int g_watch_joint_line;
extern char g_water_state[200];
extern uintptr_t g_watched_water;
