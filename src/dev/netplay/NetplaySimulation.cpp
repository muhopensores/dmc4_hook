#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/NetplaySimulation.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/NetplayInput.hpp"
#include "dev/netplay/RollbackState.hpp"
#include "dev/coop/Coop.hpp"
#include "dev/coop/CoopPads.hpp"
#include "dev/coop/CoopContext.hpp"
#include "sdk/Players.hpp"
#include "sdk/NetInput.hpp"
#include "sdk/FrameHooks.hpp"
#include "sdk/Pad.hpp"
#include "sdk/sUnit.hpp"
#include "sdk/sMediator.hpp"
#include "sdk/sCollision.hpp"
#include "sdk/MtRandom.hpp"
#include "sdk/sDevil4Main.hpp"
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/HeapSnapshot.hpp"
#include "dev/netplay/Lobby.hpp"
#include "dev/netplay/NetLink.hpp"
#include "dev/coop/CoopPvp.hpp"
#include "sdk/MissionMenu.hpp"
#include "mods/ArcadeMode.hpp"
#include "sdk/HostRules.hpp"
#include "sdk/TestSwitch.hpp"
#include "dev/netplay/SessionCheck.hpp"
#include "dev/netplay/SessionSave.hpp"
#include "dev/netplay/SessionSettings.hpp"
#include "sdk/LoadedFiles.hpp"
#include "sdk/Rollback.hpp"
#include "sdk/sArea.hpp"
#include "sdk/Devil4.hpp"
#include "dev/water/WaterWakes.hpp"
#include "sdk/PlayerTypes.hpp"
#include "dev/netplay/AllocatorThings.hpp"
#include "GuiFunctions.hpp"
#include "gekkonet.h"
#include "utility/ScreenLog.hpp"
#include "utility/CommandLineArgs.hpp"
#include "utility/FunctionHook.hpp"
#include "dev/netplay/NetplayTestHarness.hpp"
#include "sdk/sWorkRate.hpp"
#include "mods/WorkRate.hpp"
#include "mods/TrainerPause.hpp"
#include "Mods.hpp"
#include "sdk/cUnit.hpp"
#include "sdk/aGame.hpp"
#include "sdk/LocalWorld.hpp"
#include "sdk/PresentationRng.hpp"
#include <map>
#include <string>
#include <vector>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <optional>
#include <new>
#include <algorithm>
#include <iterator>
#include <type_traits>
#include <windows.h>

#pragma region simulation_state

// The one global MtRandom is shared by the simulated tick and by presentation code (sound,
// effects, render) that runs once per presented frame and is not part of the replay. Those draws
// do not affect the units immediately, but they shift mti, so the next tick on a re-run consumes
// a different part of the stream and AI diverges a few frames later. Keep the post-tick RNG and
// put it back at the start of every tick: only the simulated tick is allowed to advance the stream.
netplay_snapshot::RngState g_tick_rng;
bool g_tick_rng_pinned = false;
// no run_simulation_tick has consumed the stream since the pin was taken: the session's first
// save then records the pinned stream (the stage seed), not presentation's draws
bool g_tick_rng_fresh = false;
// Set when an online session starts: its first save (frame 0, before any tick) puts the players in the same places on
// every machine first (coop::place_for_session).
bool g_place_players = false;
// The game's frame-rate lock (sDevil4Main::mFPSlock +0x3C, the config's FrameRate: 60 or 120) is 60 on every machine while
// a session runs, this machine's own put back after: the simulation ticks 60 times a second, and a machine presenting at
// 120 ran its per-frame work (the tail) twice a tick and read its pad twice a tick (a press on the frame without a tick
// was lost), which another machine at 60 doesn't; its frame 0 also carried 120 in the timing the checksum covers.
bool large_address_aware();   // the exe can have 4 GB (below)
float g_own_fps_lock = 0.0f;
bool g_fps_lock_held = false;
void hold_fps_lock(bool on)
{
    sDevil4Main* main = *(sDevil4Main**)0x00E5574C;
    if (!main) {
        return;
    }
    if (on) {
        if (!g_fps_lock_held) {
            g_own_fps_lock = main->mFPSlock;
            g_fps_lock_held = true;
        }
        main->mFPSlock = 60.0f;
        main->mFps = 60.0f;
    } else if (g_fps_lock_held) {
        g_fps_lock_held = false;
        main->mFPSlock = g_own_fps_lock;
    }
}

void pin_tick_rng_from_live()
{
    const MtRandom* rng = mt_random_global();
    std::memcpy(g_tick_rng.mt, rng->mt, sizeof g_tick_rng.mt);
    g_tick_rng.mti = rng->mti;
    g_tick_rng_pinned = true;
    g_tick_rng_fresh = true;
}

void restore_tick_rng()
{
    if (!g_tick_rng_pinned) {
        return;
    }
    MtRandom* rng = mt_random_global();
    std::memcpy(rng->mt, g_tick_rng.mt, sizeof g_tick_rng.mt);
    rng->mti = g_tick_rng.mti;
}

// The pin only means something while the session that took it is ticking: a plain tick after a
// Disconnect (or with no session at all) must run on the live stream, or every tick would
// rewind to the same saved state and the game's random draws would repeat.
void clear_tick_rng_pin()
{
    g_tick_rng_pinned = false;
    g_tick_rng_fresh = false;
}

// tail only then: tail(N) belongs to tick(N) one-to-one, and a presented frame that stalls on
// peer input - or waits for the connect handshake before the first advance - must not advance
// the tail state, or two machines whose presented-frame counts drift apart diverge (see the
// note above run_tail_simulation). Zero-tick frames run only the presentation systems there.
extern bool g_native_tail_due;

// Rollback restores the game's heap pages (HeapSnapshot.hpp) while that snapshot runs; otherwise
// BattleSnapshot's field restore. The packed BattleSnapshot is the checksum the machines compare either way.
bool heap_restoring()
{
    return netplay_settings::get().heap.restore && heap_snapshot::active();
}
void sound_after_rewind();   // below, with the sound hooks
// The latest checksummed save of each recent frame: what a resync compares and sends, and the desync dumps' first frames
// (defined in NetplayResync.cpp)
// diagnostics (DMC4_RNG_WATCH): the code that drew from the game's random stream in each tick (a write watch on its index)
bool g_rng_watch = false;
bool g_speed_watch = false;   // DMC4_WATCH_SPEED: the watch is on sDevil4Main::mGlobalSpeed
bool g_watch_values = false;  // DMC4_WATCH_PERM: the watched word's value goes with each writer
int g_tick_frame = -1;   // the frame run_simulation_tick is simulating (an advance event's), -1 = none
bool g_in_sim_tick = false;   // inside run_simulation_tick
static int g_test_leave_at = 0, g_test_quit_at = 0;   // DMC4_TEST_LEAVE / DMC4_TEST_QUIT (test_leave_tick)
static bool g_test_leave_due = false;
static int g_test_restart_at = 0;                     // DMC4_TEST_RESTART (test_leave_tick)
static bool g_test_restart_due = false;
// A guest whose host is gone leaves (session, lobby, the host's rules) and goes back to the Mission Menu; so does a
// machine that leaves a running session. g_host_gone: set by the session's disconnect event for player 1 or the lobby
// losing the host (OnlineComponent::check_host_gone acts on it, outside the tick).
// g_to_mission_menu: taken by CoopOnline::on_frame as soon as a stage is running (back_to_mission_menu).
uint32_t g_effect_gen_calls = 0;   // effect generator inits so far in this tick (pres_enter_effect_gen)
extern int g_local_control;   // the control this machine plays in an online session
// The game's one random stream within an online session's tick (DMC4_NO_RESEED turns this off). Everything a tick runs
// draws from it: players, enemies, shells, camera shakes, effects. A draw made on one machine only (code whose path reads
// something the machines don't share) shifted every later draw of that tick and of the ticks after, and the enemies went
// apart a few frames later; a resync copied the stream back and the next stray draw split it again. So the stream is
// reseeded from the run's salt, the frame, the step and the line before each step of the tick and before each move line's
// pass (sUnit::move 0x8DC290, the second pass 0x8DC3D0, the after pass 0x8DC480: each runs its whole line, its jobs
// included, before it returns): a stray draw shifts at most the rest of its own line's pass. What the stream holds after a
// tick carries nothing into the next one, which reseeds first, so the checksum leaves it out (save_game).
bool g_reseed = false;           // run_simulation_tick of an online session, on g_reseed_thread
DWORD g_reseed_thread = 0;       // the thread running the ticks
uint32_t g_rng_salt = 0;         // the run's, the same on every machine: from the host's start (do_start), 0 without
uint32_t g_reseeds = 0;          // diagnostics: reseeds so far
bool reseeding();                // a session whose ticks reseed (below, with g_mode)

