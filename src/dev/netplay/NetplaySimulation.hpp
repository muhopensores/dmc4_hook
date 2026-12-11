#pragma once
// Simulation timing, RNG reseeding, hooks, and the tick/tail drivers.
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>
#include <optional>
#include <windows.h>
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/CoopOnline.hpp"
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "sdk/sDevil4Main.hpp"
#include "sdk/Pad.hpp"
#include "sdk/sMediator.hpp"
#include "sdk/sCollision.hpp"
#include "sdk/MtRandom.hpp"
#include "dev/coop/Coop.hpp"
#include "sdk/sUnit.hpp"
#include "gekkonet.h"

// one global MtRandom shared by the tick and presentation: pinned around each tick
extern netplay_snapshot::RngState g_tick_rng;
extern bool g_tick_rng_pinned;
extern bool g_tick_rng_fresh;
extern bool g_tick_paused;
extern uint32_t g_tick_rules;
extern bool g_place_players;
extern bool g_pause_from_inputs;
extern uint32_t g_tick_serial;
extern uint32_t g_tick_input_hash;
extern uint32_t g_tick_pausers;
extern bool g_user_pad_saved;
extern uint8_t g_user_pad_words[8];
extern float g_own_fps_lock;
extern bool g_fps_lock_held;
extern int g_tick_frame;
extern bool g_in_sim_tick;
extern uint32_t g_effect_gen_calls;
extern bool g_reseed;
extern DWORD g_reseed_thread;
extern uint32_t g_rng_salt;
extern uint32_t g_reseeds;

// owned by MainHook.cpp, referenced by the simulation's event pump
extern bool g_native_tail_due;
extern double g_cost_wait_ms;
extern double g_cost_loop_ms;

// the run's random stream state at the current tick (RNG watch / desync dumps)
extern bool g_rng_watch;
extern bool g_speed_watch;
extern bool g_watch_values;
extern std::map<int, std::vector<uint32_t>> g_rng_by_frame;
extern std::map<int, std::vector<std::string>> g_rng_stacks_by_frame;
extern std::vector<uint32_t> g_rng_eips;
extern std::vector<std::string> g_rng_stacks;

void hold_fps_lock(bool on);
void pin_tick_rng_from_live();
void restore_tick_rng();
void clear_tick_rng_pin();
void reseed_stream(uint32_t step, uint32_t line);
void reseed_step(uint32_t step);

bool reseeding();
bool local_pause_wanted();
void reset_sim_speed();
bool replay_tail_full();
extern DWORD g_pres_thread;
extern void shake_cap(bool on);
void hold_synced_lines(bool hold);
void update_simulation_timing(sDevil4Main* main);
void run_frame_prelude(sDevil4Main* main);
void settle_loads(sDevil4Main* main);
void run_simulation_tick(sDevil4Main* main, GekkoGameEvent* event, SimCtx& ctx);
extern void run_tail_simulation(sDevil4Main* main);

std::optional<std::string> install_simulation_hooks(CoopOnline* mod);
