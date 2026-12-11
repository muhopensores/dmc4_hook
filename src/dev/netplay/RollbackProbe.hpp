#pragma once
// Rollback probe state: made-up input order, probe frames, replay counters.
#include <cstdint>
#include <vector>
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/HeapSnapshot.hpp"
#include "dev/netplay/NetplayInput.hpp"
#include "sdk/sDevil4Main.hpp"

struct RollbackProbe {
    static constexpr int kHistory = 128;

    bool running = false;
    int frame = 0;              // the next tick
    int last_probe = 0;
    uintptr_t room = 0;         // the room the snapshot belongs to: a rewind can't cross a load
    int settled = 0;            // frames in that room with a player
    bool replay_next = false;   // the forward tick after a probe replays its prelude: the rewind undid it
    uint32_t runs = 0, failures = 0, skipped = 0;
    uint32_t rng = 0x2545F491u;
    heap_snapshot::VerifyResult last{};
    NetplayInputInfo inputs[kHistory]{};
    NetplayInputInfo inputs2[kHistory]{};   // player 2 (DMC4_PROBE_COOP)
    netplay_snapshot::TimingState timing[kHistory]{};
    std::vector<uint8_t> checked[kHistory];   // the checksummed state after each forward tick
    float trace[kHistory][2][10]{};          // per player: what the stick direction is made of, after each forward tick
    std::vector<uint8_t> cam_block[kHistory];  // player 2's camera unit, after each forward tick
    uint32_t checked_differ = 0;              // replays whose checksummed state left the forward run's
};

extern RollbackProbe g_probe;
extern bool g_probe_replay;
extern const char* g_probe_phase;
extern int g_probe_tick;

NetplayInputInfo probe_made_up_input(const NetplayInputInfo& real, uint32_t& previous_on);
void probe_frame(sDevil4Main* main);
void probe_stop();
void draw_rollback_ui();