// step: 1-3 the line passes (with the line), 10 and up the tick's other steps
void reseed_stream(uint32_t step, uint32_t line)
{
    uint32_t h = mix32(g_rng_salt ^ 0x9E3779B9u);
    h = mix32(h ^ (uint32_t)g_tick_frame);
    h = mix32(h ^ (step << 8 | line));
    mt_random_init(h, mt_random_global());
    ++g_reseeds;
}

void reseed_step(uint32_t step)
{
    if (g_reseed) {
        reseed_stream(step, 0);
    }
}

// Test switch DMC4_TEST_STRAY_DRAW=<control>:<line>[:<every>]: the machine playing <control> draws twice from the stream
// after line <line>'s first pass every <every> frames (default 30), re-simulated ticks too: a draw of this machine's own.
using LinePassFn = void(__fastcall*)(void* unit_system, void* edx, int line);
static LinePassFn g_line_pass_original[3] = {};
static std::unique_ptr<FunctionHook> g_line_pass_hooks[3];

template <int Pass>
static void __fastcall line_pass_detour(void* unit_system, void* edx, int line)
{
    const bool tick_thread = g_in_sim_tick && GetCurrentThreadId() == g_reseed_thread;
    if (g_reseed && tick_thread && line >= 0 && line < 32) {
        const MoveLine& ml = ((const sUnit*)unit_system)->mMoveLine[line];
        if (ml.mTop && !ml.mPause) {   // an empty or paused line draws nothing: the next step reseeds anyway
            reseed_stream(Pass + 1, (uint32_t)line);
        }
    }
    g_line_pass_original[Pass](unit_system, edx, line);
    if (Pass == 0 && tick_thread && line == netplay_settings::get().test.stray.line &&
        g_local_control == netplay_settings::get().test.stray.control && g_tick_frame >= 0 &&
        g_tick_frame % netplay_settings::get().test.stray.every == 0) {
        mt_random_next_table(mt_random_global());
        mt_random_next_table(mt_random_global());
    }
}

bool local_pause_wanted();

DWORD g_pres_thread = 0;   // the thread running the ticks; on any other the thunks only pass through
bool g_tick_paused = false;   // a player's input asks for a pause this tick (kInputPause)
uint32_t g_tick_rules = 0;     // the host rules version player 1's input names this tick (host_rules)
// From a stage's start to its session's first tick, the units the machines sync stay put (hold_synced_lines): the
// stage starts within a plain tick, each machine's own, and a unit moved before the session started it apart (player 1
// in an air attack on one machine only). Earlier than the stage start the old room's units still have to be deleted,
// which happens in their own lines' passes: held from the room's end, a room change never reached its stage start.
static bool g_lines_held = false;
static constexpr int kHeldLines[] = {13, 14, 15, 16, 18, 23};   // players, Nero's stand, enemies, parts, shells, cameras
static uint32_t g_held_bits[sizeof kHeldLines / sizeof kHeldLines[0]] = {};
void hold_synced_lines(bool on)
{
    constexpr uint32_t kPaused = 2;   // MoveLine +0x08 bit 1: sUnit's passes skip the line (as the local world's)
    sUnit* su = (sUnit*)*(uintptr_t*)0x00E552CC;
    if (on == g_lines_held || !su) {
        g_lines_held = on && su;
        return;
    }
    for (size_t i = 0; i < sizeof kHeldLines / sizeof kHeldLines[0]; ++i) {
        uint32_t& flags = *(uint32_t*)((uintptr_t)&su->mMoveLine[kHeldLines[i]] + 8);
        if (on) {
            g_held_bits[i] = flags & kPaused;
            flags |= kPaused;
        } else {
            flags = (flags & ~kPaused) | g_held_bits[i];
        }
    }
    g_lines_held = on;
}
// The game's own pause (aRoom::pauseInChk 0x40DE10: Start on the user pad, Esc, the user pad unplugged) never runs under
// netplay: it pauses in the tail on whichever machine saw it, so its menu, room state and line pause bits would land a
// tick apart on the two machines even when both saw the same Start. Esc or Start toggles this machine's netplay pause
// instead, which goes out in its input like the trainer's (kInputPause).
extern bool g_menu_paused;   // defined in OnlineSession.cpp
bool g_pause_from_inputs = false;   // the session's input (kInputPause) drives the pause, not aRoom::pauseInChk
uint32_t g_tick_pausers = 0;   // the players whose input asks for the pause, as the newest forward tick had them
bool g_user_pad_saved = false;
uint8_t g_user_pad_words[8];   // sDevil4Pad +0x9D0..+0x9D7 before the session pinned the user pad
// The game speed (sWorkRate::global_speed) as the simulation left it: each online tick starts from it, so a write from
// outside the ticks (a mod, the trainer) never reaches the simulation, and a paused tick runs at 0 without losing it.
static float g_sim_speed = 1.0f;
static bool g_sim_speed_known = false;

void reset_sim_speed()
{
    g_sim_speed_known = false;   // the next online tick re-reads the game's speed
}
uint32_t g_tick_serial = 0;   // run_simulation_tick calls so far (diagnostics: which pass a log line is from)
uint32_t g_tick_input_hash = 0, g_tick_pad_hash[2] = {}, g_tick_raw_hash[2] = {};   // what the tick ran on
// the RNG histories, unit hashes and the latest-save dumps live in NetplayDiagnostics.cpp
void arm_rng_watch();
// diagnostics (DMC4_UNIT_HASH): every unit's bytes hashed in 256-byte chunks at each save, written out at the first desync
// (netdump/units_<pid>_f<n>.bin: per unit its move line and place in it, vtable, bytes, then its chunk hashes, words that
// point into a heap hashed as 0: the two processes' heaps lie at other addresses), to find the first unit that differs
// (defined in NetplayDiagnostics.cpp)

#pragma endregion

#pragma region sim_debug

// sDevil4Main::move keeps running after the block the detour replaces: 0x8AF04C..0x8AF179 is the
// per-frame work of sDevil4Effect, the 0x103C0 timers, sCamera, the emitters, mpDevil4RouteQ,
// sDevil4Sound, the 0x10390 state machine, sDevil4Tool, the uDevil4Model material pass, mpRender,
// sMediator, sSave, sWorkRate and 0x10370 (all identified in the IDB). A frame's state is saved
// *before* its tail runs, so a re-simulated frame needs tail(N) before tick(N+1) or the sequence is
// a different dynamical system - which is why the desyncs were confined to the frames saved before
// the first rollback of a session window and every later frame matched exactly.
//
// The tail belongs to the tick, not to the presented frame: the detour jumps into it only when the
// frame ran a forward tick (g_native_tail_due). A presented frame that stalls on peer input - or
// the connect wait before the first advance, which can last hundreds of frames on the machine
// that loaded the stage first - runs only the presentation systems instead. Without this, every
// zero-tick frame applied another tail to state the snapshot does carry (the 0x10378, 0x103A0 and
// sub_8AFE20 passes move stage units), and two machines whose presented-frame counts drifted apart
// diverged before the first tick. The zero-tick set is exactly what the replay below excludes:
// the desync bisect proved those systems write nothing the checksum covers.
// The tail replay is not a toggle: a frame's state is saved *before* its tail runs, so a
// re-simulated frame needs tail(N) before tick(N+1) or the window is a different dynamical
// system (see the note above). The only knob is the FULL tail, a compile-time bisect switch:
// the scarecrows that never enter battle get no write at all during a rollback (hardware
// watchpoint on their position over a full window: silent) while the live pass moves them,
// so their per-frame motion belongs to one of the remaining tail systems; DESYNC_FULL_TAIL
// replays every one of them, in sDevil4Main::move order, so the watchpoint can bisect them.
// No cfg key: the game rewrites the config on exit, so an edit made while it runs is lost.
#define DESYNC_FULL_TAIL
#ifdef DESYNC_FULL_TAIL
static bool g_replay_tail_full = true;
#else
static bool g_replay_tail_full = false;
#endif
#undef DESYNC_FULL_TAIL

