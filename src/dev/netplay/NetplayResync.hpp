#pragma once
// The resync controller: forward/backward state, held frames, latest-save bookkeeping.
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include "dev/netplay/NetplayRuntime.hpp"
#include "sdk/sDevil4Main.hpp"

constexpr int kResyncKeep = 48;          // recent frames of raw saves and inputs kept
constexpr int kResyncHeapFrames = 16;    // heap records kept beyond the rollback window: an offer is that old on arrival
constexpr int kResyncRetryFrames = 60;   // an offer without its replies goes out again, with a newer frame
constexpr int kResyncRefusedWait = 30;   // frames before the next offer after a refusal
constexpr int kResyncHeld = 120;         // a mismatch this soon after a resync means it didn't hold: the next waits longer
constexpr int kResyncMaxBackoff = 960;
constexpr int kResyncMinBackoff = 30;     // the first wait after a resync that didn't hold
constexpr int kStartResyncFrame = 60;

struct ResyncSlot {
    unsigned char* state = nullptr;
    unsigned int* state_len = nullptr;
    unsigned int* checksum = nullptr;
};

extern std::atomic_bool g_rs_enabled;   // DMC4_NO_RESYNC: false disables the whole controller
extern int g_rs_last_forward;           // the newest frame a forward advance ran
extern std::vector<std::string> g_rs_peers;   // the host's remote players, "ip:port"

void resync_reset();
void resync_note_save(const GekkoGameEvent* event, const unsigned char* bytes, uint32_t len);
void resync_note_advance(const GekkoGameEvent* event);
bool heap_restoring();
void sound_after_rewind();
bool large_address_aware();
void resync_step(sDevil4Main* main, SimCtx& ctx, bool host, int window, int input_players);
bool resync_on_mismatch(int frame, bool host);

void note_latest_save(int frame, const unsigned char* state, uint32_t len);
void begin_heap_snapshot(int rollback_frames);
void fit_heap_frames(int avg_ping_ms);

struct ResyncReadout {
    uint32_t count = 0;
    uint32_t same = 0;
    uint32_t refused = 0;
    uint32_t expected = 0;
    const char* last_refusal = "";
};

ResyncReadout resync_readout();
