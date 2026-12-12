#pragma once
// Shared netplay state: the mode selector, the simulation context, and the two components' globals.
#include <cstdint>
#include "sdk/sDevil4Main.hpp"
#include "gekkonet.h"

inline constexpr int MAX_PLAYERS = 4;
inline constexpr int kMaxLocalDelay = 32;
inline constexpr int kMaxPredictionWindow = 16;
inline constexpr int kMaxCheckDistance = 64;

struct SimCtx {
    uint64_t g_simTimeUs = 0;      // the game's QPC clock, as microseconds
    bool g_resimulating = false;  // inside a rollback re-simulation
    bool g_replaying_window = false;  // inside the full tail replay
    double g_pace_scale = 1.0;    // simulation speed: how many game seconds per real second
};

// The base of the two session components: one owns the move loop at a time (select_mode swaps them).
struct NetplayComponent {
    SimCtx* ctx = nullptr;
    virtual ~NetplayComponent();
    virtual void start_session(uint8_t num_players, uint8_t prediction_window);
    virtual void end_session();
    virtual void before_move(sDevil4Main* main);
    virtual void move(sDevil4Main* main);
    virtual void after_move(sDevil4Main* main);
    virtual void on_frame();
    virtual void on_stage_start();
    virtual void on_stage_end();
    virtual void draw_ui();
    virtual GekkoSession* get_session();
};

struct OnlineComponent;
struct StressTestComponent;

enum class NetplayMode { None, Online, Stress };

extern SimCtx g_sctx;
extern NetplayMode g_mode;
extern OnlineComponent g_online_component;
extern StressTestComponent g_stress_component;
extern NetplayComponent* g_netplay;

void select_mode(NetplayMode mode);
bool select_mode_from_args();
bool fixed_timing_wanted();

OnlineComponent& online_component();
StressTestComponent& stress_component();

// small shared helpers
void fatal_msgbox(const char* text);
uint32_t mix32(uint32_t x);
double qpc_ms(int64_t a, int64_t b);
class Coop* get_coop_mod();