bool replay_tail_full()
{
    return g_replay_tail_full;
}

static bool full_tail()
{
    return g_replay_tail_full || heap_restoring();
}

static __forceinline void* main_member(sDevil4Main* main, size_t offset)
{
    return *(void**)((unsigned char*)main + offset);
}

// calls vtable slot `slot_bytes` the way sDevil4Main::move does ([obj] -> [vtable+slot])
static __forceinline void call_system(void* system, size_t slot_bytes)
{
    if (!system) {
        return;
    }
    void** vtable = *(void***)system;
    const uintptr_t fn = *(uintptr_t*)((unsigned char*)vtable + slot_bytes);
    _asm {
        mov ecx, system
        call fn
    }
}

// RNG draw tracing for the rollback tail. Sound/effects/camera all draw from the one global
// MtRandom, so a tail system that consumes draws in the live pass but not in the replay (or the
// reverse) shifts mti for the tick that follows. DMC4_RNG_TRACE=1 names every replayed system
// that moves the draw index, which is the only way to tell a snapshot miss from a presentation
// draw leaking into the shared stream.
static bool rng_trace_enabled()
{
    static int enabled = -1;
    if (enabled < 0) {
        char value[8] = {};
        enabled = netplay_settings::get().diag.rng_trace ? 1 : 0;
    }
    return enabled != 0;
}

static void call_tail_system(void* system, size_t slot_bytes, const char* name)
{
    const int32_t before = mt_random_mti();
    call_system(system, slot_bytes);
    const int32_t after = mt_random_mti();
    if (before != after && rng_trace_enabled()) {
        utility::screen(fmt::format("rng tail {}: mti {} -> {}", name, before, after), 0xFF9ACDFF);
    }
}

// A camera counts its shake units (uDevilCamera +0x270) and takes no new one at 8 (vibReq 0x531B60 / 0x531A80, vib2Req
// 0x531AF0); each request counts on its camera, but the unit's destructor (uVegasControl 0x8A9EA8) takes one off
// sMediator::mpCamera, whichever camera is current when the unit is deleted. In co-op that is often another player's, so
// the counts drift, differently on each machine, and a request skipped on one machine and not the other (its spawn draws
// from the random stream) splits the games. Under netplay the cap is off: the counts are kept but never read; the cap
// only limits screen shake. With DMC4_SHAKE_LOG's hooks on 0x531A80 / 0x531AF0 the first two immediates live in their
// trampolines, so the cap stays on for those two there (diagnostics only).
void shake_cap(bool on)
{
    static bool current = true;
    if (on == current) {
        return;
    }
    current = on;
    for (uintptr_t at : {0x00531A86u, 0x00531AF6u, 0x00531B6Bu}) {   // each `cmp dword ptr [reg+270h], 8`: its immediate
        DWORD old_protect = 0;
        VirtualProtect((void*)at, 1, PAGE_EXECUTE_READWRITE, &old_protect);
        *(uint8_t*)at = on ? 0x08 : 0xFF;   // -1: never reached
        VirtualProtect((void*)at, 1, old_protect, &old_protect);
    }
}

// sMain::executeJob 0x90DC80 runs its jobs on mJobPt (+0x8C) threads, which take them from one queue in whatever order
// they get there; with 1 the main thread runs them all, in queue order. Simulated ticks and tails run that way under
// netplay and the probe (the units draw from the one random stream); presentation between them keeps the game's threads.
struct MainThreadJobs {
    uint32_t* count = nullptr;
    uint32_t saved = 0;
    explicit MainThreadJobs(sDevil4Main* main, bool on) {
        if (on && main) {
            count = (uint32_t*)((unsigned char*)main + 0x8C);
            saved = *count;
            *count = 1;
        }
    }
    ~MainThreadJobs() { if (count) *count = saved; }
};

// This machine asks for a pause: its trainer is open with Trainer Pauses on, its pause hotkey / checkbox is on, or Esc /
// Start paused it (g_menu_paused). Sent in its input (kInputPause), so every machine pauses the same ticks: one machine
// pausing alone would split the session.
bool local_pause_wanted()
{
    return (WorkRate::menu_open && TrainerPause::mod_enabled) || WorkRate::hotkey_paused || g_menu_paused;
}

struct SimSpeed {
    sWorkRate* wr = nullptr;
    bool paused = false;
    SimSpeed(bool online, bool pause) {
        if (!online || !(wr = devil4_sdk::get_work_rate())) {
            wr = nullptr;
            return;
        }
        if (!g_sim_speed_known) {
            g_sim_speed = wr->global_speed > 0.0f ? wr->global_speed : 1.0f;   // a machine paused when the session began
            g_sim_speed_known = true;
        }
        paused = pause;
        wr->global_speed = paused ? 0.0f : g_sim_speed;
    }
    ~SimSpeed() {
        if (!wr) return;
        if (!paused) g_sim_speed = wr->global_speed;   // what the tick set (the game's own slowdowns) carries on
        wr->global_speed = g_sim_speed;
    }
};

// What the simulation calls the view (isDispSphere, lock-on): each player's camera with one aspect ratio
// (sdk/SimView.hpp, answered by Coop's isDispSphere hook and lock-on cache), not the viewports, whose frusta follow the
// screen (split layout, a view in its own window, window shape) and differ between machines. Only on this thread: the
// render jobs that run beside the tick keep culling with the viewports.
struct SimViews {
    bool on = false;
    explicit SimViews(bool want) {
        if (!want) return;
        on = true;
        coop_context::fixed_views_thread = GetCurrentThreadId();
        coop_context::fixed_views = true;
    }
    ~SimViews() {
        if (on) coop_context::fixed_views = false;
    }
};

void run_tail_simulation(sDevil4Main* main)
{
    if (!main) {
        return;
    }
    SimViews sim_views(fixed_timing_wanted());
    MainThreadJobs main_thread_jobs(main, fixed_timing_wanted());
    // sDevil4Main::move's tail block is 0x8AF04C..0x8AF13B (read in the IDB): it calls
    // 0x1037C, 0x103C0, 0x10378, 0x10358, 0x103A0, 0x103AC (all vtable +0x18),
    // 0x103A8 (+0x24), sDevil4Sound (sDevil4Sound::mpInstance 0x00E47D38), 0x103A4, 0x10390,
    // 0x1034C, sub_8AFE20(main), 0x10348, 0x10398, 0x103B8, 0x1039C, sub_8AFD60, 0x10370 -
    // and after two of them the presentation helpers sub_AA7F40 (vertex-buffer
    // Unlock on 0x10378), sub_8F33B0 (the 0x10348 present: WaitForSingleObject +
    // D3D present) and sub_8AFD60 (SetThreadExecutionState), which stay out.
    // The order is the game's: sWorkRate after sMediator / sSave. 0x10378, 0x00E47D38 and
    // the 32-list walk sub_8AFE20 (list heads at main + 0x102F0, stride 24, 0x300 bytes:
    // the pass that moves the stage units) all write state the checksum covers
    // (model.now_frame_quat / now_frame_pos, facing_direction, the cancel-permission
    // bytes 0x0C51..0x0C5A, enemies[] position / target_position / knockback_*), so a
    // replay without them splits the machines. 0x103A4::move is 0x00484B40, an empty
    // stub, so it needs no replay.
    if (full_tail()) {
        call_tail_system(main_member(main, 0x1037C), 0x18, "sDevil4Effect");
    }
    call_tail_system(main_member(main, 0x103C0), 0x18, "timers");
    if (full_tail()) {
        call_tail_system(main_member(main, 0x10378), 0x18, "system 0x10378");
        call_tail_system(main_member(main, 0x10358), 0x18, "sCamera");
        call_tail_system(main_member(main, 0x103A0), 0x18, "emitters");
        call_tail_system(main_member(main, 0x103AC), 0x18, "8-entry list");
    }
    call_tail_system(main_member(main, 0x103A8), 0x24, "route queue");
    if (g_replay_tail_full && !heap_restoring()) {
        // sDevil4Sound::mpInstance (created in sDevil4Main init at 0x8AE1A1 through
        // sub_486E70(0x560, 0x10)); null until then, and call_system dereferences only a
        // non-null system.
        call_tail_system((void*) * (uintptr_t*)0x00E47D38, 0x18, "sDevil4Sound");
    }
    call_tail_system(main_member(main, 0x10390), 0x18, "state machine");
    if (full_tail()) {
        call_tail_system(main_member(main, 0x1034C), 0x18, "sDevil4Tool");
        ((int(__stdcall*)(sDevil4Main*))0x008AFE20)(main);
    }
    call_tail_system(main_member(main, 0x10398), 0x18, "sMediator");
    if (full_tail()) {
        call_tail_system(main_member(main, 0x103B8), 0x18, "sSave");
    }
    call_tail_system(main_member(main, 0x1039C), 0x18, "sWorkRate");
    if (full_tail()) {
        call_tail_system(main_member(main, 0x10370), 0x18, "system 0x10370");
    }
}

