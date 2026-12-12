#pragma once
// Room / spawn / leave / quit / restart actions, pause presses, and RNG skew.
#include "dev/netplay/NetplayRuntime.hpp"

namespace test_actions {

// DMC4_TEST_ROOM / DMC4_TEST_SPAWN / DMC4_TEST_LEAVE / DMC4_TEST_QUIT / DMC4_TEST_RESTART:
// install the TICK_START hooks once (from the loaded settings), once per process.
void configure();

// The deferred g_test_leave_due / g_test_restart_due handling, outside the session's tick.
void on_frame();

// DMC4_TEST_DESYNC=<frame>:<control>[:<every>]: the block inside run_simulation_tick.
void desync(const GekkoGameEvent* event, const SimCtx& ctx);

// DMC4_TEST_PAUSE=<frame>:<control>:<length>: the test_presses process latch; true = press Start now.
bool pause(int local_control);

// DMC4_TEST_RNG_SKEW=<n>:<player index>: the MT xor loop thrown off before the stage loads.
void rng_skew(int local_control);

} // namespace test_actions