#pragma endregion

#pragma region fpu_stuff
// The simulation runs as an sMain job (sMain::executeJob -> jobProc -> uEnemy::move), so the same
// code can execute on a worker thread. A worker may carry a different MXCSR than the thread that
// ran the previous frame (FTZ / DAZ / rounding), which changes float results without changing any
// game state - exactly the shape of a rollback that is frozen in one window and correct in the
// next. Pin the word the first tick observed, restore it at the start of every tick, and report
// the first time the word or the executing thread actually changed.
// uEm000Base::addGravity is x87 (fld/fstp), so the x87 control word matters as well as MXCSR:
// both are per-thread and both change results without touching game state.
//
// Cross-machine (netdump f154): the first-observed word is per MACHINE - each machine pinned
// its own workers' environment, and every x87 float afterwards carried that difference as a
// sub-ulp divergence (knockback rotation 3rd decimal, style / guard / disaster gauge) from the
// first combat window on. The canonical word is therefore captured ONCE at on_initialize on
// the startup thread - same exe, same value on both machines - and every tick is forced to it.
static uint32_t g_sim_mxcsr = 0;
static uint32_t g_sim_x87cw = 0;
static bool g_sim_env_known = false;
static uint32_t g_sim_thread = 0;
static int g_sim_env_reports = 0;
static uint32_t g_canonical_mxcsr = 0;
static uint32_t g_canonical_x87cw = 0;
static bool g_canonical_env_ready = false;

static void capture_canonical_environment()
{
    g_canonical_mxcsr = _mm_getcsr();
    g_canonical_x87cw = _controlfp(0, 0);
    g_canonical_env_ready = true;
    utility::screen(fmt::format("netplay env: mxcsr {:08X} x87 {:04X}",
        g_canonical_mxcsr, g_canonical_x87cw), 0xFF9ACDFF);
}

static void pin_simulation_environment()
{
    // MXCSR bits 0-5 are the sticky exception FLAGS (invalid/denormal/zero/.../precision):
    // purely diagnostic, they cannot change float results, and they accumulate per thread
    // from ordinary inexact math (the laptop's sim threads show 0x1FA5 vs the PC's 0x1FA0
    // from the PE bit alone). Compare and enforce only the bits that do alter results:
    // rounding control, DAZ, FTZ and the exception masks.
    constexpr uint32_t kMxcsrFlagBits = 0x3F;
    const uint32_t csr = _mm_getcsr();
    const uint32_t x87 = _controlfp(0, 0);
    const uint32_t thread = (uint32_t)GetCurrentThreadId();
    if (!g_sim_env_known) {
        g_sim_mxcsr = csr;
        g_sim_x87cw = x87;
        g_sim_thread = thread;
        g_sim_env_known = true;
    }
    const uint32_t want_csr = g_canonical_env_ready ? g_canonical_mxcsr : g_sim_mxcsr;
    const uint32_t want_x87 = g_canonical_env_ready ? g_canonical_x87cw : g_sim_x87cw;
    if ((csr & ~kMxcsrFlagBits) == (want_csr & ~kMxcsrFlagBits) && x87 == want_x87
        && thread == g_sim_thread) {
        return;
    }
    if (g_sim_env_reports < 4) {
        ++g_sim_env_reports;
        utility::screen(fmt::format(
            "netplay: sim env changed: mxcsr {:08X}->{:08X} x87 {:04X}->{:04X} thread {}->{}",
            want_csr & ~kMxcsrFlagBits, csr & ~kMxcsrFlagBits, want_x87, x87,
            g_sim_thread, thread), 0xFF9ACDFF);
    }
    if ((csr & ~kMxcsrFlagBits) != (want_csr & ~kMxcsrFlagBits)) {
        // keep the thread's own sticky flags, force the mode bits to canonical
        _mm_setcsr((csr & kMxcsrFlagBits) | (want_csr & ~kMxcsrFlagBits));
    }
    if (x87 != want_x87) {
        _controlfp(want_x87, 0xFFFFFFFFu);
    }
}
#pragma endregion

#pragma region devil4main_move

// MtRandom lives in sdk/MtRandom.hpp (layout, addresses, the non-standard seeding); the game tick
// stubs below are the only usercalls this file still needs.
// usercall :(
static __forceinline void sCollisionGame__checkInit_sub_47B620(sCollisionGame* col) {
    static constexpr auto func = 0x0047B620;
    _asm {
        mov eax, col
        call func
    }
}
// usercall :(
static __forceinline void sCollisionGame__checkPushMain_sub_47BBA0(sCollisionGame* col) {
    static constexpr auto func = 0x0047BBA0;
    _asm {
        mov eax, col
        call func
    }
}
// usercall :(
static __forceinline void sMediator__clearEnemyList_sub_4937A0(sMediator* med) {
    static constexpr auto func = 0x004937A0;
    _asm {
        mov eax, med
        call func
    }
}
// usercall :(
static __forceinline void sCollisionGame__checkAttackMain_sub_47BC30(sCollisionGame* col) {
    static constexpr auto func = 0x0047BC30;
    _asm {
        mov eax, col
        call func
    }
}

// usercall :( sCollision::setup takes its object in edi (0x95B7C0), not ecx/eax.
static __forceinline void sCollision__setup_sub_95B7C0(void* col) {
    static constexpr auto func = 0x0095B7C0;
    _asm {
        mov edi, col
        call func
    }
}

// The deterministic subset of sMain::move. The outer presented frame calls this once; after a
// rollback load every Advance calls it again from the restored timing state, including the final
// forward Advance. Wall-clock counters and sleeping deliberately stay in the frame pacer.
void update_simulation_timing(sDevil4Main* main)
{
    main->mNumThreads = main->mNumThreadsLateUpdate;
    main->mSkip = (main->mPause && main->mSkip) ? main->mSkip - 1 : 0;
    // Same pin as run_simulation_tick: sMain_move_fixed calls this outside the tick, with the
    // tail's measured fps still in mFps - mFrameTimer / mFPSActual must not carry it.
    if (main->mFPSlock > 0.0f) {
        main->mFps = main->mFPSlock;
    }
    main->mTimer = g_sctx.g_simTimeUs / 1000;
    main->mFrameTimer = (int32_t)((double)main->mFps * (double)main->mTimer / 1000.0);
    main->mFPSActual = main->mFps;
    main->mDeltaTimeNorm = main->mSpeedGlobal;
}

// The native sDevil4Main::move prelude that runs BEFORE the unit/collision tick block our
// detour replaces: sCollision::setup (0x8AEEEA), the mediator frame flag + message-queue
// reset, and sArea::move (0x8AEFC6, which dispatches aRoom::move and the room state machine).
// The plain path and a session's first forward frames get these once from the native frame.
// A rollback re-run executes several ticks inside one presented frame, so each re-simulated
// tick (and the forward tick that follows a load) must run its own prelude or the room/collision
// state advances once while the simulation advances check_distance times. Device polling,
// rendering and the presentation draws in the native prelude stay out: inputs come from the
// recorded pad and the tail owns presentation.
void run_frame_prelude(sDevil4Main* main)
{
    // 0x8AEEC1..0x8AEECC: sDevil4Effect's frame start (vtable +0x20). The other prelude calls are devices
    // (pad 0x1035C, keyboard 0x10388, mouse 0x10384, vibration 0x1038C), loading (sResource 0x10354),
    // rendering (sPrim, the GPU particles, sRender, sShader) or empty (0x1034C +0x24).
    if (heap_restoring()) {
        call_system(main_member(main, 0x1037C), 0x20);
        // 0x8AEECE..0x8AEED4: sPrim's per-frame reset (sub_A34C00, edi = sPrim). Effects submit primitives during the tick;
        // without the reset the frames simulated again kept theirs, and the next drawn frame drew primitives of particles a
        // rewind had already taken away.
        if (void* prim = main_member(main, 0x10360)) {
            const uintptr_t reset = 0x00A34C00;
            __asm {
                mov edi, prim
                call reset
            }
        }
    }
    // 0x8AEEDF..0x8AEEEA: mpCollision+0x179 = 1, then sCollision::setup (edi = the object).
    if (void* col = main->mpD4Collision) {
        *(uint8_t*)((unsigned char*)col + 0x179) = 1;
        sCollision__setup_sub_95B7C0(col);
    }
    // sMediator member_0x468 is a BYTE cleared to 0 (0x8AEF12), under the mediator CS in the
    // native path; the session tick is single-threaded with audio frozen, so a plain store is safe.
    if (sMediator* med = main->mpMediator) {
        *(uint8_t*)((unsigned char*)med + 0x468) = 0;
    }
    if (void* msg = main_member(main, 0x103A0)) {
        unsigned char* entry = (unsigned char*)msg + 872;
        for (int i = 0; i < 12; ++i) {
            *(uint32_t*)entry = 0;
            entry += 832;
        }
    }
    call_system(main_member(main, 0x10374), 0x18);   // sArea::move
}

static bool g_probe_replay = false;   // the rollback probe's re-run ticks (no GekkoNet event)
static bool g_probe_coop = false;     // test switch DMC4_PROBE_COOP: a second player with random input
// One simulation tick, shared by the plain path and by every GekkoNet advance event
// (rollback included), so a re-simulated tick runs exactly the same code as the
// original pass. The lockstep clock belongs to the tick: HandleRollback (stress_session.cpp:164)
// rewinds the session by check_distance frames with one load event and then issues
// check_distance - 1 rollback advances plus one forward advance, so a presented frame
// runs check_distance ticks and only makes one frame of forward progress. Advancing the
// clock once per presented frame instead of once per tick loses check_distance - 1 frames
// every frame, which is what froze the in-game clock.
// Advance-event inputs are applied by the CALLER (pump_gekko_events, per control online);
// this function never touches the pad, so a re-simulated tick sees exactly what the pump wrote.
// Files a tick asks for are read by the loader thread and handed over by sResource's step in the frame prelude, once per
// presented frame: a unit polling for one saw it on another tick on each machine (player 2's motion files after his
// spawn: one machine played the move's 101 frames, the other a 14-frame stand-in). Online, every tick ends with the
// loader done (sResource +0xA050 queued, +0xA098 busy) and the step run, so a file asked for on tick N is there on tick
// N + 1 on every machine.
void settle_loads(sDevil4Main* main)
{
    if (!g_netplay || !g_netplay->get_session()) {
        return;
    }
    const uintptr_t res = *(const uintptr_t*)0x00E552D0;   // sDevil4Resource::mpInstance
    if (!res || (uintptr_t)main_member(main, 0x10354) != res) {
        return;
    }
    const auto pending = [res] {
        return *(const volatile uint32_t*)(res + 0xA050) != 0 || *(const volatile uint8_t*)(res + 0xA098) != 0;
    };
    if (!pending()) {
        return;
    }
    const DWORD start = GetTickCount();
    while (pending() && GetTickCount() - start < 3000) {
        Sleep(0);
    }
    call_system((void*)res, 0x18);
}

// The keyboard isn't in the input the machines share, and both games read it even in the background (BackgroundRendering):
// a key pressed anywhere would reach each machine's tick at another time (the player's interface 0x7A9440,
// setInterfaceInfoKB, the camera, Coop's peripheral update). Ticks run with no key down; the state is back for the menus
// and the GUI after.
struct NeutralKeyboard {
    uint32_t saved[6][8];
    sKeyboard* kb = nullptr;
    explicit NeutralKeyboard(bool on)
    {
        kb = on ? *(sKeyboard**)0x00E559C0 : nullptr;   // sKeyboard::mpInstance
        if (!kb) {
            return;
        }
        uint32_t* parts[6] = {kb->mState.on, kb->mState.old, kb->mState.trg, kb->mState.release, kb->mState.change, kb->mState.rep};
        for (int i = 0; i < 6; ++i) {
            std::memcpy(saved[i], parts[i], sizeof saved[i]);
            std::memset(parts[i], 0, sizeof saved[i]);
        }
    }
    ~NeutralKeyboard()
    {
        if (!kb) {
            return;
        }
        uint32_t* parts[6] = {kb->mState.on, kb->mState.old, kb->mState.trg, kb->mState.release, kb->mState.change, kb->mState.rep};
        for (int i = 0; i < 6; ++i) {
            std::memcpy(parts[i], saved[i], sizeof saved[i]);
        }
    }
};

void run_simulation_tick(sDevil4Main* main, GekkoGameEvent* event, SimCtx& ctx)
{
    struct InSim { InSim() { g_in_sim_tick = true; } ~InSim() { g_in_sim_tick = false; } } in_sim;
    g_pres_thread = fixed_timing_wanted() ? GetCurrentThreadId() : 0;   // the thunks pass through otherwise
    SimSpeed sim_speed(event != nullptr && fixed_timing_wanted(), event != nullptr && g_tick_paused);
    NeutralKeyboard neutral_keyboard(fixed_timing_wanted());   // netplay and the probe only: off them the keyboard plays
    SimViews sim_views(fixed_timing_wanted());
    MainThreadJobs main_thread_jobs(main, fixed_timing_wanted());
    g_rng_eips.clear();
    g_rng_stacks.clear();
    g_tick_frame = event ? (int)event->data.adv.frame : -1;
    g_effect_gen_calls = 0;
    ++g_tick_serial;
    {
        // diagnostics: the inputs this tick runs on and the pads they were written to (FNV)
        static const bool shake_log = netplay_settings::get().diag.shake_log;
        const auto fnv = [](const void* p, size_t n) {
            uint32_t h = 2166136261u;
            for (size_t k = 0; k < n; ++k) h = (h ^ ((const uint8_t*)p)[k]) * 16777619u;
            return h;
        };
        if (shake_log && event) {
            g_tick_input_hash = fnv(event->data.adv.inputs, 2 * sizeof(NetplayInputInfo));
            for (int c = 0; c < 2; ++c) {
                sDevil4Pad* pad = netplay_pad_for(c);
                // player 1's pad: its header (to mBtn), buttons to presses, sensor and rumble apart
                const cPadInfo* pi = pad ? &pad->mPadInfo[0] : nullptr;
                const size_t head = pi ? (size_t)((const char*)&pi->mBtn - (const char*)pi) : 0;
                const size_t sensor = pi ? (size_t)((const char*)&pi->mSensor - (const char*)pi) : 0;
                const size_t vib = pi ? (size_t)((const char*)&pi->mVibInfo - (const char*)pi) : 0;
                g_tick_pad_hash[c] = pi ? fnv(pi, sizeof *pi) : 0;
                g_tick_raw_hash[c] = pi && c == 0 ? (fnv(pi, head) & 0xFF000000u) | (fnv((const char*)pi + head, sensor - head) & 0xFF0000u) |
                    (fnv((const char*)pi + sensor, vib - sensor) & 0xFF00u) | (fnv((const char*)pi + vib, sizeof *pi - vib) & 0xFFu) : 0;
            }
        }
    }
    restore_tick_rng();
    g_reseed_thread = GetCurrentThreadId();
    g_reseed = event != nullptr && reseeding();
    struct ReseedOff { ~ReseedOff() { g_reseed = false; } } reseed_off;
    reseed_step(10);
    pin_simulation_environment();
    // The measured fps is frame-time smoothing, per machine, and it feeds both the clock
    // increment below and the captured timing state (timing.fps on the wire). Only the locked
    // rate may drive a lockstep clock - both machines must run the same FPS lock setting.
    // Lockstep only (netplay or the probe): the plain game ticks here too, and with the game's variable frame rate
    // (config FrameRate=2: lock 120, base mFps 60) the pin made every step 120 / fps instead of 60 / fps, the game at
    // double speed (2026-12-02).
    if (fixed_timing_wanted() && main->mFPSlock > 0.0f) {
        main->mFps = main->mFPSlock;
    }
    const bool replaying = (event && ctx.g_replaying_window) || g_probe_replay;
    const bool prelude = replaying && (netplay_settings::get().prelude || heap_restoring());
    if (prelude) {
        // 0x8AEE90 / 0x8AEE9B: sMediator applies pending frame-rate and frame-wait requests before sMain::move
        if (sMediator* med = main->mpMediator) {
            ((void(__thiscall*)(sMediator*))0x00493D10)(med);
            ((void(__thiscall*)(sMediator*))0x00493E20)(med);
        }
    }
    if (replaying) {
        update_simulation_timing(main);
    }
    const float fps = main->mFps;
    ctx.g_simTimeUs += (fps == 60.0f) ? 16667 : (uint64_t)(1000000.0 / fps);

    if (prelude) {
        run_frame_prelude(main);
    }
    if (event) {
        hold_synced_lines(false);   // the session runs: its ticks move everything
    }
    // the host rules in force this tick, on every machine: the version player 1's input names (host_rules)
    if (event && g_mode == NetplayMode::Online) {
        host_rules::tick(g_tick_rules);
    }
    // the mods' per-tick work (Coop's tick), forward and re-simulated alike: after the prelude, as on a forward tick
    reseed_step(11);   // after the prelude, which only re-simulated ticks run here
    frame_hooks::tick_start(g_tick_frame);

    reseed_step(12);
    sCollisionGame__checkInit_sub_47B620(main->mpCollisionGame);
    main->mpUnit->moveExForAll();
    reseed_step(13);
    main->mpD4Collision->move();
    reseed_step(14);
    sCollisionGame__checkPushMain_sub_47BBA0(main->mpCollisionGame);
    reseed_step(15);
    sMediator__clearEnemyList_sub_4937A0(main->mpMediator);
    for (int w = 0; w < 0x20; ++w) {
        main->mpUnit->sync0(w);
    }
    main->mpUnit->moveAfter();
    reseed_step(16);
    sCollisionGame__checkAttackMain_sub_47BC30(main->mpCollisionGame);
    // the native block's FRAME_END site (0x8AF03F) is skipped with it: the debug server and plugins run here,
    // once per forward tick
    if (!ctx.g_resimulating) {
        const bool reseed = g_reseed;
        g_reseed = false;   // not the simulation's: the local passes keep the stream as they found it
        {
            // forward ticks only: what runs here (mods' frame-end work, plugins, the debug server) must not draw from the
            // game's random stream, or the same frame simulated again would draw differently
            MtRandom saved;
            std::memcpy(&saved, mt_random_global(), sizeof saved);
            frame_hooks::frame_end();
            std::memcpy(mt_random_global(), &saved, sizeof saved);
        }
        local_world::tick();   // the local units (visual mods), never re-simulated: after the forward tick, before the draw
        g_reseed = reseed;
    }
    reseed_step(17);
    call_system(main->mpD4Collision, 0x20);   // original 0x8AF03F post-attack sync pass
    reseed_step(18);
    settle_loads(main);
    {
        // Test switch DMC4_TEST_DESYNC=<frame>:<control>[:<every>]: the machine playing <control> moves the first enemy
        // 50 cm on that frame (and every <every> frames after), in every tick of it, re-simulated ones too: a difference
        // of this machine's own, as a real cause would be, for the resync to correct.
        const netplay_settings::DesyncTest& desync = netplay_settings::get().test.desync;
        const int f = event ? (int)event->data.adv.frame : -1;
        if (desync.frame >= 0 && f >= desync.frame && g_local_control == desync.control &&
            (f == desync.frame || (desync.every > 0 && (f - desync.frame) % desync.every == 0))) {
            const sUnit* su = (const sUnit*)*(const uintptr_t*)0x00E552CC;
            const uintptr_t u = su ? (uintptr_t)su->mMoveLine[15].mTop : 0;
            if (u) {
                *(float*)(u + 0x30) += 50.0f;
                if (!ctx.g_resimulating) {
                    char text[80];
                    snprintf(text, sizeof text, "test desync f%d", f);
                    probe_log(text);
                }
            }
        }
    }
    // the tick consumed the pinned stream: the next save must capture the live state again
    g_tick_rng_fresh = false;
}

// Shared GekkoNet event pump for both session types: drain one presented frame's
// save/load/advance events. Desync session-events are read by the caller first so the
// diagnostic samples are the exact pair (see StressTestComponent::move). The pump never
// destroys the session; the caller decides what a broken rollback means. `input_players`:
// 1 = the stress session's single input on the game pad; N = an online session, whose
// advance inputs are N concatenated NetplayInputInfo blocks, block i = control i.
SessionPumpResult pump_gekko_events(GekkoSession* session, sDevil4Main* main, SimCtx& ctx, int input_players)
{
    SessionPumpResult result{};

    int count = 0;
    GekkoGameEvent** updates = gekko_update_session(session, &count);

    bool skip_rollback_save = false;
    for (int i = 0; i < count; ++i) {
        GekkoGameEvent* event = updates[i];
        switch (event->type) {
        case GekkoSaveEvent:
            if (result.rollback_broke && skip_rollback_save) {
                break;
            }
            if (result.save_refused) {
                // The ring is compromised for this window: keep the re-simulation on the
                // original timeline (its tail included) and keep advancing, so the game's frame
                // counter stays aligned with GekkoNet's - only the state writes stop, or later
                // loads would restore a stale slot. Not calling save_game again avoids error
                // spam: every further save would refuse the same way.
                if (ctx.g_resimulating) {
                    run_tail_simulation(main);
                }
                break;
            }
            if (!g_devil4_state.save_game(main, event, ctx)) {
                // A missing save leaves the ring slot stale: the next load of that frame would
                // restore whatever the previous occupant left behind.
                result.save_refused = true;
                result.rollback_broke = true;
                if (ctx.g_resimulating) {
                    run_tail_simulation(main);
                }
            } else {
                ++result.saves;
                netplay_test::page_saved((int)event->data.save.frame, *event->data.save.checksum);
                if (ctx.g_resimulating) {
                    // Gekko emits the advance then its save (stress_session.cpp:175), and the
                    // original pass runs its tail only after the detour returns - so the order a
                    // frame really saw was tick(N) -> save(N) -> tail(N). Running the tail here,
                    // after the pack, is the only place that reproduces it: the re-run save then
                    // holds the pre-tail state, exactly like the save it is compared against.
                    run_tail_simulation(main);
                }
            }
            break;
        case GekkoLoadEvent:
            if (!g_devil4_state.load_game(main, event, ctx)) {
                // Historical events are suppressed below; only the final forward Advance runs.
                result.rollback_broke = true;
                result.load_refused = true;
                ctx.g_replaying_window = false;
            } else {
                ctx.g_replaying_window = true;
                ++result.loads;
                netplay_test::page_loaded((int)event->data.load.frame, true);
                // The loaded state is pre-tail, including the pad as that frame's tick left it.
                run_tail_simulation(main);
            }
            break;
        case GekkoAdvanceEvent:
            ctx.g_resimulating = event->data.adv.rolling_back;
            if (!event->data.adv.rolling_back) {
                // the native tail belongs to the forward tick: re-simulated frames get theirs
                // from the save events above, and a stalled frame (no forward Advance) gets no
                // tail at all - see g_native_tail_due
                g_native_tail_due = true;
                ++result.forward_ticks;
            }
            skip_rollback_save = result.load_refused && ctx.g_resimulating;
            if (skip_rollback_save) {
                // restore_battle refused before writing: discard historical Advances/Saves and
                // execute only the final forward Advance once from the still-live state.
                break;
            }
            {
                const NetplayInputInfo* blocks = (const NetplayInputInfo*)event->data.adv.inputs;
                g_tick_paused = false;
                g_tick_rules = blocks[0].mRules;
                uint32_t pausers = 0;
                for (int player = 0; player < (input_players > 1 ? input_players : 1); ++player) {
                    if (blocks[player].mFlags & kInputPause) {
                        g_tick_paused = true;
                        pausers |= 1u << player;
                    }
                }
                if (!event->data.adv.rolling_back) {
                    g_tick_pausers = pausers;
                }
            }
            if (input_players > 1) {
                const NetplayInputInfo* blocks = (const NetplayInputInfo*)event->data.adv.inputs;
                for (int player = 0; player < input_players; ++player) {
                    apply_recorded_input_control(blocks[player], player);
                }
            } else {
                apply_recorded_input(event->data.adv.inputs);
            }
            resync_note_advance(event);
            ++result.ticks;
            netplay_test::page_advance((int)event->data.adv.frame, event->data.adv.rolling_back,
                !event->data.adv.rolling_back);
            run_simulation_tick(main, event, ctx);
            // the frame's tail runs after its save event (see GekkoSaveEvent), never here
            break;
        default:
            break;
        }
    }
    ctx.g_resimulating = false;
    ctx.g_replaying_window = false;
    return result;
}

// Sound is presentation: never rewound (its heap, objects and stream buffers stay as they are). Two things keep it from
// following what a rewind removed:
//  - re-simulated frames queue no sounds: sDevil4Sound::requestSe 0xA47AA0 (stdcall, 8 arguments) is the only writer of
//    the command queue (+0x24, 60 bytes each, count at +0xF024), and a command keeps the unit it follows;
//  - after a rewind, every voice (+0x10850, 0x500 bytes each, count at +0x3CC64) that follows a unit no longer there
//    stops following it (source +0xA0 = 0: the update then keeps its last position). sub_A47E20 called the source's
//    vtable through a freed unit otherwise.
static std::unique_ptr<FunctionHook> g_request_se_hook;
static bool g_sound_from_resim = false;   // debug: let re-simulated frames queue sounds
using RequestSeFn = void(__stdcall*)(int, void*, int, int, void*, int, int, int);
// a word read for a diagnostic line, 0 where nothing can be read
static uint32_t peek_word(uintptr_t p)
{
    __try {
        return *(const uint32_t*)p;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static void __stdcall request_se_detour(int a1, void* res, int a3, int a4, void* a5, int a6, int a7, int a8)
{
    if (g_sctx.g_resimulating && !g_sound_from_resim) {
        return;
    }
    if (res && res != (void*)-1 && heap_snapshot::active() && !heap_snapshot::resource_live((uintptr_t)res)) {
        // diagnostics: a sound asked for with a resource that is no longer loaded, and who asked (-1: the game's "none")
        static int logged = 0;
        if (logged++ < 10) {
            void* frames[14];
            const USHORT n = RtlCaptureStackBackTrace(0, 14, frames, nullptr);
            static const uintptr_t dll = (uintptr_t)GetModuleHandleA("dinput8.dll");
            char text[400];
            const uintptr_t r = (uintptr_t)res;
            int at = snprintf(text, sizeof text, "requestSe with a resource no longer loaded %08X (first word %08X), stack",
                (unsigned)r, peek_word(r));
            for (USHORT k = 0; k < n && at < (int)sizeof text - 16; ++k) {
                const uintptr_t a = (uintptr_t)frames[k];
                at += snprintf(text + at, sizeof text - at, a >= dll && a < dll + 0x1500000 ? " d+%X" : " %08X",
                    (unsigned)(a >= dll && a < dll + 0x1500000 ? a - dll : a));
            }
            probe_log(text);
        }
    }
    // a request may draw from the game's random stream (variations), and re-simulated ticks make none: it leaves the stream
    // as it was, or a frame simulated forward and the same frame simulated again would draw differently
    MtRandom saved;
    const bool keep = heap_restoring();
    if (keep) {
        std::memcpy(&saved, mt_random_global(), sizeof saved);
    }
    g_request_se_hook->get_original<std::remove_pointer_t<RequestSeFn>>()(a1, res, a3, a4, a5, a6, a7, a8);
    if (keep) {
        std::memcpy(mt_random_global(), &saved, sizeof saved);
    }
}

// sStylishCount::addComboGauge 0x4A5DC0 and addComboGauge2 0x4A5FE0 (the Snatch, the Buster, bonus points; eax = the
// instance; stack: return, key, ...): the style repetition guard
// (30 entries from +0x24: status, key, timer; setRepetitionGuard 0x4A6200) compares keys by value. A key is an .atk entry
// (the Resource heap, the same on both machines), a small number, or attack data inside a unit (a shell's own): that one
// is an address, and a shell made where a dead one was counts as the same attack. The machines' heaps are laid out
// apart (each spent its own time in the room before the session), so that reuse happened on one machine only and the
// style gains went apart. Online, a key inside the Unit heap becomes its unit's class and its place in it: the same on
// both machines, and what the reuse made it most of the time.
static std::unique_ptr<FunctionHook> g_combo_gauge_hook, g_combo_gauge2_hook;
static uintptr_t g_combo_gauge_original = 0, g_combo_gauge2_original = 0;
static void __stdcall combo_gauge_entry(uint32_t* stack, int which)
{
    static const bool log = netplay_settings::get().diag.shake_log;
    if (log) {
        log_style(stack[0], stack[1], which == 0 ? stack[3] : stack[2], which == 0 ? stack[4] : stack[3],
            which == 0 ? stack[5] : stack[4]);
        // the game's return addresses on the stack (its frames have no frame pointers for a walk)
        char text[300];
        int at = snprintf(text, sizeof text, "style stack f%d pass %u:", g_tick_frame, g_tick_serial);
        int found = 0;
        for (int k = 0; k < 400 && found < 14 && at < (int)sizeof text - 12; ++k) {
            const uint32_t v = stack[k];
            if (v >= 0x00401000u && v < 0x00B85000u) {
                at += snprintf(text + at, sizeof text - at, " %08X", v);
                ++found;
            }
        }
        probe_log(text);
    }
    if (!fixed_timing_wanted() || !heap_snapshot::active()) {
        return;
    }
    uintptr_t block = 0;
    uint32_t bytes = 0;
    const char* heap = heap_snapshot::locate(stack[1], block, bytes);
    if (!heap || !block || std::strcmp(heap, "Unit") != 0) {
        return;
    }
    const uint32_t vtable = *(const uint32_t*)block;
    const uint32_t kind = vtable >= 0x00400000u && vtable < 0x01000000u ? vtable : bytes;   // a mod's unit: its size
    stack[1] = ((kind * 2654435761u) ^ ((stack[1] - (uint32_t)block) << 1)) | 1u;   // odd: never an address
}
naked void combo_gauge_detour()
{
    __asm {
        pushad
        push 0
        lea eax, [esp + 36]
        push eax
        call combo_gauge_entry
        popad
        jmp dword ptr [g_combo_gauge_original]
    }
}
naked void combo_gauge2_detour()
{
    __asm {
        pushad
        push 1
        lea eax, [esp + 36]
        push eax
        call combo_gauge_entry
        popad
        jmp dword ptr [g_combo_gauge2_original]
    }
}

// Game state the draw writes and the tick reads. A forward frame draws, a re-simulated one doesn't, so on each machine the
// tick read what its own last draw left. Each one is recomputed in the tick, before its reader, as the draw computes it.
// - uEm030Spada (the flying swords): its draw (vtable slot 9, 0x70FC70) sets +0x1A4C = its parent's (+0x1A48) +0x264C;
//   sub_70FE70 (its move) makes or drops its effect on that flag, an effect whose start draws from the game's random stream.
static std::unique_ptr<FunctionHook> g_spada_hook;
static uintptr_t g_spada_original = 0;
static void __stdcall spada_flag(uintptr_t spada)
{
    if (!fixed_timing_wanted() || !spada) {
        return;
    }
    const uintptr_t parent = *(const uintptr_t*)(spada + 0x1A48);
    *(uint8_t*)(spada + 0x1A4C) = parent ? *(const uint8_t*)(parent + 0x264C) : 0;
}
naked void spada_detour()
{
    __asm {
        pushad
        push esi                    // sub_70FE70: the spada in esi
        call spada_flag
        popad
        jmp dword ptr [g_spada_original]
    }
}

// Presentation code draws from its own random stream while netplay or the probe runs the ticks (sdk/PresentationRng.hpp).
// A thunk per function: the caller's return address goes to a stack of its own, the original runs with the caller's
// stack as it was (any calling convention: register arguments, stack arguments it pops, ST0 or xmm results), then the
// stream is swapped back. Every general register is kept (the arithmetic flags after the original aren't: no call
// promises them); enter / leave touch no SSE or x87 state. The thunks run single-threaded on the ticks' thread, and
// nothing unwinds through a thunked function (they're game code), so the return stack stays balanced.
static uintptr_t g_pres_ret[256];
static int g_pres_top = 0;
static void __stdcall pres_enter() { presentation_rng::enter(); }
// An effect generator's parameters (uEffectVFR::initGeneratorParam): drawn from the stream seeded by the simulated frame
// and the call's place in it, so the same generator made on the same frame gets the same numbers on every machine: some
// units die with their effect (the em030 shells, sub_70E6B0 move 3), and an effect that lives a frame longer on one
// machine would desync their deaths. The count restarts with every simulated tick, forward or again.
static void __stdcall pres_enter_effect_gen()
{
    const uint32_t n = g_effect_gen_calls++;
    presentation_rng::enter_seeded(0x2F6B1A93u ^ ((uint32_t)g_tick_frame * 0x9E3779B1u) ^ (n * 0x85EBCA77u));
}
static void __stdcall pres_leave() { presentation_rng::leave(); }
// One thunk per hooked function (inline asm in a macro takes one instruction per __asm). On the ticks' thread, with room
// on the return stack: `enter_fn`, the original with the caller's stack as it was (the caller's return address waits on
// g_pres_ret), then pres_leave; anywhere else the original runs as it is.
#define PRES_THUNK(name, enter_fn, original) \
    naked void name() \
    { \
        __asm pushfd \
        __asm push eax \
        __asm mov eax, fs:[0x24] \
        __asm cmp eax, g_pres_thread \
        __asm jne pass_through \
        __asm cmp dword ptr [g_pres_top], 256 \
        __asm jae pass_through \
        __asm pop eax \
        __asm pushad \
        __asm call enter_fn \
        __asm popad \
        __asm popfd \
        __asm push eax \
        __asm push ecx \
        __asm mov ecx, g_pres_top \
        __asm mov eax, [esp + 8] \
        __asm mov dword ptr g_pres_ret[ecx * 4], eax \
        __asm inc ecx \
        __asm mov g_pres_top, ecx \
        __asm pop ecx \
        __asm pop eax \
        __asm add esp, 4 \
        __asm call dword ptr [original] \
        __asm push eax \
        __asm pushfd \
        __asm pushad \
        __asm call pres_leave \
        __asm popad \
        __asm popfd \
        __asm push eax \
        __asm push ecx \
        __asm mov ecx, g_pres_top \
        __asm dec ecx \
        __asm mov g_pres_top, ecx \
        __asm mov eax, dword ptr g_pres_ret[ecx * 4] \
        __asm mov [esp + 8], eax \
        __asm pop ecx \
        __asm pop eax \
        __asm ret \
        __asm pass_through: \
        __asm pop eax \
        __asm popfd \
        __asm jmp dword ptr [original] \
    }

// the stage's leaf animation unit (vtable 0xBDDFC8 +0x14, XfLeafAnim): the foliage's turbulence
static uintptr_t g_pres_orig_leaf = 0;
PRES_THUNK(pres_thunk_leaf, pres_enter, g_pres_orig_leaf)
// uEffectVFR::initGeneratorParam: an effect generator's random parameters (seeded per call: pres_enter_effect_gen)
static uintptr_t g_pres_orig_effect_gen = 0;
PRES_THUNK(pres_thunk_effect_gen, pres_enter_effect_gen, g_pres_orig_effect_gen)
// sound: a voice's random variation (sub_A47E20)
static uintptr_t g_pres_orig_sound_voice = 0;
PRES_THUNK(pres_thunk_sound_voice, pres_enter, g_pres_orig_sound_voice)
// sound: sub_A47500
static uintptr_t g_pres_orig_sound_cmd = 0;
PRES_THUNK(pres_thunk_sound_cmd, pres_enter, g_pres_orig_sound_cmd)
// cUtil::meleeEffectQuat: a hit effect's random turn
static uintptr_t g_pres_orig_melee_quat = 0;
PRES_THUNK(pres_thunk_melee_quat, pres_enter, g_pres_orig_melee_quat)
#undef PRES_THUNK
static std::unique_ptr<FunctionHook> g_pres_hooks[5];
// aRoom::pauseInChk 0x40DE10 after its early-outs (0x40DE6D: ebx pushed with the result 0, esi = the room): under netplay
// it never pauses (g_pause_from_inputs; the netplay pause is g_menu_paused).
static std::unique_ptr<FunctionHook> g_pause_check_hook;
static uintptr_t g_pause_check_original = 0;
naked void pause_check_detour()
{
    __asm {
        cmp byte ptr [g_pause_from_inputs], 0
        je original
        xor al, al
        pop ebx
        ret
    original:
        jmp [g_pause_check_original]
    }
}

static void install_presentation_thunks()
{
    struct Site { uintptr_t at; uintptr_t thunk; uintptr_t* original; };
    const Site sites[] = {
        {0x0075CDB0, (uintptr_t)&pres_thunk_leaf, &g_pres_orig_leaf},
        {0x0096AEC0, (uintptr_t)&pres_thunk_effect_gen, &g_pres_orig_effect_gen},
        {0x00A47E20, (uintptr_t)&pres_thunk_sound_voice, &g_pres_orig_sound_voice},
        {0x00A47500, (uintptr_t)&pres_thunk_sound_cmd, &g_pres_orig_sound_cmd},
        {0x0045F860, (uintptr_t)&pres_thunk_melee_quat, &g_pres_orig_melee_quat},
    };
    static_assert(std::size(sites) == std::size(g_pres_hooks), "a hook per thunk");
    for (size_t i = 0; i < std::size(sites); ++i) {
        g_pres_hooks[i] = std::make_unique<FunctionHook>(sites[i].at, sites[i].thunk);
        if (g_pres_hooks[i]->create()) {
            *sites[i].original = g_pres_hooks[i]->get_original();
        } else {
            spdlog::error("CoopOnline: presentation random stream: failed to hook {:x}", sites[i].at);
        }
    }
}

#pragma endregion

std::optional<std::string> install_simulation_hooks(CoopOnline* mod)
{
    (void)mod;
    capture_canonical_environment();
    install_presentation_thunks();
    g_pause_check_hook = std::make_unique<FunctionHook>(0x0040DE6D, (uintptr_t)&pause_check_detour);
    if (g_pause_check_hook->create()) {
        g_pause_check_original = g_pause_check_hook->get_original();
    } else {
        spdlog::error("CoopOnline: failed to hook the pause check");
    }
    rollback::add_range("netplay game speed", &g_sim_speed, sizeof g_sim_speed);
    rollback::add_range("netplay game speed known", &g_sim_speed_known, sizeof g_sim_speed_known);
    g_spada_hook = std::make_unique<FunctionHook>(0x0070FE70, (uintptr_t)&spada_detour);
    if (!g_spada_hook->create()) {
        return "Failed to hook uEm030Spada's effect update (0x70FE70)";
    }
    g_spada_original = g_spada_hook->get_original();
    g_combo_gauge_hook = std::make_unique<FunctionHook>(0x004A5DC0, (uintptr_t)&combo_gauge_detour);
    if (!g_combo_gauge_hook->create()) {
        return "Failed to hook sStylishCount::addComboGauge";
    }
    g_combo_gauge_original = g_combo_gauge_hook->get_original();
    g_combo_gauge2_hook = std::make_unique<FunctionHook>(0x004A5FE0, (uintptr_t)&combo_gauge2_detour);
    if (!g_combo_gauge2_hook->create()) {
        return "Failed to hook sStylishCount::addComboGauge2";
    }
    g_combo_gauge2_original = g_combo_gauge2_hook->get_original();
    g_request_se_hook = std::make_unique<FunctionHook>(0x00A47AA0, (uintptr_t)&request_se_detour);
    if (!g_request_se_hook->create()) {
        return "Failed to hook sDevil4Sound::requestSe";
    }
    {
        // the move lines' passes: the stream reseeded before each in a session's tick (g_reseed)
        const uintptr_t sites[3] = {0x008DC290, 0x008DC3D0, 0x008DC480};
        const uintptr_t detours[3] = {(uintptr_t)&line_pass_detour<0>, (uintptr_t)&line_pass_detour<1>,
            (uintptr_t)&line_pass_detour<2>};
        for (int i = 0; i < 3; ++i) {
            g_line_pass_hooks[i] = std::make_unique<FunctionHook>(sites[i], detours[i]);
            if (!g_line_pass_hooks[i]->create()) {
                return "Failed to hook sUnit's move line passes";
            }
            g_line_pass_original[i] = (LinePassFn)g_line_pass_hooks[i]->get_original();
        }
    }
    // the game's counter for hit IDs (sMediator::getCollisionUniqueID 0x494990) lives in .data, which a rewind leaves:
    // a re-simulated attack took the next ID instead of the one it had, and the machines' IDs went apart
    rollback::add_range("uCollisionMgr::mCurrentUniqueID", (void*)0x00E558D4, 4);
    return std::nullopt;
}
