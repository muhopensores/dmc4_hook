#include "CoopOnline.hpp"
#include "sdk/TestSwitch.hpp"
#include "sdk/HostRules.hpp"
#include "dev/netplay/SessionCheck.hpp"
#include "sdk/sDevil4Main.hpp"
#include "sdk/sCollision.hpp"
#include "sdk/sMediator.hpp"
#include "sdk/sUnit.hpp"
#include "sdk/uPlayer.hpp"
#include "sdk/Pad.hpp"
#include "sdk/MtRandom.hpp"

#include "dev/netplay/FramePacer.hpp"

#include "zpp_bits.h"
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/HeapSnapshot.hpp"
#include "dev/netplay/NetLink.hpp"
#include "dev/netplay/Lobby.hpp"
#include "dev/coop/CoopPvp.hpp"
#include "sdk/MissionMenu.hpp"
#include "mods/ArcadeMode.hpp"
#include "mods/AreaJump.hpp"
#include "mods/EnemySpawn.hpp"
#include "sdk/cUnit.hpp"
#include "sdk/aGame.hpp"
#include "sdk/FrameHooks.hpp"
#include "sdk/LocalWorld.hpp"
#include "dev/water/WaterWakes.hpp"
#include "sdk/PlayerTypes.hpp"
#include "dev/netplay/SessionSave.hpp"
#include "dev/netplay/SessionSettings.hpp"
#include "sdk/Rollback.hpp"
#include "sdk/LoadedFiles.hpp"
#include "sdk/NetInput.hpp"
#include "sdk/Players.hpp"
#include "sdk/sArea.hpp"
#include "sdk/Devil4.hpp"
#include "dev/netplay/AllocatorThings.hpp"
#include "GuiFunctions.hpp"
#include "gekkonet.h"
#include "utility/CommandLineArgs.hpp"
#include "dev/netplay/NetplayTestHarness.hpp"
#include "dev/coop/Coop.hpp"
#include "dev/coop/CoopPads.hpp"
#include "dev/coop/CoopContext.hpp"
#include "sdk/PresentationRng.hpp"
#include "sdk/sWorkRate.hpp"
#include "mods/WorkRate.hpp"
#include "mods/TrainerPause.hpp"
#include "Mods.hpp"
#include <map>
#include <string>
#include <unordered_set>
#include <unordered_map>
#include <algorithm>
#include <new>

static constexpr auto MAX_PLAYERS = 4;

// GekkoLib clamps the prediction window to DEFAULT_BUFF_SIZE / 2 (64) when a game session
// starts (game_session.cpp:36) but leaves the local delay alone. Both ceilings are set lower
// than GekkoLib would allow on purpose: one rollback state is ~4 MiB (BattleSnapshot.hpp) and
// the session stores prediction window + 2 of them (storage.cpp:11), so GekkoLib's own 64-frame
// ceiling would commit ~270 MiB up front in this 32-bit process; and delay + window would fill
// the 128-frame input ring (DEFAULT_BUFF_SIZE) exactly, leaving nothing for the live frame.
static constexpr uint8_t kMaxLocalDelay = 32;
static constexpr uint8_t kMaxPredictionWindow = 16;

static void fatal_msgbox(const char* text) {
    MessageBoxA(NULL, text, "DMC4", MB_ICONERROR);
    std::abort();
}

namespace spdlog {
    namespace {
    struct ScreenLog {
        std::string logstring;
        ImU32 color;
    };
    std::vector<ScreenLog> g_strings;
    std::mutex g_mutex;
    constexpr ImU32 kQuietColor = 0xFFF6FF00;
    constexpr ImU32 kDefaultColor = 0xFFEC4EFF;
    }

    void screen(std::string&& str, ImU32 col = kDefaultColor) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (col != kQuietColor) {
            netplay_test::log(str);
        }
        g_strings.emplace_back(ScreenLog{str, col});
    }

    void hehe_draw() {
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        ImVec2 pos = ImVec2(16.0f, 16.0f);
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& string : g_strings) {
            dl->AddText(g_framework->m_imfont_main, 28.0f, pos, string.color, string.logstring.c_str());
            pos.y += 32.0f;
#ifdef _DEBUG
            if(string.color != kQuietColor) {
                printf("screen: %s\n", string.logstring.c_str());
            }
#endif // _DEBUG

        }
    }

    void hehe_flush() {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_strings.clear();
    }
}

#pragma region simulation_state

// Simulation state carried across rollback frames (see the tick below).
struct SimCtx {
    uint64_t g_simTimeUs;         // part of the rollback snapshot
    bool     g_resimulating;      // current Advance is historical, not the final forward Advance
    bool     g_replaying_window;  // a load succeeded; every Advance needs deterministic timing

    // Online pacing (OnlineSession.cpp handle_frame_time): <= 1; stretched while this session
    // runs ahead of its slowest peer, so the faster machine lets the slower one catch up.
    float g_pace_scale = 1.0f;
};

// The one global MtRandom is shared by the simulated tick and by presentation code (sound,
// effects, render) that runs once per presented frame and is not part of the replay. Those draws
// do not affect the units immediately, but they shift mti, so the next tick on a re-run consumes
// a different part of the stream and AI diverges a few frames later. Keep the post-tick RNG and
// put it back at the start of every tick: only the simulated tick is allowed to advance the stream.
static netplay_snapshot::RngState g_tick_rng;
static bool g_tick_rng_pinned = false;
// no run_simulation_tick has consumed the stream since the pin was taken: the session's first
// save then records the pinned stream (the stage seed), not presentation's draws
static bool g_tick_rng_fresh = false;
// Set when an online session starts: its first save (frame 0, before any tick) puts the players in the same places on
// every machine first (coop::place_for_session).
static bool g_place_players = false;
// The game's frame-rate lock (sDevil4Main::mFPSlock +0x3C, the config's FrameRate: 60 or 120) is 60 on every machine while
// a session runs, this machine's own put back after: the simulation ticks 60 times a second, and a machine presenting at
// 120 ran its per-frame work (the tail) twice a tick and read its pad twice a tick (a press on the frame without a tick
// was lost), which another machine at 60 doesn't; its frame 0 also carried 120 in the timing the checksum covers.
static bool large_address_aware();   // the exe can have 4 GB (below)
static float g_own_fps_lock = 0.0f;
static bool g_fps_lock_held = false;
static void hold_fps_lock(bool on)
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

static void pin_tick_rng_from_live()
{
    const MtRandom* rng = mt_random_global();
    std::memcpy(g_tick_rng.mt, rng->mt, sizeof g_tick_rng.mt);
    g_tick_rng.mti = rng->mti;
    g_tick_rng_pinned = true;
    g_tick_rng_fresh = true;
}

static void restore_tick_rng()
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
static void clear_tick_rng_pin()
{
    g_tick_rng_pinned = false;
    g_tick_rng_fresh = false;
}

// Set while the presented frame ran a forward simulation tick. The detour jumps into the native
// tail only then: tail(N) belongs to tick(N) one-to-one, and a presented frame that stalls on
// peer input - or waits for the connect handshake before the first advance - must not advance
// the tail state, or two machines whose presented-frame counts drift apart diverge (see the
// note above run_tail_simulation). Zero-tick frames run only the presentation systems there.
static bool g_native_tail_due = false;
static bool g_tick_probe_enabled = false;  // debug: run two ticks from one state (perturbs the run)

static void note_saved_state(int frame, uint32_t checksum, const unsigned char* bytes, uint32_t len);
static void resync_note_save(const GekkoGameEvent* event, const unsigned char* bytes, uint32_t len);
static void probe_tick_determinism(sDevil4Main* main, const netplay_snapshot::BattleSnapshot& state, SimCtx& ctx);
static void verify_restore_roundtrip(sDevil4Main* main, const unsigned char* loaded, uint32_t loaded_len, uint64_t sim_time);
static void reset_desync_diff();

// Rollback restores the game's heap pages (HeapSnapshot.hpp) while that snapshot runs; otherwise
// BattleSnapshot's field restore. The packed BattleSnapshot is the checksum the machines compare either way.
static bool g_heap_restore = true;
static bool g_heap_resource = false;   // also roll back the Resource / Sound heaps (other threads use them)
static bool g_heap_sound = false;
static bool heap_restoring()
{
    return g_heap_restore && heap_snapshot::active();
}
static void sound_after_rewind();   // below, with the sound hooks
// The latest checksummed save of each recent frame: what a resync compares and sends, and the desync dumps' first frames
static std::map<int, std::vector<uint8_t>> g_latest_saves;
constexpr int kLatestSavesKept = 64;   // > kResyncKeep and the dumps' 41 frames
// diagnostics (DMC4_RNG_WATCH): the code that drew from the game's random stream in each tick (a write watch on its index)
static bool g_rng_watch = false;
static bool g_speed_watch = false;   // DMC4_WATCH_SPEED: the watch is on sDevil4Main::mGlobalSpeed
static bool g_watch_values = false;  // DMC4_WATCH_PERM: the watched word's value goes with each writer
static int g_tick_frame = -1;   // the frame run_simulation_tick is simulating (an advance event's), -1 = none
static bool g_in_sim_tick = false;   // inside run_simulation_tick
static bool g_rules_fixed = false;   // the lobby: a run played together (or a session) is going
static uintptr_t g_watched_water = 0;   // DMC4_TRACE_UNIT_ALLOCS: the last water watch_water saw, and its state
static char g_water_state[200] = {};
static int g_test_leave_at = 0, g_test_quit_at = 0;   // DMC4_TEST_LEAVE / DMC4_TEST_QUIT (test_leave_tick)
static bool g_test_leave_due = false;
static int g_test_restart_at = 0;                     // DMC4_TEST_RESTART (test_leave_tick)
static bool g_test_restart_due = false;
// A guest whose host is gone leaves (session, lobby, the host's rules) and goes back to the Mission Menu; so does a
// machine that leaves a running session. g_host_gone: set by the session's disconnect event for player 1 or the lobby
// losing the host (OnlineComponent::check_host_gone acts on it, outside the tick).
// g_to_mission_menu: taken by CoopOnline::on_frame as soon as a stage is running (back_to_mission_menu).
static bool g_host_gone = false;
static bool g_to_mission_menu = false;
static uint32_t g_effect_gen_calls = 0;   // effect generator inits so far in this tick (pres_enter_effect_gen)
static int g_local_control = -1; // the control this machine plays in an online session
// The game's one random stream within an online session's tick (DMC4_NO_RESEED turns this off). Everything a tick runs
// draws from it: players, enemies, shells, camera shakes, effects. A draw made on one machine only (code whose path reads
// something the machines don't share) shifted every later draw of that tick and of the ticks after, and the enemies went
// apart a few frames later; a resync copied the stream back and the next stray draw split it again. So the stream is
// reseeded from the run's salt, the frame, the step and the line before each step of the tick and before each move line's
// pass (sUnit::move 0x8DC290, the second pass 0x8DC3D0, the after pass 0x8DC480: each runs its whole line, its jobs
// included, before it returns): a stray draw shifts at most the rest of its own line's pass. What the stream holds after a
// tick carries nothing into the next one, which reseeds first, so the checksum leaves it out (save_game).
static bool g_reseed = false;           // run_simulation_tick of an online session, on g_reseed_thread
static DWORD g_reseed_thread = 0;       // the thread running the ticks
static uint32_t g_rng_salt = 0;         // the run's, the same on every machine: from the host's start (do_start), 0 without
static uint32_t g_reseeds = 0;          // diagnostics: reseeds so far
static bool reseeding();                // a session whose ticks reseed (below, with g_mode)

static uint32_t mix32(uint32_t h)
{
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    h *= 0x846CA68Bu;
    h ^= h >> 16;
    return h;
}

// step: 1-3 the line passes (with the line), 10 and up the tick's other steps
static void reseed_stream(uint32_t step, uint32_t line)
{
    uint32_t h = mix32(g_rng_salt ^ 0x9E3779B9u);
    h = mix32(h ^ (uint32_t)g_tick_frame);
    h = mix32(h ^ (step << 8 | line));
    mt_random_init(h, mt_random_global());
    ++g_reseeds;
}

static void reseed_step(uint32_t step)
{
    if (g_reseed) {
        reseed_stream(step, 0);
    }
}

// Test switch DMC4_TEST_STRAY_DRAW=<control>:<line>[:<every>]: the machine playing <control> draws twice from the stream
// after line <line>'s first pass every <every> frames (default 30), re-simulated ticks too: a draw of this machine's own.
static int g_stray_control = -1, g_stray_line = -1, g_stray_every = 30;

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
    if (Pass == 0 && tick_thread && line == g_stray_line && g_local_control == g_stray_control && g_tick_frame >= 0 &&
        g_tick_frame % g_stray_every == 0) {
        mt_random_next_table(mt_random_global());
        mt_random_next_table(mt_random_global());
    }
}
static uint32_t unit_tag(uintptr_t unit);
static bool local_pause_wanted();
static bool fixed_timing_wanted();
static bool g_online_split = false;   // online: both players' views on each screen (the local split), else only this machine's
static bool g_online_split_test = false;   // test switch DMC4_NET_SPLIT: split screen for this run, never saved
static DWORD g_pres_thread = 0;   // the thread running the ticks; on any other the thunks only pass through
static double g_cost_wait_ms = 0.0, g_cost_loop_ms = 0.0;   // diagnostics: the pacer's waits, the whole move loop (the cost line)
static double qpc_ms(int64_t a, int64_t b)
{
    static const double per_ms = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return (double)f.QuadPart / 1000.0;
    }();
    return (double)(b - a) / per_ms;
}
static bool g_tick_paused = false;   // a player's input asks for a pause this tick (kInputPause)
static uint8_t g_tick_rules = 0;     // the host rules version player 1's input names this tick (host_rules)
// From a stage's start to its session's first tick, the units the machines sync stay put (hold_synced_lines): the
// stage starts within a plain tick, each machine's own, and a unit moved before the session started it apart (player 1
// in an air attack on one machine only). Earlier than the stage start the old room's units still have to be deleted,
// which happens in their own lines' passes: held from the room's end, a room change never reached its stage start.
static bool g_lines_held = false;
static constexpr int kHeldLines[] = {13, 14, 15, 16, 18, 23};   // players, Nero's stand, enemies, parts, shells, cameras
static uint32_t g_held_bits[sizeof kHeldLines / sizeof kHeldLines[0]] = {};
static void hold_synced_lines(bool on)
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
static bool g_pause_from_inputs = false;   // a session runs: the game's pause check is skipped (pause_check_detour)
static bool g_menu_paused = false;
static uint32_t g_tick_pausers = 0;   // the players whose input asks for the pause, as the newest forward tick had them
static bool g_user_pad_saved = false;
static uint8_t g_user_pad_words[8];   // sDevil4Pad +0x9D0..+0x9D7 before the session pinned the user pad
// The game speed (sWorkRate::global_speed) as the simulation left it: each online tick starts from it, so a write from
// outside the ticks (a mod, the trainer) never reaches the simulation, and a paused tick runs at 0 without losing it.
static float g_sim_speed = 1.0f;
static bool g_sim_speed_known = false;
static uint32_t g_tick_serial = 0;   // run_simulation_tick calls so far (diagnostics: which pass a log line is from)
static uint32_t g_tick_input_hash = 0, g_tick_pad_hash[2] = {}, g_tick_raw_hash[2] = {};   // what the tick ran on
static std::vector<uint32_t> g_rng_eips;
static std::map<int, std::vector<uint32_t>> g_rng_by_frame;
static std::vector<std::string> g_rng_stacks;                    // the stacks of draws from DMC4_RNG_STACK's caller
static std::map<int, std::vector<std::string>> g_rng_stacks_by_frame;
static void arm_rng_watch();
static Coop* get_coop_mod();
// diagnostics (DMC4_UNIT_HASH): every unit's bytes hashed in 256-byte chunks at each save, written out at the first desync
// (netdump/units_<pid>_f<n>.bin: per unit its move line and place in it, vtable, bytes, then its chunk hashes, words that
// point into a heap hashed as 0: the two processes' heaps lie at other addresses), to find the first unit that differs
static std::map<int, std::vector<uint32_t>> g_unit_hashes;
static std::vector<uint8_t> g_committed(0x10000);
static void hash_units(std::vector<uint32_t>& out)
{
    out.clear();
    sUnit* su = (sUnit*)*(uintptr_t*)0x00E552CC;
    if (!su) {
        return;
    }
    // words that point at committed memory (outside the exe) are left out of the hashes: the processes' allocations lie
    // elsewhere (committed: 64 KiB granules, also written out with the dumps)
    std::vector<uint8_t>& committed = g_committed;
    std::fill(committed.begin(), committed.end(), 0);
    for (uintptr_t a = 0x10000; a < 0xFFFF0000u;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((void*)a, &mbi, sizeof mbi)) {
            break;
        }
        const uintptr_t end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT) {
            for (uintptr_t g = (uintptr_t)mbi.BaseAddress >> 16; g <= ((end - 1) >> 16) && g < 0x10000; ++g) {
                committed[g] = 1;
            }
        }
        if (end <= a) {
            break;
        }
        a = end;
    }
    const auto pointer = [&](uint32_t v) { return (v < 0x00400000u || v >= 0x01000000u) && committed[v >> 16]; };
    for (int line = 0; line < 32; ++line) {
        if (line == local_world::kLine) {
            continue;
        }
        int guard = 0;
        for (uintptr_t u = (uintptr_t)su->mMoveLine[line].mTop; u && guard < 4096; u = *(uintptr_t*)(u + 8), ++guard) {
            uintptr_t block = 0;
            uint32_t bytes = 0;
            if (!heap_snapshot::locate(u, block, bytes) || block != u || bytes > 0x100000) {
                continue;
            }
            bytes &= ~3u;
            out.push_back((uint32_t)(line << 16 | guard));
            out.push_back(*(const uint32_t*)u);
            out.push_back(bytes);
            static const char* raw_lines = test_switch("DMC4_UNIT_RAW");   // "13,15": those lines' words themselves
            char tag[8];
            snprintf(tag, sizeof tag, ",%d,", line);
            static std::string raw_list = raw_lines ? std::string(",") + raw_lines + "," : std::string();
            const bool raw_all = raw_list == ",all," && *(const uint32_t*)u != 0x00BC86E0;   // effects (uDevil4Effect) left out
            if (raw_all || (!raw_list.empty() && raw_list.find(tag) != std::string::npos)) {
                out.back() |= 0x80000000u;
                const uint32_t* w = (const uint32_t*)u;
                for (uint32_t k = 0; k < bytes / 4; ++k) {
                    out.push_back(w[k]);   // raw: players_cmp.py leaves out words that point at memory on both machines
                }
                continue;
            }
            for (uint32_t o = 0; o < bytes; o += 256) {
                uint32_t h = 2166136261u;
                const uint32_t* w = (const uint32_t*)(u + o);
                const uint32_t n = (bytes - o < 256 ? bytes - o : 256) / 4;
                for (uint32_t k = 0; k < n; ++k) {
                    const uint32_t v = pointer(w[k]) ? 0u : w[k];
                    h = (h ^ v) * 16777619u;
                }
                out.push_back(h);
            }
        }
    }
}

// Diagnostics: this machine's latest saves of frames [frame - 40, frame] as netdump/last_<pid>_f<n>.bin, once per session.
static void flush_latest_saves(int frame)
{
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    CreateDirectoryA("netdump", NULL);
    for (const auto& [f, units] : g_unit_hashes) {
        if (f > frame) {
            continue;
        }
        char name[MAX_PATH];
        sprintf_s(name, "netdump/units_%lu_f%d.bin", GetCurrentProcessId(), f);
        if (FILE* out = std::fopen(name, "wb")) {
            std::fwrite(units.data(), 4, units.size(), out);
            std::fclose(out);
        }
    }
    for (const auto& [f, bytes] : g_latest_saves) {
        if (f < frame - 40 || f > frame) {
            continue;
        }
        char name[MAX_PATH];
        sprintf_s(name, "netdump/last_%lu_f%d.bin", GetCurrentProcessId(), f);
        if (FILE* out = std::fopen(name, "wb")) {
            std::fwrite(bytes.data(), 1, bytes.size(), out);
            std::fclose(out);
        }
        if (f == frame && !g_unit_hashes.empty()) {
            sprintf_s(name, "netdump/committed_%lu.bin", GetCurrentProcessId());
            if (FILE* out = std::fopen(name, "wb")) {
                std::fwrite(g_committed.data(), 1, g_committed.size(), out);
                std::fclose(out);
            }
        }
        const auto draws = g_rng_by_frame.find(f);
        if (draws != g_rng_by_frame.end()) {
            sprintf_s(name, "netdump/rng_%lu_f%d.txt", GetCurrentProcessId(), f);
            if (FILE* out = std::fopen(name, "w")) {
                std::fprintf(out, "dll %08X%c", (unsigned)(uintptr_t)GetModuleHandleA("dinput8.dll"), 10);
                for (const std::string& line : g_rng_stacks_by_frame[f]) {
                    std::fprintf(out, "stack%s%c", line.c_str(), 10);
                }
                for (uint32_t eip : draws->second) {
                    std::fprintf(out, "%08X\n", eip);
                }
                std::fclose(out);
            }
        }
    }
}
static void probe_log(const char* text);   // the probe's log, or netplay_online_<pid>.log in a session

// Simulation state carried across rollback frames: GekkoNet issues a save event every
// checkpoint frame and a load event when it rolls back, and this owns the one snapshot
// the session keeps alive.
struct Devil4State {
    netplay_snapshot::BattleSnapshot snapshot{};

    // diagnostics: every save event's whole time (the state packs, the copies, the heap save), for the cost line
    static inline double s_save_event_ms = 0.0;
    static inline uint32_t s_save_events = 0;

    bool save_game(sDevil4Main* main, GekkoGameEvent* event, SimCtx& ctx) {
        struct Timed {
            LARGE_INTEGER t0;
            Timed() { QueryPerformanceCounter(&t0); }
            ~Timed()
            {
                LARGE_INTEGER t1;
                QueryPerformanceCounter(&t1);
                s_save_event_ms += qpc_ms(t0.QuadPart, t1.QuadPart);
                ++s_save_events;
            }
        } timed;
        
        const char* reason = nullptr;
        if (!main || !event || event->type != GekkoSaveEvent) {
            spdlog::error("netplay: save_game called with the wrong event type");
            return false;
        }
        // The session's first save runs before any tick: capture the pinned stream - the stage
        // seed - instead of whatever presentation drew while the two machines waited for the
        // handshake, or each side would pin a different stream and diverge from frame 0.
        if (g_tick_rng_fresh) {
            restore_tick_rng();
        }
        if (g_place_players && event->data.save.frame == 0) {
            if (reseeding()) {
                char text[120];
                snprintf(text, sizeof text, "rng: reseeded at each step and line of a tick (salt %08X)", g_rng_salt);
                probe_log(text);
            }
            g_place_players = false;
            hold_fps_lock(true);
            session_save::sync_mediator();
            coop::place_for_session();
        }
        arm_rng_watch();
        static const bool shake_log = test_switch("DMC4_SHAKE_LOG") != nullptr;
        if (shake_log) {
            // with sStylishCount's gauge +0x18C, rank +0x20 and its repetition guard's timers (+0x2C, 30 x 12 bytes)
            char text[900];
            const uintptr_t sc = *(const uintptr_t*)0x00E558CC;
            int at = snprintf(text, sizeof text, "save f%d pass %u mti %d input %08X pads %08X %08X raw %08X %08X gauge %.3f rank %d guard",
                (int)event->data.save.frame, g_tick_serial, (int)mt_random_mti(), g_tick_input_hash, g_tick_pad_hash[0], g_tick_pad_hash[1],
                g_tick_raw_hash[0], g_tick_raw_hash[1], sc ? *(const float*)(sc + 0x18C) : 0.0f, sc ? *(const int*)(sc + 0x20) : -1);
            for (int k = 0; sc && k < 30 && at < (int)sizeof text - 12; ++k) {
                if (*(const uint32_t*)(sc + 0x24 + 12 * k)) {
                    const uintptr_t key = *(const uintptr_t*)(sc + 0x28 + 12 * k);
                    uintptr_t block = 0;
                    uint32_t bytes = 0;
                    const char* heap = heap_snapshot::locate(key, block, bytes);
                    at += snprintf(text + at, sizeof text - at, " %d:%u/%.1f/%c+%X/%X", k, *(const uint32_t*)(sc + 0x24 + 12 * k),
                        *(const float*)(sc + 0x2C + 12 * k), heap ? heap[0] : '-', (unsigned)(block ? key - block : key), bytes);
                }
            }
            probe_log(text);
            {
                // the enemies' (move line 18) action words: +0x17C (action / phase) and +0x2A8
                char e[2400];
                int m = snprintf(e, sizeof e, "ems f%d", (int)event->data.save.frame);
                const sUnit* su = (const sUnit*)*(const uintptr_t*)0x00E552CC;
                int guard = 0;
                for (uintptr_t u = su ? (uintptr_t)su->mMoveLine[18].mTop : 0; u && guard < 64 && m < (int)sizeof e - 40; u = *(const uintptr_t*)(u + 8), ++guard)
                    m += snprintf(e + m, sizeof e - m, " %X:%08X/%X", *(const uint32_t*)u & 0xFFFF, *(const uint32_t*)(u + 0x17C), *(const uint32_t*)(u + 0x2A8));
                probe_log(e);
                // the enemies (move lines 15 and 16): position and the player Coop has each after
                m = snprintf(e, sizeof e, "e15 f%d", (int)event->data.save.frame);
                for (int line : {15, 16}) {
                    guard = 0;
                    for (uintptr_t u = su ? (uintptr_t)su->mMoveLine[line].mTop : 0; u && guard < 32 && m < (int)sizeof e - 60; u = *(const uintptr_t*)(u + 8), ++guard)
                        m += snprintf(e + m, sizeof e - m, " %d.%X:%.0f %.0f %.0f/p%d", line, *(const uint32_t*)u & 0xFFFF, *(const float*)(u + 0x30),
                            *(const float*)(u + 0x34), *(const float*)(u + 0x38), coop_context::aggro_slot(u) + 1);
                }
                for (int i = 0; i < 2 && m < (int)sizeof e - 40; ++i) {
                    const uintptr_t pl = player_info::player(i);
                    if (pl) m += snprintf(e + m, sizeof e - m, " pl%d %.0f %.0f %.0f", i + 1, *(const float*)(pl + 0x30), *(const float*)(pl + 0x34), *(const float*)(pl + 0x38));
                }
                probe_log(e);
                // the first uEm032's joint block word by word (DMC4_EMJ_RAW)
                static const bool emj_raw = test_switch("DMC4_EMJ_RAW") != nullptr;
                for (uintptr_t u = (emj_raw && su) ? (uintptr_t)su->mMoveLine[18].mTop : 0; u; u = *(const uintptr_t*)(u + 8)) {
                    if (*(const uint32_t*)u != 0x00BD7C30) continue;
                    const uintptr_t joints = *(const uintptr_t*)(u + 0x2E4);
                    uintptr_t jb = 0;
                    uint32_t jn = 0;
                    if (!joints || !heap_snapshot::locate(joints, jb, jn) || !jb) break;
                    size_t len = jb + jn - joints;
                    if (len > 0x1000) len = 0x1000;
                    static char wide[0x1000 / 4 * 9 + 64];
                    int w = snprintf(wide, sizeof wide, "emj f%d", (int)event->data.save.frame);
                    for (size_t o = 0; o + 4 <= len && w < (int)sizeof wide - 10; o += 4)
                        w += snprintf(wide + w, sizeof wide - w, " %08X", *(const uint32_t*)(joints + o));
                    probe_log(wide);
                    break;
                }
                // uEm032 (vtable 0xBD7C30): the parent matrix it rides (getOyaPos 0x713B00: +0x20A4 == 1 -> +0x2068 matrix)
                m = snprintf(e, sizeof e, "em32 f%d", (int)event->data.save.frame);
                guard = 0;
                for (uintptr_t u = su ? (uintptr_t)su->mMoveLine[18].mTop : 0; u && guard < 64 && m < (int)sizeof e - 120; u = *(const uintptr_t*)(u + 8), ++guard) {
                    if (*(const uint32_t*)u != 0x00BD7C30) continue;
                    const uintptr_t mat = *(const uintptr_t*)(u + 0x2068);
                    uintptr_t block = 0;
                    uint32_t bytes = 0;
                    const char* heap = mat ? heap_snapshot::locate(mat, block, bytes) : nullptr;
                    m += snprintf(e + m, sizeof e - m, " #%d flag %d mat %s %08X+%X tag %X (%.3f %.3f %.3f) pos %.3f %.3f %.3f", guard,
                        *(const uint8_t*)(u + 0x20A4), heap ? heap : "-", block ? *(const uint32_t*)block : 0u, (unsigned)(block ? mat - block : 0),
                        block ? unit_tag(block) : 0u, mat ? ((const float*)mat)[12] : 0.f, mat ? ((const float*)mat)[13] : 0.f,
                        mat ? ((const float*)mat)[14] : 0.f, *(const float*)(u + 0x30), *(const float*)(u + 0x34), *(const float*)(u + 0x38));
                    const uintptr_t joints = *(const uintptr_t*)(u + 0x2E4);
                    uintptr_t jb = 0;
                    uint32_t jn = 0;
                    const char* jheap = joints ? heap_snapshot::locate(joints, jb, jn) : nullptr;
                    m += snprintf(e + m, sizeof e - m, " joints %s+%X/%X", jheap ? jheap : "-", (unsigned)(jb ? joints - jb : 0), jn);
                    m += snprintf(e + m, sizeof e - m, " spheres %d s0 %.3f %.3f %.3f j0 %.3f %.3f %.3f", *(const int*)(u + 0xEF0),
                        *(const float*)(u + 0xF00), *(const float*)(u + 0xF04), *(const float*)(u + 0xF08),
                        joints ? *(const float*)(joints + 0x80) : 0.f, joints ? *(const float*)(joints + 0x84) : 0.f, joints ? *(const float*)(joints + 0x88) : 0.f);
                }
                probe_log(e);
            }
            {
                // each player's camera angle (uPlayer +0x16F8, from his camera's eye and target) and the camera's eye
                char t[600];
                int n = snprintf(t, sizeof t, "cams f%d", (int)event->data.save.frame);
                Coop* coop = get_coop_mod();
                for (int i = 0; i < 2; ++i) {
                    const uintptr_t pl = player_info::player(i);
                    const uintptr_t cam = i == 0 || !(coop && coop->mod_enabled)
                        ? *(const uintptr_t*)(*(const uintptr_t*)0x00E558B8 + 0xD0) : (uintptr_t)coop::players[i].cam;
                    n += snprintf(t + n, sizeof t - n, " p%d %.5f eye %.3f %.3f %.3f perm %02X %02X", i + 1,
                        pl ? *(const float*)(pl + 0x16F8) : 0.0f, cam ? *(const float*)(cam + 0x30) : 0.0f,
                        cam ? *(const float*)(cam + 0x34) : 0.0f, cam ? *(const float*)(cam + 0x38) : 0.0f,
                        pl ? *(const uint8_t*)(pl + 0x1E14) : 0, pl ? *(const uint8_t*)(pl + 0x3148) : 0);
                }
                {
                    // the frustum the tick tested against (sCamera +0x60, viewport 0, written by the previous tail) and
                    // whether viewport 0's camera is player 1's
                    const uintptr_t sc = *(const uintptr_t*)0x00E552D4;
                    if (sc) {
                        n += snprintf(t + n, sizeof t - n, " frus");
                        for (int k = 0; k < 24 && n < (int)sizeof t - 12; k += 4)
                            n += snprintf(t + n, sizeof t - n, " %.4f", *(const float*)(sc + 0x60 + 4 * (k + 3)));
                    }
                }
                probe_log(t);
                {
                    // the players' lock-on targets (uPlayer +0x2000 -> its actor +0x8) and player 2's cached values
                    int q = snprintf(t, sizeof t, "lock f%d", (int)event->data.save.frame);
                    for (int i = 0; i < 2; ++i) {
                        const uintptr_t pl = player_info::player(i);
                        const uintptr_t tg = pl ? *(const uintptr_t*)(pl + 0x2000) : 0;
                        q += snprintf(t + q, sizeof t - q, " p%d %X", i + 1, tg ? unit_tag(*(const uintptr_t*)(tg + 8)) : 0u);
                    }
                    uintptr_t actors[24];
                    float lengths[24];
                    uint8_t ins[24], cams[24];
                    const int ne = coop_context::lock_entries(1, actors, lengths, ins, cams, 24);
                    for (int k = 0; k < ne && q < (int)sizeof t - 40; ++k)
                        q += snprintf(t + q, sizeof t - q, " %X:%X:%.2f/%d%d", unit_tag(actors[k]), actors[k] ? *(const uint32_t*)actors[k] & 0xFFFF : 0u, lengths[k], ins[k], cams[k]);
                    probe_log(t);
                }
                // player 2's camera unit and its cCameraPlayer (+0x498) word by word (DMC4_CAM_RAW): the first field that drifts
                static const bool cam_raw = test_switch("DMC4_CAM_RAW") != nullptr;
                if (cam_raw && coop && coop->mod_enabled && coop::players[1].cam) {
                    const uintptr_t cam = (uintptr_t)coop::players[1].cam;
                    const auto dump = [&](uintptr_t obj, const char* tag) {
                        uintptr_t block = 0;
                        uint32_t bytes = 0;
                        if (!obj || !heap_snapshot::locate(obj, block, bytes) || !block) return;
                        size_t len = block + bytes - obj;
                        if (len > 0x1000) len = 0x1000;
                        static char wide[0x1000 / 4 * 9 + 64];
                        int w = snprintf(wide, sizeof wide, "%s f%d", tag, (int)event->data.save.frame);
                        for (size_t o = 0; o + 4 <= len && w < (int)sizeof wide - 10; o += 4)
                            w += snprintf(wide + w, sizeof wide - w, " %08X", *(const uint32_t*)(obj + o));
                        probe_log(wide);
                    };
                    dump(cam, "camr");
                    dump(*(const uintptr_t*)(cam + 0x498), "cpr");
                }
                // each player's two cancel-script managers (cCharTblMgr +0x1DD4 / +0x1DF8): the script's first 64 bytes hashed,
                // the read position, done, the contact data
                for (int i = 0; i < 2; ++i) {
                    const uintptr_t pl = player_info::player(i);
                    if (!pl) continue;
                    int k = snprintf(t, sizeof t, "ctn f%d p%d", (int)event->data.save.frame, i + 1);
                    for (uintptr_t mgr : {pl + 0x1DD4, pl + 0x1DF8}) {
                        const uint8_t* top = *(const uint8_t* const*)(mgr + 0xC);
                        const uint8_t* cur = *(const uint8_t* const*)(mgr + 0x10);
                        uint32_t h = 2166136261u;
                        for (int b = 0; top && b < 64; ++b) h = (h ^ top[b]) * 16777619u;
                        k += snprintf(t + k, sizeof t - k, " | %08X +%X done %d contact", top ? h : 0u,
                            (unsigned)(top && cur ? cur - top : 0), *(const uint8_t*)(mgr + 0x14));
                        for (int b = 0x15; b < 0x24 && k < (int)sizeof t - 4; ++b) {
                            k += snprintf(t + k, sizeof t - k, " %02X", *(const uint8_t*)(mgr + b));
                        }
                        {
                            uintptr_t block = 0;
                            uint32_t bytes = 0;
                            const char* heap = top ? heap_snapshot::locate((uintptr_t)top, block, bytes) : nullptr;
                            static const uintptr_t dll = (uintptr_t)GetModuleHandleA("dinput8.dll");
                            const bool in_dll = (uintptr_t)top >= dll && (uintptr_t)top < dll + 0x1500000;
                            k += snprintf(t + k, sizeof t - k, " in %s+%X/%X", in_dll ? "dll" : heap ? heap : "-",
                                (unsigned)(in_dll ? (uintptr_t)top - dll : block ? (uintptr_t)top - block : 0), bytes);
                        }
                        k += snprintf(t + k, sizeof t - k, " bytes");
                        for (int b = 0; top && b < 32 && k < (int)sizeof t - 4; ++b) {
                            k += snprintf(t + k, sizeof t - k, "%02X", top[b]);
                        }
                    }
                    probe_log(t);
                }
            }
            {
                // every mod's rewound state (sdk/Rollback), hashed with heap pointers left out
                static std::vector<std::pair<const char*, uint32_t>> hashes;
                uintptr_t lo = 0, hi = 0;
                heap_snapshot::heap_span(lo, hi);
                rollback::entry_hashes(hashes, lo, hi);
                std::string t = "mods f" + std::to_string((int)event->data.save.frame);
                char h[16];
                for (const auto& [name, hash] : hashes) {
                    snprintf(h, sizeof h, "%08X", hash);
                    t += std::string(" [") + name + "]" + h;
                }
                probe_log(t.c_str());
            }
            // the em030 shells (vtable 0xBD7458): state +0x1878, sub-state +0x14, position, time step +0x10, hit flags
            sUnit* su = (sUnit*)*(uintptr_t*)0x00E552CC;
            for (int line = 0; su && line < 32; ++line) {
                int guard = 0;
                for (uintptr_t u = (uintptr_t)su->mMoveLine[line].mTop; u && guard < 4096; u = *(uintptr_t*)(u + 8), ++guard) {
                    if (*(const uint32_t*)u == 0x00BD75E8u) {
                        // uEm030Spada: its effect flag +0x1A4C, its effect +0x1A1C (unit state bits), time step
                        const uintptr_t e = *(const uintptr_t*)(u + 0x1A1C);
                        char t[160];
                        snprintf(t, sizeof t, "spada f%d L%d#%d flag %d effect %d state %d dt %.4f", (int)event->data.save.frame,
                            line, guard, *(const uint8_t*)(u + 0x1A4C), e ? 1 : 0, e ? (int)(*(const uint32_t*)(e + 4) & 7) : -1,
                            *(const float*)(u + 0x10));
                        probe_log(t);
                    }
                    if (*(const uint32_t*)u != 0x00BD7458u) continue;
                    char t[200];
                    snprintf(t, sizeof t, "shell f%d L%d#%d state %d/%d pos %.3f %.3f %.3f dt %.4f flags %d %d", (int)event->data.save.frame,
                        line, guard, *(const int*)(u + 0x1878), *(const uint8_t*)(u + 0x14), *(const float*)(u + 0x30),
                        *(const float*)(u + 0x34), *(const float*)(u + 0x38), *(const float*)(u + 0x10), *(const uint8_t*)(u + 6285),
                        *(const uint8_t*)(u + 6286));
                    probe_log(t);
                }
            }
        }
        static const bool unit_hash = test_switch("DMC4_UNIT_HASH") != nullptr;
        static const int unit_upto = test_switch("DMC4_UNIT_UPTO") ? std::atoi(test_switch("DMC4_UNIT_UPTO")) : 1 << 30;
        if (unit_hash && (int)event->data.save.frame <= unit_upto) {
            const int f = (int)event->data.save.frame;
            hash_units(g_unit_hashes[f]);
            static const int keep = test_switch("DMC4_UNIT_KEEP") ? std::atoi(test_switch("DMC4_UNIT_KEEP")) : 300;
            while (!g_unit_hashes.empty() && g_unit_hashes.begin()->first < f - keep) {
                g_unit_hashes.erase(g_unit_hashes.begin());
            }
        }
        if (g_rng_watch) {
            const int f = (int)event->data.save.frame;
            g_rng_by_frame[f] = g_rng_eips;
            g_rng_stacks_by_frame[f] = g_rng_stacks;
            while (!g_rng_by_frame.empty() && g_rng_by_frame.begin()->first < f - 400) {
                g_rng_by_frame.erase(g_rng_by_frame.begin());
            }
            while (!g_rng_stacks_by_frame.empty() && g_rng_stacks_by_frame.begin()->first < f - 400) {
                g_rng_stacks_by_frame.erase(g_rng_stacks_by_frame.begin());
            }
        }
        if (!netplay_snapshot::capture_battle(main, ctx.g_simTimeUs, snapshot, reason)) {
            spdlog::screen(fmt::format("netplay capture failed: {}", reason), 0xFF4C4CFF);
            return false;
        }
        pin_tick_rng_from_live();
        unsigned char* buffer   = event->data.save.state;
        const uint32_t capacity = netplay_snapshot::state_bytes(); // allocated bytes, not the entry's length
        uint32_t written        = 0;
        if (!netplay_snapshot::pack_into(buffer, capacity, written, snapshot, reason)) {
            spdlog::screen(fmt::format("netplay pack failed: {} (stopped at {} of capacity {}, {}p {}e)", reason, written, capacity,
                               snapshot.player_count, snapshot.enemy_count),
                0xFF4C4CFF);
            return false;
        }
        *event->data.save.state_len = written;
        resync_note_save(event, buffer, written);
        // Root cursors are real simulation state and remain checksummed. Only the lock-on copies of
        // another unit's position/HP are excluded; those are rebound and re-derived on restore.
        static unsigned char crc_bytes[netplay_snapshot::kWireScratchBytes];
        uint32_t crc_len = 0;
        for (uint32_t i = 0; i < snapshot.enemy_count; ++i) {
            netplay_snapshot::scrub_scratch_gate(snapshot.enemies[i].gate);
        }
        netplay_snapshot::scrub_scratch_camera(snapshot.camera);
        netplay_snapshot::scrub_desync_noise(snapshot);
        if (reseeding()) {
            snapshot.rng = netplay_snapshot::RngState{};   // every tick reseeds it first: what it holds now carries nothing on
        }
        if (shake_log && snapshot.enemy_count && event->data.save.frame < 3) {
            char t[200];
            uint32_t b[3];
            std::memcpy(b, &snapshot.enemies[0].velocity, 12);
            snprintf(t, sizeof t, "scrubbed f%d enemies %u e0 velocity %08X %08X %08X", (int)event->data.save.frame, snapshot.enemy_count, b[0], b[1], b[2]);
            probe_log(t);
        }
        if (netplay_snapshot::pack_into(crc_bytes, capacity, crc_len, snapshot, reason)) {
            *event->data.save.checksum = netplay_snapshot::checksum_of(crc_bytes, crc_len);
            // the diagnostic diffs whatever produced the checksum, so it must hold the same bytes
            note_saved_state((int)event->data.save.frame, *event->data.save.checksum, crc_bytes, crc_len);
            {
                // this machine's latest save of each recent frame (the confirmed one once rollbacks passed it): the
                // resync's, and written out at the first desync (flush_latest_saves) to diff against the peer's
                const int f = (int)event->data.save.frame;
                g_latest_saves[f].assign(crc_bytes, crc_bytes + crc_len);
                while (!g_latest_saves.empty() && g_latest_saves.begin()->first < f - kLatestSavesKept) {
                    g_latest_saves.erase(g_latest_saves.begin());
                }
            }
            return save_pages(event);
        }
        *event->data.save.checksum = netplay_snapshot::checksum_of(buffer, written);
        note_saved_state((int)event->data.save.frame, *event->data.save.checksum, buffer, written);
        return save_pages(event);
    }

    static bool save_pages(GekkoGameEvent* event) {
        if (!heap_restoring() || heap_snapshot::save((int)event->data.save.frame)) {
            return true;
        }
        const char* why = heap_snapshot::stats().last_error;
        static int told = 0;
        if (told++ < 5) {
            char text[200];
            snprintf(text, sizeof text, "heap save failed at f%d: %s%s", (int)event->data.save.frame, why,
                large_address_aware() ? "" : " (this exe has 2 GB of memory: play with DevilMayCry4_DX9_laa.exe)");
            probe_log(text);
        }
        spdlog::screen(fmt::format("netplay heap save failed at f{}: {}{}", event->data.save.frame, why,
            large_address_aware() ? "" : _(" - this game exe has only 2 GB of memory: play with DevilMayCry4_DX9_laa.exe")),
            0xFF4C4CFF);
        return false;
    }

    bool load_game(sDevil4Main* main, GekkoGameEvent* event, SimCtx& ctx) {

        const char* reason = nullptr;
        if (!main || !event || event->type != GekkoLoadEvent) {
            spdlog::error("netplay: load_game called with the wrong event type");
            return false;
        }
        if (!netplay_snapshot::unpack_from(event->data.load.state, event->data.load.state_len, snapshot, reason)) {
            spdlog::screen(fmt::format("netplay unpack failed: {}", reason), 0xFF4C4CFF);
            return false;
        }
        if (heap_restoring()) {
            if (!heap_snapshot::load((int)event->data.load.frame)) {
                spdlog::screen(fmt::format("netplay heap load failed at f{}: {}", event->data.load.frame,
                    heap_snapshot::stats().last_error), 0xFF4C4CFF);
                return false;
            }
            netplay_snapshot::apply_timing_state(main, snapshot.timing, ctx.g_simTimeUs);
            pin_tick_rng_from_live();
            {
                // diagnostics: each online load with the loader thread's queue (sResource +0xA050 count, +0xA098 busy)
                static int logged = 0;
                const uintptr_t res = *(const uintptr_t*)0x00E552D0;
                if (logged++ < 20) {
                    char text[160];
                    snprintf(text, sizeof text, "load f%d, loader queue %u busy %u", (int)event->data.load.frame,
                        res ? *(const uint32_t*)(res + 0xA050) : 0u, res ? (unsigned)*(const uint8_t*)(res + 0xA098) : 0u);
                    probe_log(text);
                }
            }
            sound_after_rewind();
            return true;
        }
        probe_tick_determinism(main, snapshot, ctx);
        if (!netplay_snapshot::restore_battle(main, snapshot, ctx.g_simTimeUs, reason)) {
            spdlog::screen(fmt::format("netplay restore failed at f{}: {}", event->data.load.frame, reason), 0xFF4C4CFF);
            return false;
        }
        pin_tick_rng_from_live();
        verify_restore_roundtrip(main, event->data.load.state, event->data.load.state_len, ctx.g_simTimeUs);
        return true;
    }
};


static Devil4State g_devil4_state;

#pragma endregion

#pragma region netplay_base
// One component owns the move loop: CoopOnline selects it from the command line
// (-netplay / -stress, harness/demo args) or from the GUI. The move-loop detour
// dereferences the pointer every presented frame, so both instances exist before the
// first frame; select_mode() below swaps them.
struct NetplayComponent {
    
    SimCtx* ctx = nullptr;

    NetplayComponent() = default;
    virtual ~NetplayComponent() = default;

    virtual void start_session(uint8_t num_players, uint8_t prediction_window) {}
    virtual void end_session() {}

    virtual GekkoSession* get_session() { return nullptr; }

    // One presented frame, in sDevil4Main::move-loop order.
    virtual void before_move(sDevil4Main* main) {}
    virtual void move(sDevil4Main* main) {}
    virtual void after_move(sDevil4Main* main) {}

    virtual void draw_ui() {}
    virtual void on_frame() {}

    // Forwarded from CoopOnline.
    virtual void on_stage_start() {}
    virtual void on_stage_end() {}
    virtual void on_config_load(const utility::Config& cfg) {}
    virtual void on_config_save(utility::Config& cfg) {}
};

static NetplayComponent* g_netplay = nullptr;

// The record the session carries per player per frame: the live pad state (sDevil4Pad
// ::mpInstance 0xE559C4, the same read CoopPads.cpp:65 does). With the input prediction
// window at 0 these are confirmed inputs, so a re-simulation replays exactly what the
// player pressed.
//
// v3 (36 bytes: 4 button words + 4 stick floats + 2 trigger bytes + tail pad): buttons + sticks + the RAW TRIGGER values. mPress is NOT transmitted - it
// is a pure function of the on-bits and the triggers (fill_stand_in's rule, CoopPads.cpp:
// 205: 1.0 per held bit, L2/R2 from the trigger bytes), so write_input_to_pad derives it
// identically on every machine per tick. The 32-byte v1 record never carried the triggers,
// which is what split the machines the moment triggers (attack buttons) were used - and
// transmitting the live mPress instead (v2) desynced from frame 0, because each machine's
// pad update phases it differently. Everything else cPeripheral::update reads (on/trg/rel,
// sticks) is here; mpPad and mVibInfo stay off the wire (pointer / rumble presentation).
struct NetplayInputInfo {
    uint32_t mBtnOn;            // cPadInfo::mBtn.on  - buttons held
    uint32_t mBtnTrg;           // cPadInfo::mBtn.trg - buttons that just pressed
    uint32_t mBtnRel;           // cPadInfo::mBtn.rel - buttons that just released
    uint32_t mBtnRep;           // cPadInfo::mBtn.rep - repeat-held buttons
    float mAnlgX, mAnlgY;       // cPadInfo::mAnlg[0] - left stick
    float mAnlgRX, mAnlgRY;     // cPadInfo::mAnlg[1] - right stick
    uint8_t mTrgL;              // PAD_DATA::Lz - left trigger raw (0-255)
    uint8_t mTrgR;              // PAD_DATA::Rz - right trigger raw
    uint8_t mFlags;             // kInputPause: this player asks for a pause (Esc / Start, their trainer open, their pause hotkey)
    uint8_t mRules;             // player 1's: the host rules version in force (host_rules); 0 for the others
    // what mods read from this player's own keyboard and mouse, and his third-person aim (net_input::Record, flat: the
    // serializer counts plain members)
    uint32_t mModKeys;          // a bit per net_input key
    uint32_t mAimFlags;         // 1 aiming, 2 the gun (left mouse button) held
    float mAimYaw, mAimPitch;   // his aim
};
static_assert(sizeof(NetplayInputInfo) == 52, "input record layout (52 bytes, sent whole)");
constexpr uint8_t kInputPause = 1;
constexpr uint32_t kPadStart = 0x8;   // cPadInfo::mBtn: Start

static void put_mod_input(NetplayInputInfo& out, const net_input::Record& r)
{
    out.mModKeys = r.keys;
    out.mAimFlags = (r.aim.aiming ? 1u : 0u) | (r.aim.fire ? 2u : 0u);
    out.mAimYaw = r.aim.yaw;
    out.mAimPitch = r.aim.pitch;
}

static net_input::Record mod_input_of(const NetplayInputInfo& in)
{
    net_input::Record r;
    r.keys = in.mModKeys;
    r.aim.aiming = (in.mAimFlags & 1u) ? 1 : 0;
    r.aim.fire = (in.mAimFlags & 2u) ? 1 : 0;
    r.aim.yaw = in.mAimYaw;
    r.aim.pitch = in.mAimPitch;
    return r;
}

// Test switch DMC4_RANDOM_LIVE for online soak runs: this machine's control plays random face buttons, shoulders, d-pad
// and left stick (never Select / L3 / R3 / Start: the pause menu), seeded by the control so the machines differ.
static void random_online_input(NetplayInputInfo& input, int control)
{
    static uint32_t x = 0x9E3779B9u ^ (uint32_t)(control * 0x85EBCA6Bu + 1);
    static uint32_t previous_on = 0;
    auto next = [] {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return x;
    };
    // each pick is held 4-30 frames, as a player holds buttons and the stick: mispredictions stay near real play's (a
    // new pick every frame would make nearly every remote input one)
    static int hold = 0;
    static uint32_t on = 0;
    static float ax = 0.0f, ay = 0.0f, rx = 0.0f, ry = 0.0f;
    static uint8_t tl = 0, tr = 0;
    if (hold-- <= 0) {
        hold = 4 + (int)(next() % 27);
        on = next() & 0xFFF0u;
        ax = (float)((int)(next() % 2001) - 1000) / 1000.0f;
        ay = (float)((int)(next() % 2001) - 1000) / 1000.0f;
        tl = (uint8_t)next();
        tr = (uint8_t)next();
        // the right stick (the camera) half the time, as a player turns it now and then
        const bool turning = (next() & 1) != 0;
        rx = turning ? (float)((int)(next() % 2001) - 1000) / 1000.0f : 0.0f;
        ry = turning ? (float)((int)(next() % 2001) - 1000) / 1000.0f : 0.0f;
    }
    input.mBtnOn = on;
    input.mBtnTrg = input.mBtnOn & ~previous_on;
    input.mBtnRel = previous_on & ~input.mBtnOn;
    input.mBtnRep = input.mBtnTrg;
    previous_on = input.mBtnOn;
    input.mAnlgX = ax;
    input.mAnlgY = ay;
    input.mAnlgRX = rx;
    input.mAnlgRY = ry;
    input.mTrgL = tl;
    input.mTrgR = tr;
}

// Test switch DMC4_RANDOM_LIVE=moves: input shaped like move commands, so the mods' commands (MoveDef moves, Gerb,
// Gunslinger, Guardian Devil, the styles ...) come up far more often than in random_online_input's mashing. Each pick
// (8-31 frames): lock-on (R1) held 7 times in 10, one stick direction (or none), one button tapped (2-8 frames) or held
// to the pick's end, now and then a second one with it; a quarter of the picks with a direction first push the
// opposite way for 5 frames and press the button at frame 10 (back -> forward + button). Start is never pressed.
static void random_move_input(NetplayInputInfo& input, int control)
{
    static uint32_t x = 0x7F4A7C15u ^ (uint32_t)(control * 0x85EBCA6Bu + 1);
    auto next = [] {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return x;
    };
    static const uint32_t kButtons[] = {0x1000, 0x8000, 0x4000, 0x2000, 0x0100, 0x0400, 0x0800, 0x0010, 0x0020,
                                        0x0040, 0x0080, 0x0001, 0x0002, 0x0004};
    constexpr uint32_t kCount = (uint32_t)(sizeof kButtons / sizeof *kButtons);
    constexpr uint32_t kLockOn = 0x0200;
    static uint32_t previous_on = 0, button = 0, second = 0;
    static int left = 0, length = 0, dir = -1, tap_at = 0, tap_len = 0;
    static bool lock = false, rush = false, held = false;
    static float rx = 0.0f, ry = 0.0f;
    if (left <= 0) {
        length = 8 + (int)(next() % 24);
        lock = next() % 10 < 7;
        dir = (int)(next() % 9) - 1;
        rush = dir >= 0 && next() % 4 == 0;
        button = next() % 8 == 0 ? 0 : kButtons[next() % kCount];
        second = next() % 10 == 0 ? kButtons[next() % kCount] : 0;
        held = next() % 5 == 0;
        tap_len = 2 + (int)(next() % 7);
        if (rush) {
            length = std::max(length, 10 + tap_len + 2);
            tap_at = 10;
        } else {
            tap_at = (int)(next() % (uint32_t)std::max(1, length - tap_len));
        }
        const bool turning = next() % 4 == 0;
        rx = turning ? (float)((int)(next() % 2001) - 1000) / 1000.0f : 0.0f;
        ry = turning ? (float)((int)(next() % 2001) - 1000) / 1000.0f : 0.0f;
        left = length;
    }
    const int t = length - left;
    --left;
    const int d = rush && t < 5 ? (dir + 4) % 8 : dir;
    float ax = 0.0f, ay = 0.0f;
    if (d >= 0) {
        ax = std::cos(d * 0.78539816f);
        ay = std::sin(d * 0.78539816f);
    }
    uint32_t on = lock ? kLockOn : 0u;
    if (button && t >= tap_at && (held || t < tap_at + tap_len)) {
        on |= button | second;
    }
    input.mBtnOn = on;
    input.mBtnTrg = on & ~previous_on;
    input.mBtnRel = previous_on & ~on;
    input.mBtnRep = input.mBtnTrg;
    previous_on = on;
    input.mAnlgX = ax;
    input.mAnlgY = ay;
    input.mAnlgRX = rx;
    input.mAnlgRY = ry;
    input.mTrgL = (on & 0x0400) ? 255 : 0;
    input.mTrgR = (on & 0x0800) ? 255 : 0;
}

static void run_simulation_tick(sDevil4Main* main, GekkoGameEvent* event, SimCtx& ctx);
static void apply_recorded_input(const unsigned char* inputs);
static void fill_live_input(NetplayInputInfo& input, sDevil4Pad* pad);

static SimCtx g_sctx = {}; // Simulation Context

static void fill_live_input_control(NetplayInputInfo& input, int control);

// A stick as the game reads it: both axes 0 when neither reaches 0.24 (cPeripheral::update 0x7AFD10 and the camera's
// moveRightStickAxis do the same), else each axis in the middle of its 1/127 step (the game reads x * 127 as an int).
// Sent this way, a stick that rests or wobbles within a step no longer changes the input every frame: the other machines
// predict the last input, and each change was a misprediction, a rollback and a jolt of the remote player.
static void quantize_stick(float& x, float& y)
{
    if (std::fabs(x) < 0.24f && std::fabs(y) < 0.24f) {
        x = y = 0.0f;
        return;
    }
    const auto step = [](float v) {
        const float s = std::trunc(std::clamp(v, -1.0f, 1.0f) * 127.0f);
        return s == 0.0f ? 0.0f : (s + (s > 0.0f ? 0.5f : -0.5f)) / 127.0f;
    };
    x = step(x);
    y = step(y);
}
static void apply_recorded_input_control(const NetplayInputInfo& recorded, int control);
static sDevil4Pad* game_pad();
static void dump_desync_states(int frame, uint32_t local, uint32_t remote);
static Coop* get_coop_mod();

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

static void probe_log(const char* text);

static void units_alive(std::vector<std::pair<uintptr_t, uintptr_t>>& live)
{
    live.clear();
    sUnit* su = (sUnit*)*(uintptr_t*)0x00E552CC;
    if (!su) {
        return;
    }
    for (int line = 0; line < 32; ++line) {
        uintptr_t previous = 0;
        for (uintptr_t u = (uintptr_t)su->mMoveLine[line].mTop; u && live.size() < 100000; previous = u, u = *(uintptr_t*)(u + 8)) {
            if (u < 0x10000 || (u & 3) != 0) {
                // a broken unit list after a rewind (the game would fault on it too): what links to it
                char text[200];
                snprintf(text, sizeof text, "unit list %d broken after a rewind: next %08X after unit %08X (vtable %08X), top %08X",
                    line, (unsigned)u, (unsigned)previous, previous ? *(const uint32_t*)previous : 0u,
                    (unsigned)(uintptr_t)su->mMoveLine[line].mTop);
                probe_log(text);
                char where[160];
                heap_snapshot::describe(previous, where, sizeof where);
                snprintf(text, sizeof text, "  previous %08X: %s", (unsigned)previous, where);
                probe_log(text);
                heap_snapshot::describe(previous + 8, where, sizeof where);
                snprintf(text, sizeof text, "  its next field: %s", where);
                probe_log(text);
                int shown = 0;
                for (uintptr_t c = (uintptr_t)su->mMoveLine[line].mTop; c && c != previous && shown < 24; c = *(uintptr_t*)(c + 8), ++shown) {
                    snprintf(text, sizeof text, "  chain %08X vtable %08X", (unsigned)c, *(const uint32_t*)c);
                    probe_log(text);
                }
                break;
            }
            uintptr_t bytes = (uintptr_t)*(uint32_t*)(u - 16) * 16 - *(uint16_t*)(u - 6);   // MtHeapAllocator::memSize
            if (bytes == 0 || bytes > 0x1000000) {
                bytes = 0x10;
            }
            live.emplace_back(u, u + bytes);
        }
    }
    std::sort(live.begin(), live.end());
}

static uint32_t g_voices_detached = 0;
static void sound_after_rewind()
{
    static constexpr uintptr_t kSoundObjects[] = {0x00E559D8, 0x00E47D38};   // sSoundN, sDevil4Sound
    uintptr_t sound = 0;
    for (uintptr_t global : kSoundObjects) {
        const uintptr_t o = *(const uintptr_t*)global;
        if (o && *(const uintptr_t*)o == 0x00C07544) {
            sound = o;
        }
    }
    if (!sound) {
        return;
    }
    std::vector<std::pair<uintptr_t, uintptr_t>> live;
    units_alive(live);
    auto alive = [&](uintptr_t p) {
        auto it = std::upper_bound(live.begin(), live.end(), std::make_pair(p, UINTPTR_MAX));
        return local_world::contains(p) || (it != live.begin() && p < std::prev(it)->second);
    };
    const uint32_t voices = *(const uint32_t*)(sound + 0x3CC64);
    for (uint32_t i = 0; i < voices && i < 1024; ++i) {
        uintptr_t& source = *(uintptr_t*)(sound + 0x10850 + i * 0x500 + 0xA0);
        if (source && !alive(source)) {
            source = 0;
            ++g_voices_detached;
        }
    }
}

#pragma region resync
// Resync. GekkoNet compares one checksum per confirmed frame and only reports a mismatch; from there the machines would
// run apart for good, since every later frame starts from the differing state. So the host (control 0) answers a
// mismatch with its packed state of its newest confirmed frame (net_link), and every other machine takes it: back to
// that frame through the heap snapshot, the host's value wherever the two checksummed states differ (its own for
// everything the checksum leaves out: the camera, the lock-on copies, the per-process words in the motion blocks), then
// the frames since simulated again with the inputs they had. Their saves replace the earlier ones, in GekkoNet's storage
// too, so the checksums that go out from then on are the corrected ones. Mismatches of frames whose checksums went out
// before the replay are expected and ignored. A difference the checksum doesn't cover (a unit outside the snapshot) can
// still split the machines again later; each new mismatch gets its own resync. Test switch DMC4_NO_RESYNC turns it off.
constexpr int kResyncKeep = 48;          // recent frames of raw saves and inputs kept
constexpr int kResyncHeapFrames = 16;    // heap records kept beyond the rollback window: an offer is that old on arrival
constexpr int kResyncRetryFrames = 60;   // an offer without its replies goes out again, with a newer frame
constexpr int kResyncRefusedWait = 30;   // frames before the next offer after a refusal
constexpr int kResyncHeld = 120;         // a mismatch this soon after a resync means it didn't hold: the next waits longer
constexpr int kResyncMaxBackoff = 960;
constexpr int kResyncMinBackoff = 30;     // the first wait after a resync that didn't hold

struct ResyncSlot {
    unsigned char* state = nullptr;
    unsigned int* state_len = nullptr;
    unsigned int* checksum = nullptr;
};
static std::map<int, std::vector<uint8_t>> g_rs_raw;      // this machine's packed state of each recent frame, as a load restores it
static std::map<int, std::vector<uint8_t>> g_rs_inputs;   // each recent frame's input blocks, as its newest advance had them
static std::map<int, ResyncSlot> g_rs_slots;              // the GekkoNet storage entry each recent frame was saved into
static std::unordered_map<const unsigned char*, int> g_rs_slot_frame;   // the frame each storage entry holds now
static std::vector<unsigned char> g_rs_scratch;           // saves of replayed frames GekkoNet no longer stores
static unsigned int g_rs_scratch_len = 0;
static unsigned int g_rs_scratch_sum = 0;
static int g_rs_last_forward = -1;     // the newest frame a forward advance ran
static int g_rs_ignore_upto = -1;      // mismatches of frames up to here predate the last resync
static bool g_rs_enabled = true;
static bool g_rs_episode = false;      // a mismatch is being dealt with: the ones after it are expected
static std::vector<std::string> g_rs_peers;   // the host's remote players, "ip:port"
// the host's offer
static uint16_t g_rs_next_id = 1;
static bool g_rs_wanted = false;
// The host's first resync of a session, sent at kStartResyncFrame whether or not a mismatch came first: the cameras
// followed each machine's own pre-session positions, and the checksum doesn't see them.
constexpr int kStartResyncFrame = 60;
static bool g_rs_start_sent = false;
static bool g_rs_in_flight = false;
static uint16_t g_rs_flight_id = 0;
static int g_rs_flight_sent = 0;
static std::vector<std::string> g_rs_flight_replied;   // the peers that answered this flight
static int g_rs_wait_until = -1;
static int g_rs_last_applied = -1000000;   // the host's frame when the last resync was applied
static int g_rs_backoff = 0;               // frames the next offer waits: grows while resyncs don't hold
// the other machines' pending offer
static bool g_rs_have_offer = false;
static net_link::Offer g_rs_offer;
// readout
static uint32_t g_rs_count = 0;
static uint32_t g_rs_same = 0;
static uint32_t g_rs_refused = 0;
static uint32_t g_rs_expected = 0;
static const char* g_rs_last_refusal = "";

static void run_tail_simulation(sDevil4Main* main);

static void resync_reset()
{
    g_rs_raw.clear();
    g_rs_inputs.clear();
    g_rs_slots.clear();
    g_rs_slot_frame.clear();
    g_rs_last_forward = -1;
    g_rs_ignore_upto = -1;
    g_rs_enabled = test_switch("DMC4_NO_RESYNC") == nullptr;
    g_rs_episode = false;
    g_rs_wanted = false;
    g_rs_start_sent = false;
    g_rs_in_flight = false;
    g_rs_wait_until = -1;
    g_rs_last_applied = -1000000;
    g_rs_backoff = 0;
    g_rs_have_offer = false;
    g_rs_offer = net_link::Offer{};
    g_rs_count = g_rs_same = g_rs_refused = g_rs_expected = 0;
    g_rs_last_refusal = "";
    g_rs_peers.clear();
    g_rs_flight_replied.clear();
    std::vector<unsigned char>().swap(g_rs_scratch);   // up to a whole state: freed between sessions
    g_rs_scratch_len = g_rs_scratch_sum = 0;
}

template <class Map>
static void resync_trim(Map& frames, int newest)
{
    while (!frames.empty() && frames.begin()->first < newest - kResyncKeep) {
        frames.erase(frames.begin());
    }
}

static void resync_note_save(const GekkoGameEvent* event, const unsigned char* bytes, uint32_t len)
{
    const int f = event->data.save.frame;
    g_rs_raw[f].assign(bytes, bytes + len);
    resync_trim(g_rs_raw, f);
    if (event->data.save.state != g_rs_scratch.data()) {
        g_rs_slots[f] = ResyncSlot{event->data.save.state, event->data.save.state_len, event->data.save.checksum};
        g_rs_slot_frame[event->data.save.state] = f;
        resync_trim(g_rs_slots, f);
    }
}

static void resync_note_advance(const GekkoGameEvent* event)
{
    const int f = event->data.adv.frame;
    g_rs_inputs[f].assign(event->data.adv.inputs, event->data.adv.inputs + event->data.adv.input_len);
    resync_trim(g_rs_inputs, f);
    if (!event->data.adv.rolling_back && f > g_rs_last_forward) {
        g_rs_last_forward = f;
    }
}

// The frames after `base` up to the newest forward one, simulated again from the state just put in place, in the pump's
// order: tick(k), save(k), tail(k). The newest frame's tail is the native one when it is still due this presented frame.
static void resync_replay(sDevil4Main* main, SimCtx& ctx, int base, int input_players)
{
    const int last = g_rs_last_forward;
    const int players = input_players > 1 ? input_players : 1;
    ctx.g_replaying_window = true;
    run_tail_simulation(main);   // the loaded state is pre-tail
    for (int k = base + 1; k <= last; ++k) {
        std::vector<uint8_t>& in = g_rs_inputs[k];
        GekkoGameEvent adv{};
        adv.type = GekkoAdvanceEvent;
        adv.data.adv.frame = k;
        adv.data.adv.input_len = (unsigned int)in.size();
        adv.data.adv.inputs = in.data();
        adv.data.adv.rolling_back = true;
        ctx.g_resimulating = true;
        const NetplayInputInfo* blocks = (const NetplayInputInfo*)in.data();
        g_tick_paused = false;
        for (int p = 0; p < players; ++p) {
            g_tick_paused |= (blocks[p].mFlags & kInputPause) != 0;
        }
        g_tick_rules = blocks[0].mRules;
        if (input_players > 1) {
            for (int p = 0; p < input_players; ++p) {
                apply_recorded_input_control(blocks[p], p);
            }
        } else {
            apply_recorded_input(in.data());
        }
        run_simulation_tick(main, &adv, ctx);
        ResyncSlot slot{};
        const auto s = g_rs_slots.find(k);
        if (s != g_rs_slots.end()) {
            const auto owner = g_rs_slot_frame.find(s->second.state);
            if (owner != g_rs_slot_frame.end() && owner->second == k) {
                slot = s->second;
            }
        }
        if (!slot.state) {
            if (g_rs_scratch.size() < netplay_snapshot::state_bytes()) {
                g_rs_scratch.resize(netplay_snapshot::state_bytes());
            }
            slot = ResyncSlot{g_rs_scratch.data(), &g_rs_scratch_len, &g_rs_scratch_sum};
        }
        GekkoGameEvent sav{};
        sav.type = GekkoSaveEvent;
        sav.data.save.frame = k;
        sav.data.save.state = slot.state;
        sav.data.save.state_len = slot.state_len;
        sav.data.save.checksum = slot.checksum;
        g_devil4_state.save_game(main, &sav, ctx);
        if (k < last || !g_native_tail_due) {
            run_tail_simulation(main);
        }
    }
    ctx.g_resimulating = false;
    ctx.g_replaying_window = false;
}

// Whole units with a resync: the units of these move lines go with an offer as the save of its frame left them, and the
// other machine takes every word of theirs that differs and isn't a heap pointer on either machine (the host marks its
// own: the heaps sit at other addresses in each process). The battle snapshot holds picked fields of the players and
// enemies; this carries what it leaves out, like a camera's follow state, which turns its player's stick into a
// direction. Units pair up by move line, order on the line and class. The blocks a unit points to go with it, one level
// deep (the camera's cCameraPlayer is its own allocation), except other units, blocks the game's static data points to
// (its systems: sCamera's viewports are this machine's screen) and big ones; the other machine finds its own through the
// same word of its own unit. A child block's bounds are this machine's live ones: the cameras' blocks live as long as
// their camera. Test switch DMC4_RESYNC_LINES=<line>,<line>... picks the lines (default: 23, the cameras).
constexpr uint32_t kImageMagic = 0x474D4955u;   // "UIMG"
constexpr uint32_t kImageMaxUnit = 0x40000u;
constexpr uint32_t kImageMaxChild = 0x10000u;
constexpr uint32_t kImageKeepHead = 0x18u;      // cUnit's own words (vtable, flags, line links) are never written
#pragma pack(push, 1)
struct ImageUnit {
    uint8_t line;
    uint8_t spare;
    uint16_t index;
    uint32_t vtable;
    uint32_t bytes;      // then a bit per word (set: an address on the host, a heap's or a DLL's), then the bytes
    uint32_t children;   // then that many ImageChild records
};
struct ImageChild {
    uint32_t word;    // the unit's word that points to it
    uint32_t inner;   // where in the block that word points
    uint32_t bytes;   // then its mask and bytes, as a unit's
};
#pragma pack(pop)

// Blocks never written by a resync: every unit on a move line, and what the game's static data and sDevil4Main point to
// (the heap words there, sorted: a block is fixed when one of them falls inside it).
struct ResyncFixed {
    std::unordered_set<uintptr_t> units;
    std::vector<uint32_t> statics;
    std::vector<std::pair<uintptr_t, uintptr_t>> modules;   // loaded DLLs: their addresses differ per process too

    bool block(uintptr_t at, uint32_t bytes) const
    {
        if (units.count(at)) {
            return true;
        }
        const auto it = std::lower_bound(statics.begin(), statics.end(), (uint32_t)at);
        return it != statics.end() && *it < at + bytes;
    }
    // a word that is an address on this machine: a game heap or a DLL
    bool pointer(uint32_t v) const
    {
        if (heap_snapshot::in_heap(v)) {
            return true;
        }
        for (const auto& [lo, hi] : modules) {
            if (v >= lo && v < hi) {
                return true;
            }
        }
        return false;
    }
};

static void resync_fixed_blocks(ResyncFixed& out)
{
    out.units.clear();
    out.statics.clear();
    out.modules.clear();
    if (const sUnit* su = (const sUnit*)*(const uintptr_t*)0x00E552CC) {
        for (int line = 0; line < 32; ++line) {
            int guard = 0;
            for (uintptr_t u = (uintptr_t)su->mMoveLine[line].mTop; u && guard < 4096; u = *(const uintptr_t*)(u + 8), ++guard) {
                out.units.insert(u);
            }
        }
    }
    uintptr_t lo = 0, hi = 0;
    heap_snapshot::heap_span(lo, hi);
    const auto add = [&](uint32_t v) {
        if (v >= lo && v < hi && heap_snapshot::in_heap(v)) {
            out.statics.push_back(v);
        }
    };
    for (uintptr_t a = 0x00C20000; a < 0x00EB3000; a += 4) {
        add(*(const uint32_t*)a);
    }
    if (const uintptr_t main = *(const uintptr_t*)0x00E5574C) {
        out.statics.push_back((uint32_t)main);
        for (uintptr_t a = main; a < main + 0x10400; a += 4) {
            add(*(const uint32_t*)a);
        }
    }
    std::sort(out.statics.begin(), out.statics.end());
    // every image mapping but the game's own (the exe's statics are the same in every process)
    const uintptr_t exe = (uintptr_t)GetModuleHandleA(nullptr);
    MEMORY_BASIC_INFORMATION mbi{};
    for (uintptr_t a = 0x10000; VirtualQuery((LPCVOID)a, &mbi, sizeof mbi) == sizeof mbi; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (mbi.Type == MEM_IMAGE && (uintptr_t)mbi.AllocationBase != exe && mbi.State == MEM_COMMIT) {
            const uintptr_t b = (uintptr_t)mbi.BaseAddress, e = b + mbi.RegionSize;
            if (!out.modules.empty() && out.modules.back().second == b) {
                out.modules.back().second = e;
            } else {
                out.modules.push_back({b, e});
            }
        }
        if ((uintptr_t)mbi.BaseAddress + mbi.RegionSize < (uintptr_t)mbi.BaseAddress) {
            break;
        }
    }
}

static const std::vector<int>& resync_image_lines()
{
    static const std::vector<int> lines = [] {
        std::vector<int> v;
        const char* e = test_switch("DMC4_RESYNC_LINES");
        if (!e) {
            v.push_back(23);
            return v;
        }
        for (const char* s = e; *s;) {
            char* end = nullptr;
            const long n = std::strtol(s, &end, 10);
            if (end == s) {
                break;
            }
            if (n >= 0 && n < 32) {
                v.push_back((int)n);
            }
            s = *end == ',' ? end + 1 : end;
        }
        return v;
    }();
    return lines;
}

// A word as the save of `frame` left it (frame < 0: as it is now): through the heap snapshot in a kept heap, as it is
// now outside the heaps (the game's static data).
static bool resync_word_at(int frame, uintptr_t address, uint32_t& value)
{
    if (frame >= 0 && heap_snapshot::read_at(frame, address, &value, 4)) {
        return true;
    }
    if (frame >= 0 && heap_snapshot::in_heap(address)) {
        return false;
    }
    value = *(const uint32_t*)address;
    return true;
}

// The size of the unit at `u` as the save of `frame` left it (frame < 0: now), from its heap block's header.
static bool unit_bytes_at(int frame, uintptr_t u, uint32_t& bytes)
{
    if (frame < 0) {
        return heap_snapshot::block_bytes(u, bytes);
    }
    uint32_t units = 0;
    uint16_t pad = 0;
    if ((u & 0xF) != 0 || !heap_snapshot::in_heap(u) || !heap_snapshot::read_at(frame, u - 16, &units, 4) ||
        !heap_snapshot::read_at(frame, u - 6, &pad, 2) || units == 0 || units > 0x100000u || units * 16u <= pad) {
        return false;
    }
    bytes = units * 16u - pad;
    return true;
}

static void resync_empty_image(std::vector<uint8_t>& out)
{
    const uint32_t head[2] = {kImageMagic, 0};
    out.assign((const uint8_t*)head, (const uint8_t*)head + sizeof head);
}

// Words of the image lines' units that are each machine's own, never written by a resync. uCameraCtrl +0x20 is the
// camera's aspect ratio: its viewport's shape (split screen, a view in its own window). The simulation's view tests use
// a fixed one (sdk/SimView).
static void mask_own_words(uint32_t vtable, std::vector<uint8_t>& mask)
{
    struct Word {
        uint32_t vtable, offset;
    };
    static const Word kWords[] = {{0x00BC6C20, 0x20}};
    for (const Word& w : kWords) {
        const size_t i = w.offset / 4;
        if (vtable == w.vtable && i / 8 < mask.size()) {
            mask[i / 8] |= (uint8_t)(1u << (i % 8));
        }
    }
}

// The host: the image lines' units as the save of `frame` left them.
static bool resync_build_image(int frame, std::vector<uint8_t>& out)
{
    resync_empty_image(out);
    const sUnit* su = (const sUnit*)*(const uintptr_t*)0x00E552CC;
    if (!su) {
        return false;
    }
    const auto put = [&](const void* p, size_t n) {
        const uint8_t* b = (const uint8_t*)p;
        out.insert(out.end(), b, b + n);
    };
    uint32_t count = 0;
    std::vector<uint8_t> bytes;
    ResyncFixed fixed;
    std::unordered_set<uintptr_t> taken;
    resync_fixed_blocks(fixed);
    for (int line : resync_image_lines()) {
        uint32_t u = 0;
        if (!resync_word_at(frame, (uintptr_t)&su->mMoveLine[line].mTop, u)) {
            return false;
        }
        for (uint16_t index = 0; u && index < 512; ++index) {
            uint32_t unit_bytes = 0;
            if (!unit_bytes_at(frame, u, unit_bytes) || unit_bytes > kImageMaxUnit || unit_bytes < kImageKeepHead) {
                // not a block of the game's heaps: left out (the other machine pairs units by class)
                uint32_t next = 0;
                if (!resync_word_at(frame, u + 8, next)) {
                    return false;
                }
                u = next;
                continue;
            }
            bytes.resize(unit_bytes & ~3u);
            if (!heap_snapshot::read_at(frame, u, bytes.data(), bytes.size())) {
                return false;
            }
            uint32_t vtable = 0;
            std::memcpy(&vtable, bytes.data(), 4);
            std::vector<uint8_t> mask;
            const auto mask_of = [&](const std::vector<uint8_t>& b) {
                mask.assign((b.size() / 4 + 7) / 8, 0);
                for (size_t w = 0; w < b.size() / 4; ++w) {
                    uint32_t v = 0;
                    std::memcpy(&v, b.data() + 4 * w, 4);
                    if (fixed.pointer(v)) {
                        mask[w / 8] |= (uint8_t)(1u << (w % 8));
                    }
                }
            };
            // the blocks it points to, one level deep
            std::vector<std::pair<ImageChild, std::vector<uint8_t>>> children;
            for (size_t w = kImageKeepHead / 4; w < bytes.size() / 4; ++w) {
                uint32_t v = 0;
                std::memcpy(&v, bytes.data() + 4 * w, 4);
                uintptr_t block = 0;
                uint32_t block_bytes = 0;
                if (!heap_snapshot::in_heap(v) || !heap_snapshot::locate(v, block, block_bytes) || !block ||
                    block_bytes > kImageMaxChild || block_bytes < 4 || fixed.block(block, block_bytes) || !taken.insert(block).second) {
                    continue;
                }
                std::vector<uint8_t> child(block_bytes & ~3u);
                if (!heap_snapshot::read_at(frame, block, child.data(), child.size())) {
                    continue;
                }
                children.push_back({ImageChild{(uint32_t)w, (uint32_t)(v - block), (uint32_t)child.size()}, std::move(child)});
            }
            const ImageUnit head{(uint8_t)line, 0, index, vtable, (uint32_t)bytes.size(), (uint32_t)children.size()};
            put(&head, sizeof head);
            mask_of(bytes);
            mask_own_words(vtable, mask);
            put(mask.data(), mask.size());
            put(bytes.data(), bytes.size());
            for (const auto& [rec, child] : children) {
                put(&rec, sizeof rec);
                mask_of(child);
                put(mask.data(), mask.size());
                put(child.data(), child.size());
            }
            ++count;
            uint32_t next = 0;
            if (!resync_word_at(frame, u + 8, next)) {
                return false;
            }
            u = next;
        }
    }
    std::memcpy(out.data() + 4, &count, 4);
    return true;
}

struct ImageResult {
    uint32_t units = 0;     // paired with one here
    uint32_t blocks = 0;    // their blocks paired with one here
    uint32_t missing = 0;   // no unit of that class at that place here, or no block at that word
    uint32_t words = 0;     // words that differ (written when asked)
};

// One block of the image against this machine's at `at` (frame < 0: written).
static bool resync_block(uintptr_t at, const uint8_t* mask, const uint8_t* host, uint32_t bytes, uint32_t from_word,
    int frame, std::vector<uint8_t>& mine, const ResyncFixed& fixed, ImageResult& res)
{
    mine.resize(bytes);
    if (frame >= 0) {
        if (!heap_snapshot::read_at(frame, at, mine.data(), mine.size())) {
            return false;
        }
    } else {
        std::memcpy(mine.data(), (const void*)at, mine.size());
    }
    for (size_t w = from_word; w < bytes / 4; ++w) {
        if (mask[w / 8] & (1u << (w % 8))) {
            continue;
        }
        uint32_t hv = 0, mv = 0;
        std::memcpy(&hv, host + 4 * w, 4);
        std::memcpy(&mv, mine.data() + 4 * w, 4);
        if (hv == mv || fixed.pointer(mv)) {
            continue;
        }
        ++res.words;
        if (frame < 0) {
            ((uint32_t*)at)[w] = hv;
#if defined(_DEBUG) || !defined(PUBLIC_BUILD)
            // diagnostics: the words the first resyncs wrote (what the block is, where, both values); test switch
            // DMC4_RESYNC_LOG_VT=<hex vtable>: only that class's units, and more of them
            static const uint32_t only_vt = test_switch("DMC4_RESYNC_LOG_VT") ?
                (uint32_t)std::strtoul(test_switch("DMC4_RESYNC_LOG_VT"), nullptr, 16) : 0u;
            static int logged = 0;
            if ((!only_vt || *(const uint32_t*)at == only_vt) && logged < (only_vt ? 20000 : 600)) {
                ++logged;
                float hf = 0.0f, mf = 0.0f;
                std::memcpy(&hf, &hv, 4);
                std::memcpy(&mf, &mv, 4);
                char text[160];
                snprintf(text, sizeof text, "resync word %08X+%X of %X: %08X (%g) was %08X (%g)", *(const uint32_t*)at,
                    (unsigned)(w * 4), bytes, hv, hf, mv, mf);
                probe_log(text);
            }
#endif
        }
    }
    return true;
}

// The other machines: the host's image against this machine's units, as the save of `frame` left them (frame < 0: as
// they are now, and then the differing words are written).
static bool resync_image(const uint8_t* p, size_t n, int frame, ImageResult& res)
{
    const sUnit* su = (const sUnit*)*(const uintptr_t*)0x00E552CC;
    uint32_t head2[2] = {};
    if (!su || n < sizeof head2) {
        return false;
    }
    std::memcpy(head2, p, sizeof head2);
    if (head2[0] != kImageMagic) {
        return false;
    }
    size_t at = sizeof head2;
    int line = -1;
    // units pair up by class: the host's nth unit of a class on a line with this machine's nth of it, so a shell only one
    // machine has shifts no unit of another class
    std::vector<std::pair<uint32_t, uint32_t>> here;   // this machine's units of the line: address, vtable
    std::unordered_map<uint32_t, uint32_t> seen;       // the host's units of each class so far on the line
    std::vector<uint8_t> mine;
    ResyncFixed fixed;
    resync_fixed_blocks(fixed);
    for (uint32_t k = 0; k < head2[1]; ++k) {
        ImageUnit head{};
        if (at + sizeof head > n) {
            return false;
        }
        std::memcpy(&head, p + at, sizeof head);
        at += sizeof head;
        const size_t mask_bytes = (head.bytes / 4 + 7) / 8;
        if (head.bytes % 4 || head.bytes > kImageMaxUnit || head.line >= 32 || at + mask_bytes + head.bytes > n) {
            return false;
        }
        const uint8_t* mask = p + at;
        const uint8_t* host = p + at + mask_bytes;
        at += mask_bytes + head.bytes;
        // its blocks: read now, used once the unit is found
        struct Child {
            ImageChild rec;
            const uint8_t* mask;
            const uint8_t* host;
        };
        std::vector<Child> children;
        for (uint32_t c = 0; c < head.children; ++c) {
            ImageChild rec{};
            if (at + sizeof rec > n) {
                return false;
            }
            std::memcpy(&rec, p + at, sizeof rec);
            at += sizeof rec;
            const size_t child_mask = (rec.bytes / 4 + 7) / 8;
            if (rec.bytes % 4 || rec.bytes > kImageMaxChild || rec.word >= head.bytes / 4 || at + child_mask + rec.bytes > n) {
                return false;
            }
            children.push_back({rec, p + at, p + at + child_mask});
            at += child_mask + rec.bytes;
        }
        if (head.line != line) {
            line = head.line;
            here.clear();
            seen.clear();
            uint32_t v = 0;
            if (!resync_word_at(frame, (uintptr_t)&su->mMoveLine[line].mTop, v)) {
                return false;
            }
            for (int guard = 0; v && guard < 4096; ++guard) {
                uint32_t vtable = 0, next = 0;
                if (!resync_word_at(frame, v, vtable) || !resync_word_at(frame, v + 8, next)) {
                    return false;
                }
                here.push_back({v, vtable});
                v = next;
            }
        }
        const uint32_t nth = seen[head.vtable]++;
        uint32_t u = 0;
        for (uint32_t i = 0, k = 0; i < (uint32_t)here.size(); ++i) {
            if (here[i].second == head.vtable && k++ == nth) {
                u = here[i].first;
                break;
            }
        }
        uint32_t unit_bytes = 0;
        if (!u || !unit_bytes_at(frame, u, unit_bytes) || (unit_bytes & ~3u) != head.bytes) {
            ++res.missing;
            continue;
        }
        // this machine's blocks first, through the unit's words as they are before anything is written
        std::vector<uintptr_t> blocks(children.size(), 0);
        for (size_t c = 0; c < children.size(); ++c) {
            uint32_t v = 0;
            uintptr_t block = 0;
            uint32_t block_bytes = 0;
            if (resync_word_at(frame, u + 4 * children[c].rec.word, v) && heap_snapshot::in_heap(v) &&
                heap_snapshot::locate(v, block, block_bytes) && block && v - block == children[c].rec.inner &&
                (block_bytes & ~3u) == children[c].rec.bytes && !fixed.block(block, block_bytes)) {
                blocks[c] = block;
            }
        }
        if (!resync_block(u, mask, host, head.bytes, kImageKeepHead / 4, frame, mine, fixed, res)) {
            ++res.missing;
            continue;
        }
        ++res.units;
        for (size_t c = 0; c < children.size(); ++c) {
            if (blocks[c] && resync_block(blocks[c], children[c].mask, children[c].host, children[c].rec.bytes, 0, frame, mine, fixed, res)) {
                ++res.blocks;
            } else {
                ++res.missing;
            }
        }
    }
    return true;
}

static void resync_reply(const net_link::Offer& offer, net_link::Status status, int32_t value)
{
    net_link::Reply reply;
    reply.id = offer.id;
    reply.frame = offer.frame;
    reply.status = status;
    reply.value = value;
    net_link::send_reply(offer.from, reply);
}

static const char* resync_refusal_text(int32_t code)
{
    switch ((net_link::Refusal)code) {
    case net_link::Refusal::NotKept: return "the frame is no longer kept";
    case net_link::Refusal::Units: return "the machines have different units";
    case net_link::Refusal::Restore: return "the state could not be applied";
    default: return "refused";
    }
}

// The part records pair up by line, class and place, not by their order: this machine's records in the host's order,
// so the byte merge below compares each unit with itself. A unit only the host has gets the host's record on this side
// too (nothing of another unit mixes in; restore finds no unit for it here and leaves it).
static void align_parts(const netplay_snapshot::BattleSnapshot& host, netplay_snapshot::BattleSnapshot& own)
{
    using netplay_snapshot::PartState;
    const uint32_t n = std::min(host.part_count, netplay_snapshot::kMaxParts);
    const uint32_t own_n = std::min(own.part_count, netplay_snapshot::kMaxParts);
    auto ordered = std::make_unique<PartState[]>(n ? n : 1);
    for (uint32_t i = 0; i < n; ++i) {
        const PartState& h = host.parts[i];
        ordered[i] = h;
        for (uint32_t j = 0; j < own_n; ++j) {
            const PartState& o = own.parts[j];
            if (o.line == h.line && o.class_id == h.class_id && o.nth == h.nth) {
                ordered[i] = o;
                break;
            }
        }
    }
    for (uint32_t i = 0; i < n; ++i) {
        own.parts[i] = ordered[i];
    }
    for (uint32_t i = n; i < own_n; ++i) {
        own.parts[i] = host.parts[i];
    }
    own.part_count = host.part_count;
    own.part_overflow = host.part_overflow;
}

// A machine other than the host takes the pending offer. false: its frame isn't final here yet (wait a frame).
static bool resync_take(sDevil4Main* main, SimCtx& ctx, int window, int input_players)
{
    using netplay_snapshot::BattleSnapshot;
    const net_link::Offer& offer = g_rs_offer;
    const int base = offer.frame;
    const int last = g_rs_last_forward;
    // the payload: the battle snapshot's length, the battle snapshot, the units' image
    uint32_t battle_len = 0;
    if (offer.state.size() >= 4) {
        std::memcpy(&battle_len, offer.state.data(), 4);
    }
    if (offer.state.size() < 4 || battle_len > offer.state.size() - 4) {
        resync_reply(offer, net_link::Status::Refused, (int32_t)net_link::Refusal::Restore);   // not this build's offer
        return true;
    }
    const std::vector<uint8_t> battle(offer.state.begin() + 4, offer.state.begin() + 4 + battle_len);
    const uint8_t* image = offer.state.data() + 4 + battle_len;
    const size_t image_len = offer.state.size() - 4 - battle_len;
    // GekkoNet's own rule for the frames it checks: later inputs can still roll a newer frame back
    if (base > last - window - 2) {
        return false;
    }
    const int sent_upto = last - window;   // the newest frame whose checksum this machine has sent
    char text[240];
    const auto refuse = [&](net_link::Refusal why, const char* detail) {
        ++g_rs_refused;
        g_rs_last_refusal = detail;
        resync_reply(offer, net_link::Status::Refused, (int32_t)why);
        snprintf(text, sizeof text, "resync f%d refused: %s", base, detail);
        probe_log(text);
        return true;
    };
    const auto own = g_latest_saves.find(base);
    const auto raw = g_rs_raw.find(base);
    if (own == g_latest_saves.end() || raw == g_rs_raw.end() || !heap_snapshot::has_frame(base)) {
        return refuse(net_link::Refusal::NotKept, "the frame is no longer kept");
    }
    const size_t input_bytes = (size_t)(input_players > 1 ? input_players : 1) * sizeof(NetplayInputInfo);
    for (int k = base + 1; k <= last; ++k) {
        const auto in = g_rs_inputs.find(k);
        if (in == g_rs_inputs.end() || in->second.size() < input_bytes) {
            return refuse(net_link::Refusal::NotKept, "an input of the frames since is missing");
        }
    }
    ImageResult unchanged{};
    const bool image_ok = resync_image(image, image_len, base, unchanged);
    if (own->second == battle && (!image_ok || unchanged.words == 0)) {
        ++g_rs_same;
        g_rs_ignore_upto = std::max(g_rs_ignore_upto, sent_upto);
        resync_reply(offer, net_link::Status::Same, sent_upto);
        snprintf(text, sizeof text, "resync f%d: already the same", base);
        probe_log(text);
        return true;
    }
    // ~6 MB each: made for the resync, freed after it (a 32-bit process can run short of room for them: refused then)
    std::unique_ptr<BattleSnapshot> host(new (std::nothrow) BattleSnapshot());
    std::unique_ptr<BattleSnapshot> mine(new (std::nothrow) BattleSnapshot());
    std::unique_ptr<BattleSnapshot> merged(new (std::nothrow) BattleSnapshot());
    if (!host || !mine || !merged) {
        return refuse(net_link::Refusal::Restore, "no memory for the states");
    }
    const char* reason = nullptr;
    if (!netplay_snapshot::unpack_from(battle.data(), (uint32_t)battle.size(), *host, reason) ||
        !netplay_snapshot::unpack_from(own->second.data(), (uint32_t)own->second.size(), *mine, reason) ||
        !netplay_snapshot::unpack_from(raw->second.data(), (uint32_t)raw->second.size(), *merged, reason)) {
        return refuse(net_link::Refusal::Restore, reason ? reason : "a state did not unpack");
    }
    // the host's values only fit the same units in the same order
    bool same_units = host->player_count == merged->player_count && host->enemy_count == merged->enemy_count &&
        host->mediator.mission_id == merged->mediator.mission_id && host->mediator.room_id == merged->mediator.room_id;
    for (uint32_t i = 0; same_units && i < merged->player_count && i < netplay_snapshot::kMaxPlayers; ++i) {
        same_units = host->players[i].controller_id == merged->players[i].controller_id &&
            host->players[i].pad_id == merged->players[i].pad_id;
    }
    for (uint32_t i = 0; same_units && i < merged->enemy_count && i < netplay_snapshot::kMaxEnemies; ++i) {
        same_units = host->enemies[i].id == merged->enemies[i].id;
    }
    if (!same_units) {
        return refuse(net_link::Refusal::Units, "the machines have different units");
    }
    align_parts(*host, *mine);
    align_parts(*host, *merged);
    const netplay_snapshot::TimingState own_timing = merged->timing;
    const uint8_t* h = (const uint8_t*)host.get();
    const uint8_t* m = (const uint8_t*)mine.get();
    uint8_t* out = (uint8_t*)merged.get();
    uint32_t differ = 0;
    for (size_t i = 0; i < sizeof(BattleSnapshot); ++i) {
        if (h[i] != m[i]) {
            out[i] = h[i];
            ++differ;
        }
    }
#if defined(_DEBUG) || !defined(PUBLIC_BUILD)
    {
        // diagnostics: both checksummed states of the first resyncs (netdump_tool diff names the fields)
        static int dumped = 0;
        if (dumped++ < 40) {
            CreateDirectoryA("netdump", NULL);
            for (int side = 0; side < 2; ++side) {
                char name[MAX_PATH];
                sprintf_s(name, "netdump/resync_%lu_f%d_%s.bin", GetCurrentProcessId(), base, side ? "own" : "host");
                const std::vector<uint8_t>& bytes = side ? own->second : battle;
                if (FILE* f = std::fopen(name, "wb")) {
                    std::fwrite(bytes.data(), 1, bytes.size(), f);
                    std::fclose(f);
                }
            }
        }
    }
#endif
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    if (!heap_snapshot::load(base)) {
        return refuse(net_link::Refusal::NotKept, heap_snapshot::stats().last_error);
    }
    sound_after_rewind();
    const bool applied = netplay_snapshot::restore_battle(main, *merged, ctx.g_simTimeUs, reason);
    if (!applied) {
        // restore_battle checks everything before it writes: the frames since are simulated again as they were
        netplay_snapshot::apply_timing_state(main, own_timing, ctx.g_simTimeUs);
    }
    ImageResult taken{};
    if (applied && image_ok) {
        resync_image(image, image_len, -1, taken);
    }
    pin_tick_rng_from_live();
    resync_replay(main, ctx, base, input_players);
    QueryPerformanceCounter(&t1);
    if (!applied) {
        return refuse(net_link::Refusal::Restore, reason ? reason : "restore refused");
    }
    ++g_rs_count;
    g_rs_ignore_upto = std::max(g_rs_ignore_upto, sent_upto);
    resync_reply(offer, net_link::Status::Applied, sent_upto);
    snprintf(text, sizeof text, "resync f%d: %u bytes from the host, %u words of %u units and %u blocks (%u missing), f%d-f%d simulated again in %.1f ms",
        base, differ, taken.words, taken.units, taken.blocks, taken.missing, base + 1, last, qpc_ms(t0.QuadPart, t1.QuadPart));
    probe_log(text);
    return true;
}

// The host's offer: its packed state of its newest confirmed frame, to every remote player.
static void resync_offer(int window)
{
    const int frame = g_rs_last_forward - window - 1;
    const auto own = g_latest_saves.find(frame);
    if (own == g_latest_saves.end() || g_rs_peers.empty()) {
        return;
    }
    g_rs_flight_id = g_rs_next_id++;
    if (g_rs_next_id == 0) {
        g_rs_next_id = 1;
    }
    std::vector<uint8_t> image;
    if (!resync_build_image(frame, image)) {
        resync_empty_image(image);
    }
    uint32_t units = 0;
    std::memcpy(&units, image.data() + 4, 4);
    const uint32_t battle_len = (uint32_t)own->second.size();
    std::vector<uint8_t> payload(4 + own->second.size() + image.size());
    std::memcpy(payload.data(), &battle_len, 4);
    std::memcpy(payload.data() + 4, own->second.data(), own->second.size());
    std::memcpy(payload.data() + 4 + own->second.size(), image.data(), image.size());
    char text[128];
    for (const std::string& to : g_rs_peers) {
        if (!net_link::send_offer(to, g_rs_flight_id, frame, payload.data(), (uint32_t)payload.size())) {
            snprintf(text, sizeof text, "resync offer f%d not sent: %u bytes is too big", frame, (unsigned)payload.size());
            probe_log(text);
            g_rs_wanted = false;
            return;
        }
    }
    g_rs_wanted = false;
    g_rs_in_flight = true;
    g_rs_flight_sent = g_rs_last_forward;
    g_rs_flight_replied.clear();
    snprintf(text, sizeof text, "resync offer f%d (%u bytes, %u units in the image)", frame, (unsigned)payload.size(), units);
    probe_log(text);
}

// After the pump, every presented frame: the host's replies and offers, the other machines' pending offer.
static void resync_step(sDevil4Main* main, SimCtx& ctx, bool host, int window, int input_players)
{
    if (!g_rs_enabled) {
        return;
    }
    if (host) {
        net_link::Reply reply;
        while (net_link::take_reply(reply)) {
            if (!g_rs_in_flight || reply.id != g_rs_flight_id ||
                std::find(g_rs_flight_replied.begin(), g_rs_flight_replied.end(), reply.from) != g_rs_flight_replied.end()) {
                continue;   // another flight's, or a peer's second answer
            }
            g_rs_flight_replied.push_back(reply.from);
            if (reply.status == net_link::Status::Refused) {
                ++g_rs_refused;
                g_rs_last_refusal = resync_refusal_text(reply.value);
                g_rs_wait_until = g_rs_last_forward + kResyncRefusedWait;
            } else {
                if (reply.status == net_link::Status::Applied) {
                    ++g_rs_count;
                    g_rs_last_applied = g_rs_last_forward;
                } else {
                    ++g_rs_same;
                }
                g_rs_ignore_upto = std::max(g_rs_ignore_upto, (int)reply.value);
            }
            if (g_rs_flight_replied.size() >= g_rs_peers.size()) {
                g_rs_in_flight = false;
                g_rs_episode = false;
            }
        }
        if (g_rs_in_flight && g_rs_last_forward - g_rs_flight_sent > kResyncRetryFrames) {
            // a chunk or the reply was lost: again, with a newer frame
            g_rs_in_flight = false;
            g_rs_wanted = true;
        }
        if (!g_rs_start_sent && g_rs_last_forward >= kStartResyncFrame) {
            g_rs_start_sent = true;
            g_rs_wanted = true;
        }
        if (g_rs_wanted && !g_rs_in_flight && g_rs_last_forward >= g_rs_wait_until) {
            resync_offer(window);
        }
        return;
    }
    net_link::Offer offer;
    if (net_link::take_offer(offer)) {
        g_rs_offer = std::move(offer);
        g_rs_have_offer = true;
    }
    if (g_rs_have_offer && resync_take(main, ctx, window, input_players)) {
        g_rs_have_offer = false;
        g_rs_offer = net_link::Offer{};
        g_rs_episode = false;
    }
}

// A mismatch GekkoNet reported. true: expected (an earlier mismatch is being dealt with, or the frame predates a resync).
static bool resync_on_mismatch(int frame, bool host)
{
    if (!g_rs_enabled) {
        return false;
    }
    if (frame <= g_rs_ignore_upto || g_rs_episode) {
        ++g_rs_expected;
        return true;
    }
    g_rs_episode = true;
    if (host) {
        g_rs_wanted = true;
        // a resync that didn't hold (a difference the snapshot doesn't carry keeps coming back): each next one waits
        // twice as long, so it can't take the game's frame rate with it; a resync that held starts over
        g_rs_backoff = g_rs_last_forward - g_rs_last_applied < kResyncHeld
            ? std::min(kResyncMaxBackoff, std::max(kResyncMinBackoff, g_rs_backoff * 2)) : 0;
        g_rs_wait_until = std::max(g_rs_wait_until, g_rs_last_forward + g_rs_backoff);
    }
    return false;
}
#pragma endregion

// The game exe's IMAGE_FILE_LARGE_ADDRESS_AWARE: without it the process has 2 GB, and the snapshot's kept frames have to
// stay few (DevilMayCry4_DX9_laa.exe has the flag).
static bool large_address_aware()
{
    static const bool aware = [] {
        const uint8_t* base = (const uint8_t*)GetModuleHandleA(nullptr);
        const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
        return (nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) != 0;
    }();
    return aware;
}

static int g_heap_rollback_frames = 0;   // what begin_heap_snapshot was given
static int g_heap_resync_frames = 0;     // the heap records kept beyond it

static void begin_heap_snapshot(int rollback_frames)
{
    g_heap_rollback_frames = rollback_frames;
    g_heap_resync_frames = kResyncHeapFrames;
    if (g_heap_restore && !heap_snapshot::begin(rollback_frames + 4 + kResyncHeapFrames)) {
        spdlog::screen(fmt::format("netplay: heap snapshot unavailable ({}), restoring fields instead",
            heap_snapshot::stats().last_error), 0xFF4C4CFF);
    }
}

// A resync offer is the host's newest confirmed frame, so it reaches a guest about the one-way trip plus the rollback
// window after the guest's own newest frame: the guest must still keep it. 16 frames past the window cover a LAN and the
// usual internet; a long link (500 ms round trip: the offer arrives ~24 frames old) needs the one-way trip plus a margin,
// up to the raw saves and inputs the resync keeps (kResyncKeep). It only grows: shrinking would drop frames an offer on
// its way may name.
static void fit_heap_frames(int avg_ping_ms)
{
    if (!heap_snapshot::active() || avg_ping_ms <= 0 || !large_address_aware()) {
        return;   // a 2 GB process keeps the 16 (a 500 ms link then misses some resyncs instead of running out of memory)
    }
    const int one_way = (int)std::ceil(avg_ping_ms * 0.5f / (1000.0f / 60.0f));
    const int most = kResyncKeep - 4 - g_heap_rollback_frames;
    const int wanted = std::min(most, std::max(kResyncHeapFrames, one_way + 12));
    if (wanted <= g_heap_resync_frames) {
        return;
    }
    char text[96];
    snprintf(text, sizeof text, "heap frames kept %d -> %d (ping %d ms)", g_heap_rollback_frames + 4 + g_heap_resync_frames,
        g_heap_rollback_frames + 4 + wanted, avg_ping_ms);
    probe_log(text);
    g_heap_resync_frames = wanted;
    heap_snapshot::set_max_records(g_heap_rollback_frames + 4 + wanted);
}

// Shared event pump for both session types.
struct SessionPumpResult {
    int ticks = 0;
    // advances that moved the session forward (not rollback re-runs); a stress session makes
    // at most one of these per presented frame, so a demo cursor can be driven by it
    int forward_ticks = 0;
    int saves = 0;
    int loads = 0;
    bool rollback_broke = false;
    bool save_refused = false;
    // a restore was refused: the historical rollback Advances are discarded and only the final
    // forward Advance runs (a refused SAVE must not trigger that, the re-simulation continues)
    bool load_refused = false;
};
static SessionPumpResult pump_gekko_events(GekkoSession* session, sDevil4Main* main, SimCtx& ctx, int input_players);
#pragma endregion

#pragma region online_session
struct OnlineComponent : NetplayComponent {
    struct GekkoPlayer {
        int handle { 0 };
        uint16_t port { 0 };
        uint8_t local_delay { 2 };
        bool is_local { false };

        char address_cstr[MAX_PATH] {"127.0.0.1"};
    };

    int num_players = 2;
    uint8_t prediction_window = 8;

    // The control number the human on this machine plays. GekkoNet player i == coop control
    // number i: actors are added in control order, so handle == control == the input block
    // index inside GekkoAdvanceEvent::inputs.
    int local_control = 0;
    bool keyboard_owner_saved = false;
    int saved_keyboard_owner = -1;

    GekkoSession* session = nullptr;
    GekkoPlayer peers[MAX_PLAYERS] = {};

    // readout for draw_ui, updated in move()
    float frames_ahead = 0.0f;
    float ahead_average = 0.0f;   // frames_ahead, averaged (the time sync)
    int wait_cooldown = 0;
    int avg_ping_ms = 0;
    // The input delay from the ping (update_auto_delay); off (dev builds' Advanced): the Local delay typed there
    bool auto_delay = true;
    int auto_delay_lower_frames = 0;
    int auto_delay_frames = 0;    // presented frames of this session (its first second's ping is the sync's, skipped)
    int auto_delay_cooldown = 0;  // frames before the next raise
    int auto_delay_raise_frames = 0;
    int auto_delay_next_session = -1;   // a lower delay the ping allows, for the next session to start with (-1: none)
    uint32_t local_prev_on = 0;   // this controller's buttons at the last input taken (the presses and releases)

    // Set by the Connect button; the GekkoNet session itself only starts at the next stage
    // load (on_stage_start). A session running in the main menu saves menu states and
    // rollbacks across the stage transition, which is pure desync spam.
    bool connect_requested = false;
    // Deferred to on_frame: on_config_load runs while ModFramework is still constructing, so
    // g_framework (and the mods list get_coop_mod walks) is not usable yet. The first frame
    // is safe and precedes any stage load, so Coop::on_stage_start sees the right player_num.
    bool coop_prep_pending = false;
    bool lobby_pending = false;   // armed from the command line: the lobby opens at the first frame
    // What Connect opens: the panel's Host or Join (the host hands out the players), or Fixed (-netplay -plN: every
    // address given). The panel's choices are kept in the cfg; a command line's never are.
    lobby::Kind lobby_kind = lobby::Kind::Host;
    char join_address[64] = "127.0.0.1:7000";   // Join: the host's "ip:port"
    uint16_t host_port = 7000;                   // Host: the port the others join on
    bool armed_by_command_line = false;
    bool cfg_join = false;
    std::string cfg_join_address = "127.0.0.1:7000";
    uint16_t cfg_host_port = 7000;
    uint32_t roster_seen = 0;
    // -host -players <n> (test runs): the host starts the command line's stage for everyone once n players wait in the
    // Mission Menu
    int auto_start_players = 0;
    bool auto_started = false;
    int auto_start_character = -1;   // the menu's character from -character; -1: the start picker's
    // The code check (session_check): what differs from each guest's code (the host), or from the host's (a guest).
    // Index 0 on a guest is the host. Shown and logged; the host's Start waits only for every guest's list.
    struct CodeCheck {
        bool known = false;
        std::string seen;                 // the text compared last
        std::vector<std::string> differs;
    };
    CodeCheck code_check[lobby::kMaxPlayers];
    // The loose data files each machine's game loaded (sdk/LoadedFiles, Blob::Files): every machine sends its own and the
    // others' paths as its disk has them, and checks theirs against its disk. Detection only: shown and logged.
    struct FileCheck {
        bool known = false;
        std::vector<std::string> differs;
    };
    FileCheck file_check[lobby::kMaxPlayers];
    std::string files_sent;
    int files_refresh = 0;
    // The host's settings (session_settings): the host's text's hash (the host), the one in force here (a guest)
    uint32_t settings_hash = 0;
    std::string settings_sent;   // the host: the text sent last
    int settings_refresh = 0;    // the host: frames to the next look at its settings
    // a machine other than the host plays by the host's rules while the lobby is open; its own come back at Leave
    struct SavedRules {
        bool push = true, hits = false, players_first = true, dt_from_players = true;
        int character[coop::kMaxPlayers] = {};
    };
    SavedRules saved_rules{};
    bool rules_saved = false;
    // the host's start picker
    int start_kind = 1;        // 0 mission, 1 Bloody Palace
    int start_mission = 1;
    int start_floor = 1;
    int start_difficulty = 3;
    int start_character = 0;   // into draw_start_picker's characters / character_values
    uint16_t start_id = 0;
    bool peer_was_connected[lobby::kMaxPlayers] = {};   // the lobby log's connect / left lines
    // The start in force (Host / Join): a session starts only on the stage that start launched (the Mission Menu took
    // it: ArcadeMode::launches_taken past launch_mark), and the run is over once the players are back in the Mission
    // Menu after it (run_started): a stage someone starts alone afterwards is single player.
    lobby::Start last_start{};
    // From a start until its run is over (back in the Mission Menu, or leaving): every player's character as the start
    // carried them, on every machine; the panels' and the hellos' changes wait for the next start. A switch made during a
    // stage transition reached each machine at another time, and one spawned the other character.
    bool run_locked = false;
    int locked_pick = -1;   // this machine's character picked in the panel during a locked run (-1: none)
    uint32_t launch_mark = 0;
    bool run_started = false;
    // a guest: when the lobby lost the host (its own 2 s timeout); gone for good kHostGoneMs later
    uint64_t host_lost_at = 0;
    static constexpr uint64_t kHostGoneMs = 3000;

    // A guest whose host is gone: leave and go back to the Mission Menu. Outside the tick (on_frame).
    void check_host_gone() {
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
        spdlog::screen("netplay: the host left: back to the Mission Menu", 0xFF4C4CFF);
        leave(true);
    }
    static_assert(lobby::kMaxPlayers <= coop::kMaxPlayers, "the lobby's players index coop::players");

    OnlineComponent() {
        constexpr uint16_t default_port = 7000;
        for (size_t index = 0; index < MAX_PLAYERS; ++index) {
            peers[index].port = default_port + (uint16_t)index;
        }
        peers[0].is_local = true;
    }

    GekkoPlayer& get_local_player() {
        for (GekkoPlayer& player : peers) {
            if (player.is_local) {
                return player;
            }
        }
        assert(!"no local player set");
        return peers[0];
    }

    void start_session(uint8_t session_players, uint8_t session_prediction_window) override {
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

        GekkoConfig config {0};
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
            spdlog::screen(fmt::format("netplay: UDP port {} is already in use, connect cancelled",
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
    }

    void end_session() override {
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
        g_sim_speed_known = false;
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

    void before_move(sDevil4Main* main) override {
        if (session) {
            gekko_network_poll(session);
        }
    }

    // diagnostics: what one presented frame of online play costs (the stats line every 600 frames)
    struct FrameCost {
        double move_ms = 0.0, max_ms = 0.0, save_ms = 0.0, load_ms = 0.0, interval_ms = 0.0;
        int64_t last_start = 0;
        uint32_t frames = 0, ticks = 0, loads = 0;
    };
    static FrameCost& frame_cost() { static FrameCost c; return c; }
    struct FrameTimer {
        LARGE_INTEGER t0{};
        uint32_t serial0 = 0, saves0 = 0, loads0 = 0;
        FrameTimer() {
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
        ~FrameTimer() {
            LARGE_INTEGER t1;
            QueryPerformanceCounter(&t1);
            FrameCost& c = frame_cost();
            const double ms = qpc_ms(t0.QuadPart, t1.QuadPart);
            c.move_ms += ms;
            if (ms > c.max_ms) c.max_ms = ms;
            c.ticks += g_tick_serial - serial0;
            const heap_snapshot::Stats& hs = heap_snapshot::stats();
            if (hs.saves != saves0) c.save_ms += hs.last_save_ms;
            c.loads += hs.loads - loads0;
            if (hs.loads != loads0) c.load_ms += hs.last_load_ms;
            ++c.frames;
        }
    };

    // One presented frame of online play: submit the local pad, report desyncs, then run
    // whatever GekkoNet answers with (advances include rollback re-runs). The move loop only
    // dispatches this while a session exists; without one it ticks directly in
    // devil4_main_move_loop.
    void move(sDevil4Main* main) override {
#if defined(_DEBUG) || !defined(PUBLIC_BUILD)
        FrameTimer frame_timer;   // the cost line
#endif
        g_local_control = local_control;
        coop::online_view = (g_online_split || g_online_split_test) ? -1 : local_control;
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
                snprintf(text, sizeof text, "resyncs %u, already the same %u, refused %u (%s), mismatches after one %u, reseeds %u",
                    g_rs_count, g_rs_same, g_rs_refused, g_rs_last_refusal, g_rs_expected, g_reseeds);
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
        spdlog::screen(fmt::format(
            "net | P {:4.1f}ms PA {:4.1f}ms J {:4.1f}ms | S {:5.2f} R {:5.2f} KB/s | FA {:5.2f} | D {} W {} | RB {} avg {:.1f} max {} stalls {} | RS {} | pad{} {}",
            last_ping, netstats.avg_ping, netstats.jitter, netstats.kb_sent, netstats.kb_received,
            frames_ahead, peers[local_control].local_delay, prediction_window,
            rollback.total_count, rollback.avg_frames, rollback.max_frames, rollback.total_stalls, g_rs_count,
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
        static const char* const random_live = test_switch("DMC4_RANDOM_LIVE");
        if (random_live) {
            if (std::strcmp(random_live, "moves") == 0) {
                random_move_input(input, local_control);
            } else {
                random_online_input(input, local_control);
            }
        }
        {
            // Esc or this player's Start toggles this machine's netplay pause (the game's own never runs in a session); Esc
            // is taken off the game's keyboard state, so nothing else acts on it on this machine alone
            constexpr uint32_t kEsc = 0x8000000u;   // sKeyboard::mState word 0
            bool toggle = (input.mBtnTrg & kPadStart) != 0;
            if (sKeyboard* kb = *(sKeyboard**)0x00E559C0) {
                toggle |= (kb->mState.trg[0] & kEsc) != 0;
                for (uint32_t* part : {kb->mState.on, kb->mState.old, kb->mState.trg, kb->mState.release, kb->mState.change, kb->mState.rep}) {
                    part[0] &= ~kEsc;
                }
            }
            // Test switch DMC4_TEST_PAUSE=<frame>:<control>:<length>: that control presses Start once its machine has run
            // <frame>, and again <length> frames later
            static int test_frame = -1, test_control = -1, test_length = 0, test_presses = 0;
            static bool parsed = false;
            if (!parsed) {
                parsed = true;
                if (const char* v = test_switch("DMC4_TEST_PAUSE")) {
                    sscanf_s(v, "%d:%d:%d", &test_frame, &test_control, &test_length);
                }
            }
            if (test_frame >= 0 && local_control == test_control && test_presses < 2 &&
                g_rs_last_forward >= test_frame + test_presses * test_length) {
                toggle = true;
                ++test_presses;
                char text[64];
                snprintf(text, sizeof text, "test pause: Start at f%d", g_rs_last_forward);
                probe_log(text);
            }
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
                spdlog::screen(fmt::format("Paused by {}{}", who,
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
                spdlog::screen(fmt::format("DESYNC f{} now {:08X} was {:08X}", desync.frame, desync.local_checksum, desync.remote_checksum),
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
                spdlog::screen("online: a state save was refused; desyncs likely until the next stage",
                    0xFF4C4CFF);
            } else {
                // A restore refused: a unit appeared or vanished inside the window (a coop revive
                // respawn does exactly that). The ring states no longer match the live unit set;
                // desyncs from here are expected until the next stage restarts the session.
                spdlog::screen("online: restore refused inside the window; desyncs likely until the next stage",
                    0xFF4C4CFF);
            }
        }
    }

    void after_move(sDevil4Main* main) override {}

    void on_frame() override {
        if (coop_prep_pending) {
            coop_prep_pending = false;
            prepare_coop();
        }
        if (lobby_pending) {
            lobby_pending = false;
            if (!open_lobby()) {
                connect_requested = false;   // the port is taken: nothing to connect through
            }
            if (const char* v = test_switch("DMC4_TEST_RNG_SKEW")) {
                // test switch DMC4_TEST_RNG_SKEW=<n>:<player index>: that machine's random stream is thrown off before
                // the stage loads, as menus leave it on a real machine (on_stage_start's seed has to make it not matter)
                int n = 0, control = -1;
                sscanf_s(v, "%d:%d", &n, &control);
                if (control == local_control) {
                    uint32_t* mt = (uint32_t*)kMtRandom;
                    for (uint32_t i = 0; i < kMtRandomWords; ++i) {
                        mt[i] ^= (uint32_t)n * 2654435761u + i;
                    }
                    probe_log("test: this machine's random stream thrown off");
                }
            }
        }
        lobby_frame();
        check_host_gone();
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
    void update_auto_delay() {
        if (!auto_delay || !session || local_control < 0 || local_control >= MAX_PLAYERS || avg_ping_ms <= 0) {
            return;
        }
        if (auto_delay_cooldown > 0) {
            --auto_delay_cooldown;
        }
        if (++auto_delay_frames < 60) {
            return;
        }
        constexpr float kFrameMs = 1000.0f / 60.0f;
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

    bool session_wanted() const {
        if (!connect_requested) {
            return false;
        }
        if (lobby_kind == lobby::Kind::Fixed) {
            return true;   // the command line's own start (-arcade), every machine at once
        }
        return lobby::local() >= 0 && num_players >= 2 && ArcadeMode::launches_taken() != launch_mark;
    }

    // Player 1 is the start's character in Bloody Palace (player_types::set_player1 at the start); a stage where it
    // isn't can't play together: said on screen (uPlayer mPlayerID +0x1494: 0 Dante, 1 Nero).
    void check_start_character() const {
        const uintptr_t p1 = player_info::player(0);
        if (lobby_kind == lobby::Kind::Fixed || !last_start.bloody_palace || !p1) {
            return;
        }
        const bool want_nero = last_start.character >= 4;
        const bool nero = *(const uint32_t*)(p1 + 0x1494) == 1;
        if (nero == want_nero) {
            return;
        }
        char text[160];
        snprintf(text, sizeof text, "netplay: player 1 is %s here, but the start says %s: this stage won't play the same as the "
            "others'", nero ? "Nero" : "Dante", want_nero ? "Nero" : "Dante");
        spdlog::screen(text, 0xFF4C4CFF);
        probe_log(text);
    }

    void on_stage_start() override {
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

    void on_stage_end() override {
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
    void arm_from_command_line() {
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
            } else {
                lobby_kind = lobby::Kind::Join;
                strncpy_s(join_address, value, _TRUNCATE);
            }
            armed_by_command_line = true;
            lobby_pending = true;   // the session starts with the host's start for everyone, as from the panel
            ArcadeMode::hold_own_start(true);   // -arcade's own start would run before the lobby opens
            spdlog::screen(host_arg ? fmt::format("netplay: hosting on port {} (command line)", host_port)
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
            const int c = utility::get_argument(name);
            if (c > -1) {
                coop::players[control].character = c;
            }
        }
        if (highest < 0) {
            return;
        }
        if (local >= 0) {
            local_control = local;
        }
        g_online_split = utility::check_argument("-onlinesplit");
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
        spdlog::screen(fmt::format("netplay: armed from the command line, {} players, local {}",
            num_players, local_control), 0xFF9ACDFF);
    }

    // The online part of the Co-op panel (Coop::on_gui_frame draws the players and the rules above it).
    void draw_ui() override {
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
                    connect();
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
                    connect();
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
                leave(true);
            }
            ImGui::SameLine();
            gui::help_marker(_("Ends the session and closes the port. In a stage played together, this machine goes back "
                               "to the Mission Menu (a guest also does when the host leaves)"));
        }

        ImGui::Checkbox(_("Split screen online"), &g_online_split);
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
            ImGui::TreePop();
        }
#endif
    }

    // The online rows follow the Co-op panel's Players count while no lobby is open.
    // The code check: each guest's list against the host's (on the host), the host's against this one's (a guest).
    void check_code() {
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
                spdlog::screen(i == 0 ? fmt::format("netplay: your code differs from the host's: {}: the games can go out "
                                                    "of sync (see the lobby)", list)
                                      : fmt::format("netplay: {}'s code differs: {}: the games can go out of sync (see the "
                                                    "lobby)", who, list),
                    0xFF4CB4FF);
            }
        }
    }

    // Between sessions, every two seconds: this machine's files out, the others' checked against this disk.
    void check_files() {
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
                spdlog::screen(fmt::format("netplay: {} of the loose files differ from {}'s: the games can go out of sync "
                                           "where they're used (see the lobby)", f.differs.size(), who), 0xFF4CB4FF);
            }
        }
    }

    // The host: every guest's file list arrived and was checked (the command line's start waits for it, so the lobby has
    // said what differs before the stage loads).
    bool files_known() const {
        for (int i = 1; i < num_players && i < lobby::kMaxPlayers; ++i) {
            if (!file_check[i].known) {
                return false;
            }
        }
        return true;
    }

    // The host: every guest's code list arrived and was checked (differences don't hold the start: the lobby shows them).
    bool code_known() const {
        for (int i = 1; i < num_players && i < lobby::kMaxPlayers; ++i) {
            if (!code_check[i].known) {
                return false;
            }
        }
        return true;
    }

    // The host: its settings as they are now (Blob::Settings), sent when they changed.
    void refresh_host_settings() {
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
    void take_host_settings() {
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
            spdlog::screen(_("netplay: the host's settings couldn't be read here: the stage can't start"), 0xFF4C4CFF);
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
            spdlog::screen(fmt::format("netplay: you play by the host's settings ({} mods changed)", r.changed.size()),
                0xFF9ACDFF);
        }
        if (!r.refused.empty()) {
            spdlog::screen(fmt::format("netplay: {} of the host's settings didn't take here (the netplay log names them)",
                r.refused.size()), 0xFF4C4CFF);
        }
    }

    // The host: every guest plays by its settings as they are now.
    bool settings_ok() const {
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
    void draw_code_check() {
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
                               "build's files. The 4 GB patch of the exe doesn't count. The stage still starts, but the "
                               "games can go out of sync wherever the code differs. Nothing is sent: the one who differs gets the files themselves"));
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
    void take_roster() {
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
            spdlog::screen(fmt::format("netplay: you play player {} of {}", lobby::local() + 1, lobby::players()), 0xFF9ACDFF);
        }
    }

    void sync_player_count() {
        if (Coop* coop = get_coop_mod()) {
            num_players = std::clamp((int)coop->player_num, 2, (int)MAX_PLAYERS);
        }
        local_control = std::clamp(local_control, 0, num_players - 1);
    }

    void draw_start_picker() {
        static const char* kinds[] = {"Mission", "Bloody Palace"};
        static const char* difficulties[] = {"Human", "Devil Hunter", "Son of Sparda", "Dante Must Die",
            "Legendary Dark Knight", "Heaven or Hell", "Hell and Hell"};
        static const char* characters[] = {"Nero", "Dante", "Super Nero", "Super Dante"};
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
        ImGui::SetNextItemWidth(Mod::sameLineItemWidth);
        ImGui::Combo(_("Player 1 as"), &start_character, characters, IM_ARRAYSIZE(characters));
        ImGui::SameLine();
        gui::help_marker(_("Your character (players 2-4 pick theirs above)"));
        bool everyone_ready = lobby::all_connected();
        for (int i = 0; i < num_players; ++i) {
            if (i != local_control && lobby::peer(i).where != lobby::Where::MissionMenu) {
                everyone_ready = false;
            }
        }
        const bool here_in_menu = mission_menu::in_mission_menu();
        const bool can_start = lobby::all_connected() && code_known() && settings_ok() && everyone_ready && here_in_menu;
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
    }

    // Opens the lobby. The session waits for the host's start for everyone (do_start), on every machine at once.
    void connect() {
        open_lobby();
    }

    // The lobby (Lobby.hpp): opened by Open the lobby / Join (or the command line), closed by Leave; between stages it
    // keeps the port.
    bool open_lobby() {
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
            spdlog::screen("netplay: the Mission Menu can't be watched: Start for everyone won't see who is there", 0xFF4C4CFF);
        }
        if (!lobby::open(cfg)) {
            spdlog::screen(lobby_kind == lobby::Kind::Join ? fmt::format("netplay: no free UDP port from {}", cfg.port)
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
            saved_rules.push = coop_pvp::push;
            saved_rules.hits = coop_pvp::hits;
            saved_rules.players_first = coop_pvp::players_first;
            saved_rules.dt_from_players = coop_pvp::dt_from_players;
            for (int i = 0; i < coop::kMaxPlayers; ++i) {
                saved_rules.character[i] = coop::players[i].character;
            }
        }
        return true;
    }

    // The host: the start picker's stage, for every machine. false: not yet (the settings changed since the others took
    // them: they go out first).
    bool start_for_everyone() {
        const uint32_t sent = settings_hash;
        refresh_host_settings();
        if (settings_hash != sent) {
            spdlog::screen(_("netplay: your settings changed: they go to the others first, then the stage can start"),
                0xFF9ACDFF);
            return false;
        }
        static const int character_values[] = {4, 0, 6, 2};   // the Mission Menu's, for the picker's characters
        lobby::Start s;
        s.id = ++start_id;
        s.bloody_palace = start_kind == 1;
        s.difficulty = (uint8_t)start_difficulty;
        s.mission = (int16_t)start_mission;
        s.floor = (int16_t)start_floor;
        s.character = (uint8_t)(auto_start_character >= 0 ? auto_start_character
            : character_values[std::clamp(start_character, 0, (int)IM_ARRAYSIZE(character_values) - 1)]);
        for (int i = 0; i < 4 && i < coop::kMaxPlayers; ++i) {
            s.characters[i] = (uint8_t)coop::players[i].character;
        }
        s.rules = lobby::kStartRules | (coop_pvp::push ? lobby::kStartPush : 0) | (coop_pvp::hits ? lobby::kStartHits : 0) |
            (coop_pvp::players_first ? lobby::kStartPlayersFirst : 0) |
            (coop_pvp::dt_from_players ? lobby::kStartDtFromPlayers : 0);
        lobby::start(s);
        do_start(s);
        return true;
    }

    // Every machine, the host's start in hand: the Mission Menu launches it and the session starts at that stage's load
    // (where CoopOnline::on_stage_start seeds the random stream the same on every machine).
    void do_start(const lobby::Start& s) {
        g_rng_salt = mix32((uint32_t)s.id << 16 ^ (uint32_t)(uint16_t)s.mission << 8 ^ (uint32_t)(uint16_t)s.floor);
        if (!lobby::host()) {
            std::string host_save;
            const bool have = lobby::host_blob(lobby::Blob::Save, host_save);
            const bool applied = have && session_save::apply(host_save);
            probe_log(applied ? "lobby: playing with the host's save" : have ? "lobby: the host's save didn't fit, playing with this one's"
                                                                             : "lobby: the host's save hasn't arrived, playing with this one's");
            if (!applied) {
                spdlog::screen(_("netplay: the host's save data hasn't arrived: the players may not match"), 0xFF4C4CFF);
            }
        }
        for (int i = 1; i < 4 && i < coop::kMaxPlayers; ++i) {
            coop::players[i].character = s.characters[i] <= 1 ? s.characters[i] : 0;
        }
        coop::forget_carry();
        if (!lobby::host() && (s.rules & lobby::kStartRules)) {
            // the rules the host started with (the rules message may be a second behind), fixed for the run
            set_pvp_rules((s.rules & lobby::kStartPush) != 0, (s.rules & lobby::kStartHits) != 0,
                (s.rules & lobby::kStartPlayersFirst) != 0, (s.rules & lobby::kStartDtFromPlayers) != 0);
        }
        run_locked = true;
        ArcadeMode::Launch launch;
        launch.difficulty = s.difficulty;
        launch.mission = s.mission;
        launch.bp_floor = s.bloody_palace ? s.floor : 0;
        launch.character = s.character;
        if (!ArcadeMode::arm_launch(launch)) {
            spdlog::screen("netplay: the Mission Menu's start couldn't be hooked", 0xFF4C4CFF);
            return;
        }
        connect_requested = true;
        coop_prep_pending = true;
        last_start = s;
        launch_mark = ArcadeMode::launches_taken();
        run_started = false;
        player_types::set_player1(s.bloody_palace ? (s.character >= 4 ? player_types::kNero : player_types::kDante) : -1);
        char text[120];
        snprintf(text, sizeof text, "lobby start %u: %s %d, difficulty %d, player 1 as %d", (unsigned)s.id,
            s.bloody_palace ? "Bloody Palace floor" : "mission", s.bloody_palace ? s.floor : s.mission, s.difficulty,
            s.character);
        probe_log(text);
    }

    // to_menu: in a stage played together (a session or the start for everyone), go back to the Mission Menu after
    // Test switch DMC4_TEST_RESTART: back to the Mission Menu, the lobby kept, and the command line's start once more.
    void test_restart() {
        auto_started = false;
        g_to_mission_menu = true;
    }

    void leave(bool to_menu = false) {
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
        if (to_menu && (session || connect_requested)) {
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
        player_types::set_player1(-1);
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
            coop_pvp::push = saved_rules.push;
            if (coop_pvp::hits != saved_rules.hits) {
                coop_pvp::hits = saved_rules.hits;
                coop_pvp::retry();
            }
            coop_pvp::players_first = saved_rules.players_first;
            coop_pvp::dt_from_players = saved_rules.dt_from_players;
            for (int i = 0; i < coop::kMaxPlayers; ++i) {
                coop::players[i].character = saved_rules.character[i];
            }
        }
    }

    // Every frame, in menus too: this machine's hello, the host's rules out, or in.
    void lobby_frame() {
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
            player_types::set_player1(-1);
            probe_log("lobby: back in the Mission Menu: the run played together is over");
        }
        const lobby::Where where = mission_menu::in_mission_menu() ? lobby::Where::MissionMenu
            : player_info::player(0) ? lobby::Where::Stage : lobby::Where::Elsewhere;
        if (run_locked) {
            for (int i = 1; i < 4 && i < coop::kMaxPlayers; ++i) {
                const int want = last_start.characters[i] <= 1 ? last_start.characters[i] : 0;
                if (coop::players[i].character != want) {
                    if (i == local_control) {
                        locked_pick = coop::players[i].character;   // the panel's change: sent for the next start
                    }
                    coop::players[i].character = want;
                }
            }
        }
        lobby::set_self((uint8_t)(run_locked && locked_pick >= 0 ? locked_pick : coop::players[local_control].character), where);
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
                code_known() && settings_ok() && files_known() && mission_menu::in_mission_menu()) {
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
                    spdlog::screen(fmt::format("netplay: {} {}", i == 0 ? std::string("the host") : fmt::format("player {}", i + 1),
                        p.connected ? (p.build == lobby::build_id() ? "is here" : "is here, with another build of dmc4_hook")
                                    : "left"), p.connected && p.build == lobby::build_id() ? 0xFF9ACDFF : 0xFF4C4CFF);
                    char text[120];
                    snprintf(text, sizeof text, "lobby: player %d %s (build %s, where %d, character %d)", i + 1,
                        p.connected ? "connected" : "left", p.build == lobby::build_id() ? "same" : "other", (int)p.where,
                        (int)p.character);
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
                    coop::players[i].character = lobby::peer(i).character;
                }
                r.character[i] = (uint8_t)coop::players[i].character;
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
                coop::players[i].character = r.character[i];
            }
        }
        if (!run_locked && !session) {
            // fixed during a run: every machine would take a change on another frame
            set_pvp_rules(r.push != 0, r.hits != 0, r.players_first != 0, r.dt_from_players != 0);
        }
    }

    static void set_pvp_rules(bool push, bool hits, bool players_first, bool dt_from_players) {
        coop_pvp::push = push;
        if (coop_pvp::hits != hits) {
            coop_pvp::hits = hits;
            coop_pvp::retry();
        }
        coop_pvp::players_first = players_first;
        coop_pvp::dt_from_players = dt_from_players;
    }

    GekkoSession* get_session() override { return session; }

  private:
    // Coop side of online play: control count and mod on, so Coop::on_stage_start spawns the
    // extra players at the stage load. Cheap and idempotent; also run at Connect click time,
    // so arming in the main menu is enough for the stage to spawn the players.
    void prepare_coop() {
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
            spdlog::screen("online coop needs the Coop mod registered", 0xFF4C4CFF);
        }
    }
};
#pragma endregion

#pragma region sim_debug
// GekkoNet allocates state_size bytes per saved frame (GekkoLib/src/storage.cpp:16) and hands the
// save event a pointer to the ring entry's state_len (GekkoLib/src/event.cpp:248), which the load
// event also reads as the packed length (event.cpp:232). Writing the packed length back is what
// the load needs, but it also means *state_len stops being the capacity: the ring slot is reused
// check_distance + 2 frames later and would then report the previous frame's shrunk length. The
// capacity has to come from the session config, never from *state_len.

// Desync diagnostics (debug builds only). GekkoNet reports a desync as two CRCs: the ring entry's
// current checksum and the one it recorded in _checksum_history. A frame number is saved more
// than once per presented frame - UpdateRecording (stress_session.cpp:155) issues
// AddStateSaveEvent(current - 1, _replay.PendingState()) next to the ring saves - so keying the
// copies by frame number diffs two saves that were never the two sides of the comparison. Keep
// the bytes of the most recent saves and diff the pair whose checksums are the two the event
// names. Dev builds keep them too (two Release instances over loopback).
#if defined(_DEBUG) || !defined(PUBLIC_BUILD)
// One presented frame re-saves check_distance frames, and a frame's checksum is only compared
// check_distance frames later, so the ring of recent samples has to stay wider than that
// (one eviction window is enough); at the worst-case state size kDesyncSampleSlots samples
// are a few MiB of heap, which is fine for a debug stress test.

// Field naming does not live in this file: netdump_tool decodes the same packs with field tables
// that static_assert against BattleSnapshot.hpp and re-validates the walk against the bytes
// (motion_count / joint_count read from the pack must land on the file size), so it names the exact
// field and prints both sides' values. All this file does is keep the recent packs and hand the
// pair the desync event names to the dump writer.
constexpr int kDesyncSampleSlots = 20;   // the pair an event names is check_distance + 2 frames
                                         // apart; 16 is how far back the first-desync history flush reaches

struct DesyncSample {
    int frame;
    uint32_t checksum;
    std::vector<unsigned char> bytes;
};
static std::vector<DesyncSample> g_desync_samples;
static int g_dump_count = 0;             // netdump files written this process
static constexpr int kDumpLimit = 256;   // desync-every-frame otherwise floods disk
static bool g_dumped_history = false;    // the first desync also flushes the save window


static void reset_desync_diff()
{
    g_desync_samples.clear();
    g_dump_count = 0;
    g_dumped_history = false;
}

static void note_saved_state(int frame, uint32_t checksum, const unsigned char* bytes, uint32_t len)
{
    DesyncSample sample{ frame, checksum, std::vector<unsigned char>{} };
    sample.bytes.assign(bytes, bytes + len);
    g_desync_samples.push_back(std::move(sample));
    if ((int)g_desync_samples.size() > kDesyncSampleSlots) {
        g_desync_samples.erase(g_desync_samples.begin());
    }
}

// Cross-machine state dumps. GekkoNet only exchanges checksums, so the peer's bytes never
// reach this process; instead each machine flushes the saves that produced the two checksums
// the desync event names (note_saved_state keeps the most recent ones) into
// netdump\\f<frame>_c<checksum>.bin. The checksum that matches across the two machines names
// the same pack; the two files with the same frame and different checksums are the desync
// pair - netdump_tool diff names the field and decodes both values; netdump_tool scan pairs them.
// On the FIRST desync of a session the whole recent save window is also flushed, so the first
// diverging frame can be found by pairing the two machines' files for f<N>-1 .. f<N>.
// Bytes are kept in debug and dev builds (note_saved_state), so dumps need such a build on both
// machines with the same state layout.
static void dump_sample(const DesyncSample& sample)
{
    char name[MAX_PATH];
    sprintf_s(name, "netdump\\f%d_c%08X.bin", sample.frame, sample.checksum);
    FILE* f = nullptr;
    if (fopen_s(&f, name, "wb") != 0 || !f) {
        spdlog::screen(fmt::format("netdump: failed to open {}", name), 0xFF4C4CFF);
        return;
    }
    const size_t written = std::fwrite(sample.bytes.data(), 1, sample.bytes.size(), f);
    std::fclose(f);
    ++g_dump_count;
    spdlog::screen(fmt::format("netdump: {} ({} of {} bytes)", name, written,
        sample.bytes.size()), 0xFF9ACDFF);
}

static void dump_desync_states(int frame, uint32_t local, uint32_t remote)
{
    if (g_dump_count >= kDumpLimit) {
        return;
    }
    CreateDirectoryA("netdump", NULL);
    const int window_begin = g_dumped_history ? frame : frame - 16;
    for (const DesyncSample& sample : g_desync_samples) {
        if (sample.frame < window_begin) {
            continue;
        }
        if (sample.frame == frame && sample.checksum != local && sample.checksum != remote) {
            continue;
        }
        dump_sample(sample);
    }
    g_dumped_history = true;
}
#else
static inline void reset_desync_diff() {}
static inline void note_saved_state(int frame, uint32_t checksum, const unsigned char* bytes, uint32_t len) {}
static inline void dump_desync_states(int frame, uint32_t local, uint32_t remote) {}
#endif

// Restore has to be the exact inverse of capture. Pack what a load just applied and compare it
// with the bytes that were loaded: a mismatch is the snapshot's own bug (capture and apply
// disagreeing about a field), while a clean round trip means a DESYNC can only come from the
// tick not reproducing a field. Debug builds only; the static buffers are an 8 MiB wire scratch
// plus one ~4 MiB snapshot.
#ifdef _DEBUG
static void verify_restore_roundtrip(sDevil4Main* main, const unsigned char* loaded, uint32_t loaded_len, uint64_t sim_time)
{
    static netplay_snapshot::BattleSnapshot again{};
    static unsigned char scratch[netplay_snapshot::kWireScratchBytes];
    const char* reason = nullptr;
    if (!netplay_snapshot::capture_battle(main, sim_time, again, reason)) {
        spdlog::screen(fmt::format("restore round trip: capture failed: {}", reason), 0xFF4C4CFF);
        return;
    }
    uint32_t written = 0;
    if (!netplay_snapshot::pack_into(scratch, netplay_snapshot::state_bytes(), written, again, reason)) {
        spdlog::screen(fmt::format("restore round trip: pack failed: {}", reason), 0xFF4C4CFF);
        return;
    }
    const uint32_t len = loaded_len < written ? loaded_len : written;
    uint32_t first_diff = len, differs = 0;
    for (uint32_t i = 0; i < len; ++i) {
        if (loaded[i] != scratch[i]) {
            if (first_diff == len) {
                first_diff = i;
            }
            ++differs;
        }
    }
    if (first_diff == len) {
        if (loaded_len != written) {
            spdlog::screen(fmt::format("RESTORE not lossless: {} bytes loaded, {} captured",
                loaded_len, written), 0xFF4C4CFF);
        }
        return;
    }
    spdlog::screen(fmt::format("RESTORE not lossless at {:#X}: applied {:02X} captured {:02X}, {} of {} bytes",
        first_diff, loaded[first_diff], scratch[first_diff], differs, len), 0xFF4C4CFF);
    spdlog::error("netplay: restore is not the inverse of capture at byte {}", first_diff);
}
#else
static inline void verify_restore_roundtrip(sDevil4Main* main, const unsigned char* loaded, uint32_t loaded_len, uint64_t sim_time) {}
#endif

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
        enabled = test_switch("DMC4_RNG_TRACE") != nullptr ? 1 : 0;
    }
    return enabled != 0;
}

static void call_tail_system(void* system, size_t slot_bytes, const char* name)
{
    const int32_t before = mt_random_mti();
    call_system(system, slot_bytes);
    const int32_t after = mt_random_mti();
    if (before != after && rng_trace_enabled()) {
        spdlog::screen(fmt::format("rng tail {}: mti {} -> {}", name, before, after), 0xFF9ACDFF);
    }
}


// A camera counts its shake units (uDevilCamera +0x270) and takes no new one at 8 (vibReq 0x531B60 / 0x531A80, vib2Req
// 0x531AF0); each request counts on its camera, but the unit's destructor (uVegasControl 0x8A9EA8) takes one off
// sMediator::mpCamera, whichever camera is current when the unit is deleted. In co-op that is often another player's, so
// the counts drift, differently on each machine, and a request skipped on one machine and not the other (its spawn draws
// from the random stream) splits the games. Under netplay the cap is off: the counts are kept but never read; the cap
// only limits screen shake. With DMC4_SHAKE_LOG's hooks on 0x531A80 / 0x531AF0 the first two immediates live in their
// trampolines, so the cap stays on for those two there (diagnostics only).
static void shake_cap(bool on)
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
static bool local_pause_wanted()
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

static void run_tail_simulation(sDevil4Main* main)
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


// Restoring the same bytes twice and running one tick from each must produce the same bytes. When
// it does not, the tick reads something the snapshot does not carry: the first differing offset
// names the field, and no amount of GekkoNet frame bookkeeping is involved. Runs at most 10 times
// per process.
#ifdef _DEBUG
static void probe_tick_determinism(sDevil4Main* main, const netplay_snapshot::BattleSnapshot& state, SimCtx& ctx)
{
    if (!g_tick_probe_enabled) {
        return;   // the extra ticks mutate globals the snapshot does not carry; off by default
    }
    static int runs = 0;
    if (runs >= 10) {
        return;
    }
    // the first loads are calm; after those, only a crowded state is worth probing
    if (runs >= 2 && state.enemy_count < 2) {
        return;
    }
    ++runs;
    static netplay_snapshot::BattleSnapshot pass_state[2];
    static unsigned char bytes[2][netplay_snapshot::kWireScratchBytes];
    uint32_t len[2] = {0, 0};
    const char* reason = nullptr;
    // The tick reads the pad and the game consumes its trg bits, so both passes must start from the
    // same input or the probe compares two different inputs. NetplayInputInfo's buttons +
    // sticks; the trigger bytes stay zero, identical on both passes.
    NetplayInputInfo pad_record {};
    unsigned char* pad_bytes = (unsigned char*)&pad_record;
    if (sDevil4Pad* pad = *(sDevil4Pad**)netplay_snapshot::kGamePadAddress) {   // sDevil4Pad::mpInstance
        const cPadInfo& info = pad->mPadInfo[0];
        const uint32_t buttons[4] = {info.mBtn.on, info.mBtn.trg, info.mBtn.rel, info.mBtn.rep};
        std::memcpy(pad_bytes, buttons, sizeof buttons);
        std::memcpy(pad_bytes + 16, &info.mAnlg[0], 16);
    }
    for (int pass = 0; pass < 2; ++pass) {
        apply_recorded_input(pad_bytes);
        ctx.g_simTimeUs = state.timing.sim_time_us;
        if (!netplay_snapshot::restore_battle(main, state, ctx.g_simTimeUs, reason)) {
            spdlog::screen(fmt::format("tick determinism probe: restore failed: {}", reason), 0xFF4C4CFF);
            return;
        }
        pin_tick_rng_from_live();
        run_simulation_tick(main, nullptr, ctx);
        if (!netplay_snapshot::capture_battle(main, ctx.g_simTimeUs, pass_state[pass], reason)) {
            spdlog::screen(fmt::format("tick determinism probe: capture failed: {}", reason), 0xFF4C4CFF);
            return;
        }
        for (uint32_t i = 0; i < pass_state[pass].enemy_count; ++i) {
            netplay_snapshot::scrub_scratch_gate(pass_state[pass].enemies[i].gate);
        }
        netplay_snapshot::scrub_scratch_camera(pass_state[pass].camera);
        // same scrub set the save checksum applies, so the probe does not report differences
        // the checksum never sees (per-process continue_words, inactive-slot blocks, camera)
        netplay_snapshot::scrub_desync_noise(pass_state[pass]);
        if (!netplay_snapshot::pack_into(bytes[pass], netplay_snapshot::kWireScratchBytes, len[pass],
                pass_state[pass], reason)) {
            spdlog::screen(fmt::format("tick determinism probe: capture failed: {}", reason), 0xFF4C4CFF);
            return;
        }
    }
    const uint32_t common = len[0] < len[1] ? len[0] : len[1];
    uint32_t first_diff = common, differs = 0;
    for (uint32_t i = 0; i < common; ++i) {
        if (bytes[0][i] != bytes[1][i]) {
            if (first_diff == common) {
                first_diff = i;
            }
            ++differs;
        }
    }
    if (first_diff == common && len[0] == len[1]) {
        spdlog::screen("tick determinism probe: two ticks from the same state agree",
            0xFF9ACDFF);
    } else if (first_diff == common) {
        spdlog::screen(fmt::format("tick determinism probe: lengths {} vs {}", len[0], len[1]),
            0xFF4C4CFF);
    } else {
        spdlog::screen(fmt::format("TICK not a function of state at {:#X}: {:02X} vs {:02X}, {} of {} bytes",
            first_diff, bytes[0][first_diff], bytes[1][first_diff], differs, common), 0xFF4C4CFF);
        spdlog::error("netplay: tick diverges from an identical restored state at byte {}", first_diff);
    }
}
#else
static inline void probe_tick_determinism(sDevil4Main*, const netplay_snapshot::BattleSnapshot&, SimCtx&) {}
#endif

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
    spdlog::screen(fmt::format("netplay env: mxcsr {:08X} x87 {:04X}",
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
        spdlog::screen(fmt::format(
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

#pragma region stress_session
// ---------------------------------------------------------------- stress session
//
// GekkoNet's StressSession needs no peers: every frame it rewinds the simulation by
// `check_distance` frames, re-runs it with the inputs recorded for those frames, and
// compares the checksum of the re-run state against the checksum recorded when the
// frame first ran (GekkoLib/src/stress_session.cpp:184 CheckForDesyncs). A mismatch
// raises GekkoDesyncDetected. That is the in-game test for BattleSnapshot: save/load
// has to put the battle back bit for bit, and whatever the snapshot misses shows up
// as a desync at the frame where the re-run first diverged.

static sDevil4Pad* game_pad()
{
    return *(sDevil4Pad**)netplay_snapshot::kGamePadAddress;
}

static void fill_live_input(NetplayInputInfo& input, sDevil4Pad* pad)
{
    input = {};
    if (pad) {
        const cPadInfo& info = pad->mPadInfo[0];
        input.mBtnOn = info.mBtn.on;
        input.mBtnTrg = info.mBtn.trg;
        input.mBtnRel = info.mBtn.rel;
        input.mBtnRep = info.mBtn.rep;
        input.mAnlgX = info.mAnlg[0].x;
        input.mAnlgY = info.mAnlg[0].y;
        input.mAnlgRX = info.mAnlg[1].x;
        input.mAnlgRY = info.mAnlg[1].y;
        // the raw trigger bytes: mPress.L2/R2 are derived from these, and they must travel
        // because the recorded mPress is re-derived per tick on every machine (see v3 note)
        const PAD_DATA& raw = pad->mPad[0].field10_0x15c;
        input.mTrgL = raw.Lz;
        input.mTrgR = raw.Rz;
    }
}

// Control i's pad: CoopPads' stand-in for players 2-4 (and player 1 with an XInput pad
// picked), the game's pad for control 0. Without coop only control 0 exists.
static sDevil4Pad* netplay_pad_for(int control)
{
    if (control == 0) {
        Coop* coop = get_coop_mod();
        if (coop && coop->mod_enabled && coop::players[0].xinput >= 0) {
            return coop_pads::pad_for(0);
        }
        return game_pad();
    }
    Coop* coop = get_coop_mod();
    return coop && coop->mod_enabled ? coop_pads::pad_for(control) : nullptr;
}

static void fill_live_input_control(NetplayInputInfo& input, int control)
{
    fill_live_input(input, netplay_pad_for(control));
}

// The game reads sDevil4Pad inside the tick, so a re-simulated tick has to see the input
// that was recorded for its own frame (GekkoAdvanceEvent::inputs), not whatever the player
// happens to be holding while the session rolls back.
static void write_input_to_pad(const NetplayInputInfo& recorded, sDevil4Pad* pad)
{
    if (!pad) {
        return;
    }
    cPadInfo& info = pad->mPadInfo[0];
    info.mBtn.on = recorded.mBtnOn;
    info.mBtn.trg = recorded.mBtnTrg;
    info.mBtn.rel = recorded.mBtnRel;
    info.mBtn.rep = recorded.mBtnRep;
    info.mAnlg[0].x = recorded.mAnlgX;
    info.mAnlg[0].y = recorded.mAnlgY;
    info.mAnlg[1].x = recorded.mAnlgRX;
    info.mAnlg[1].y = recorded.mAnlgRY;
    // mPress re-derived from the recorded bits + triggers with fill_stand_in's rule, so the
    // tick sees identical values on every machine no matter what each machine's own pad
    // update wrote here this frame (cPeripheral::update memcpy's this block per tick).
    kPressInfo& p = info.mPress;
    p.L2 = recorded.mTrgL * 0.0039215689f;
    p.R2 = recorded.mTrgR * 0.0039215689f;
    const auto on = [held = recorded.mBtnOn](uint32_t bit) { return (held & bit) ? 1.0f : 0.0f; };
    p.Lup = on(0x10);
    p.Lright = on(0x20);
    p.Ldown = on(0x40);
    p.Lleft = on(0x80);
    p.Rup = on(0x1000);
    p.Rright = on(0x2000);
    p.Rdown = on(0x4000);
    p.Rleft = on(0x8000);
    p.L1 = on(0x100);
    p.R1 = on(0x200);
    p.Select = on(0x1);
    p.L3 = on(0x2);
    p.R3 = on(0x4);
}

static void apply_recorded_input(const unsigned char* inputs)
{
    if (!inputs) {
        return;
    }
    write_input_to_pad(*(const NetplayInputInfo*)inputs, game_pad());
    net_input::apply(0, mod_input_of(*(const NetplayInputInfo*)inputs));
}

// Online: every player's recorded input goes to their own control's pad. Control 0's also goes to the game's own pad when
// it plays on another: the game's menus read that one, and on each machine it otherwise holds whatever that machine's
// hardware or co-op settings put there.
static void apply_recorded_input_control(const NetplayInputInfo& recorded, int control)
{
    sDevil4Pad* pad = netplay_pad_for(control);
    write_input_to_pad(recorded, pad);
    net_input::apply(control, mod_input_of(recorded));
    if (control == 0 && game_pad() && game_pad() != pad) {
        write_input_to_pad(recorded, game_pad());
    }
}

static Coop* get_coop_mod()
{
    if (!g_framework) {
        return nullptr;   // ModFramework is still constructing (on_config_load runs inside it)
    }
    for (const auto& mod : g_framework->get_mods().get()->get_mods()) {
        if (mod->get_mod_name() == "Coop") {
            return static_cast<Coop*>(mod.get());
        }
    }
    return nullptr;
}

#define DEMO_FILENAME "inputs.demo"

// The stress session rewinds check_distance frames per presented frame; each stored rollback
// state is ~4 MiB and the rewind has to stay well inside the 128-frame input ring
// (InputBuffer::DEFAULT_BUFF_SIZE), so the UI clamps the distance.
static constexpr int kMaxCheckDistance = 64;

// Owns the in-game rollback verification session: GekkoNet's StressSession re-runs
// check_distance frames per presented frame and raises GekkoDesyncDetected when a re-run
// diverges. Also carries the demo record/playback path (-demorec / -demoplay), which
// bypasses the session and ticks straight from the recorded input stream.
struct StressTestComponent : NetplayComponent {
    GekkoSession* session = nullptr;

    int check_distance = 8;   // frames between rewind-and-replay verifications
    int local_delay = 0;
    bool failed = false;      // the session gave up: pack refused or unrestorable every frame
    uint32_t desyncs = 0;
    int restart_streak = 0;   // consecutive fresh-session restarts
    static constexpr int kRestartLimit = 8;

    // demo recording / playback (-demorec / -demoplay)
    bool recording_demo = false;
    bool playback_demo = false;
    bool demo_loaded = false;
    // -stressdemo: a regular stress session whose local input comes from inputs.demo instead of
    // the live pad. Unlike -demoplay this keeps the session, so the stage seed / RNG pin and the
    // rollback verification all run unchanged; only the submitted record's source differs.
    bool demo_stress = false;
    bool demo_exhausted = false;   // the demo ran out; neutral inputs from here on, reported once
    size_t demo_cursor = 0;
    std::vector<NetplayInputInfo> demo_inputs;

    void start_session(uint8_t num_players, uint8_t prediction_window) override;
    void end_session() override;
    void move(sDevil4Main* main) override;
    void after_move(sDevil4Main* main) override;
    void draw_ui() override;
    void on_stage_start() override;
    void on_config_load(const utility::Config& cfg) override;
    void on_config_save(utility::Config& cfg) override;
    
    GekkoSession* get_session() override { return session; }

  private:
    void load_demo();
    void record_frame(sDevil4Main* main, SimCtx& ctx);
    void play_frame(sDevil4Main* main, SimCtx& ctx);
};

void StressTestComponent::start_session(uint8_t num_players, uint8_t prediction_window)
{
    assert(ctx && "Sim context not set!");
    const uint32_t state_size = netplay_snapshot::state_bytes();
    if (state_size == 0) {
        spdlog::error("netplay: snapshot format outgrew its scratch, refusing a stress session");
        failed = true;
        return;
    }

    GekkoSession* new_session = nullptr;
    if (!gekko_create(&new_session, GekkoSessionType::GekkoStressSession)) {
        spdlog::error("netplay: gekko_create(GekkoStressSession) failed");
        failed = true;
        return;
    }

    GekkoConfig config{};
    config.num_players = 1;
    config.input_size = (unsigned int)sizeof(NetplayInputInfo);
    config.state_size = state_size;
    // the reopened session's first save captures the live stream; the stage pin (when this is a
    // stage start) is re-taken by CoopOnline::on_stage_start after this returns
    g_tick_rng_fresh = false;
    reset_desync_diff();
    config.check_distance = (unsigned int)(check_distance < 2 ? 2
        : (check_distance > kMaxCheckDistance ? kMaxCheckDistance : check_distance));
    config.desync_detection = true;
    gekko_start(new_session, &config);

    for (int player = 0; player < (int)config.num_players; ++player) {
        if (gekko_add_actor(new_session, GekkoLocalPlayer, nullptr) < 0) {
            spdlog::error(fmt::format("netplay: gekko_add_actor failed for player {}", player));
            gekko_destroy(&new_session);
            failed = true;
            return;
        }
        if (local_delay > 0) {
            gekko_set_local_delay(new_session, player, (unsigned char)local_delay);
        }
    }
    // No input prediction: the stress test then measures the snapshot alone, and a
    // misprediction cannot masquerade as a desync.
    gekko_set_input_prediction_window(new_session, 0);

    session = new_session;
    begin_heap_snapshot((int)config.check_distance);
    netplay_test::page_session_started((int)config.check_distance);
    spdlog::screen(fmt::format("stress session up: state {} input {} check {} delay {}",
        config.state_size, config.input_size, config.check_distance, local_delay));
}

void StressTestComponent::end_session()
{
    heap_snapshot::end();
    if (session) {
        gekko_destroy(&session);
        session = nullptr;
    }
    // the pin belongs to the session that took it; without this, plain ticks after a given-up
    // session would rewind the stream to the last saved state every frame
    clear_tick_rng_pin();
    failed = false;
    restart_streak = 0;
    ctx->g_resimulating = false;
    ctx->g_replaying_window = false;
}

void StressTestComponent::load_demo()
{
    FILE* f = std::fopen(DEMO_FILENAME, "rb");
    if (!f) {
        MessageBoxA(NULL, "Demo playback requested. Failed to load input recording " DEMO_FILENAME, "DMC4", MB_ICONERROR);
        std::abort();
    }
    std::vector<std::byte> buffer;
    if (std::fseek(f, 0, SEEK_END) == 0) {
        const long size = std::ftell(f);
        if (size > 0 && std::fseek(f, 0, SEEK_SET) == 0) {
            buffer.resize((size_t)size);
            if (std::fread(buffer.data(), 1, buffer.size(), f) != buffer.size()) {
                fatal_msgbox("Demo playback requested. Could not fread whole " DEMO_FILENAME);
            }
            zpp::bits::in in { buffer };
            in(demo_inputs).or_throw();
        }
    }
    std::fclose(f);
    demo_loaded = true;
    demo_cursor = 0;
    demo_exhausted = false;
    spdlog::screen(fmt::format("demo playback: {} frames loaded", demo_inputs.size()));
}

void StressTestComponent::record_frame(sDevil4Main* main, SimCtx& ctx)
{
    NetplayInputInfo& input = demo_inputs.emplace_back();
    fill_live_input(input, game_pad());
    if (input.mBtnOn == 8) {
        std::vector<std::byte> buffer;
        zpp::bits::out out { buffer };
        if (auto rc = out(demo_inputs); zpp::bits::failure(rc)) {
            fatal_msgbox("Demo record requested. Failed to save input recording " DEMO_FILENAME);
        }
        FILE* f = std::fopen(DEMO_FILENAME, "wb");
        if (!f) {
            fatal_msgbox("Demo record requested. failed to open " DEMO_FILENAME);
        }
        if (std::fwrite(buffer.data(), 1, buffer.size(), f) != buffer.size()) {
            fatal_msgbox("Demo record requested. Failed to write all bytes into " DEMO_FILENAME);
        }
        if (std::fclose(f) != 0) {
            fatal_msgbox("Demo record requested. Failed to close " DEMO_FILENAME);
        }
        recording_demo = false;
        spdlog::screen(fmt::format("demo recording saved: {} frames", demo_inputs.size()));
    }
    run_simulation_tick(main, nullptr, ctx);
}

void StressTestComponent::play_frame(sDevil4Main* main, SimCtx& ctx)
{
    if (demo_cursor >= demo_inputs.size()) {
        spdlog::screen("demo playback finished", 0xFF9ACDFF);
        playback_demo = false;
        run_simulation_tick(main, nullptr, ctx);
        return;
    }
    apply_recorded_input((const unsigned char*)&demo_inputs[demo_cursor++]);
    run_simulation_tick(main, nullptr, ctx);
}

void StressTestComponent::move(sDevil4Main* main)
{
    if (recording_demo) {
        // demo frames are plain ticks on the vanilla RNG stream (the stage-start pin would
        // rewind it every tick), so it is cleared and the native tail runs as usual
        clear_tick_rng_pin();
        g_native_tail_due = true;
        record_frame(main, *ctx);
        return;
    }
    if (playback_demo) {
        clear_tick_rng_pin();
        g_native_tail_due = true;
        play_frame(main, *ctx);
        return;
    }
    // The move loop only dispatches this while a session exists; the pump drives the ticks.

    // UpdateSession creates these events by comparing the saves from the preceding presented
    // update. Report them before handling any new SaveEvent so the samples are that exact pair.
    int event_count = 0;
    GekkoSessionEvent** events = gekko_session_events(session, &event_count);
    for (int i = 0; i < event_count; ++i) {
        GekkoSessionEvent* event = events[i];
        if (event->type != GekkoDesyncDetected) {
            continue;
        }
        auto& desync = event->data.desynced;
        ++desyncs;
        netplay_test::desync((int)desync.frame, desync.local_checksum,
            desync.remote_checksum, desyncs);
        dump_desync_states((int)desync.frame, desync.local_checksum, desync.remote_checksum);
        spdlog::screen(fmt::format("DESYNC f{} now {:08X} was {:08X}",
            desync.frame, desync.local_checksum, desync.remote_checksum), 0xFF4C4CFF);
        spdlog::error(fmt::format("netplay: desync at frame {}: re-run {:08X} != saved {:08X}",
            desync.frame, desync.local_checksum, desync.remote_checksum));
    }

    // The stress session's single local input. Gekko's StressSession replays the rollback
    // window from the inputs recorded for those frames (HandleRollback, stress_session.cpp:175)
    // and the forward Advance consumes whatever is recorded for the current frame, so every
    // presented frame has to register an input here - same shape as OnlineComponent::move.
    // -stressdemo replaces the live pad read with the demo's next record: the cursor advances
    // only on actual forward progress (a stalled frame or a reopen re-submits the same record,
    // exactly like a live pad whose state persists across a stall), and once the demo runs out
    // neutral records keep the rollback verification running.
    NetplayInputInfo live_input {};
    if (demo_stress) {
        if (demo_cursor < demo_inputs.size()) {
            live_input = demo_inputs[demo_cursor];
        }
        else if (!demo_exhausted) {
            demo_exhausted = true;
            spdlog::screen("demo stress: inputs.demo exhausted, feeding neutral inputs",
                0xFF9ACDFF);
        }
    }
    else {
        fill_live_input(live_input, game_pad());
    }
    gekko_add_local_input(session, 0, &live_input);

    const SessionPumpResult result = pump_gekko_events(session, main, *ctx, 1);

    if (demo_stress) {
        demo_cursor += (size_t)result.forward_ticks;
        if (demo_cursor > demo_inputs.size()) {
            demo_cursor = demo_inputs.size();
        }
    }

    if (result.rollback_broke) {
        gekko_destroy(&session);
        session = nullptr;
        if (result.save_refused) {
            // A pack that does not fit or a capture that refuses is a real defect, not a state transition.
            spdlog::screen("stress session stopped: a state save was refused", 0xFF4C4CFF);
            spdlog::error("netplay: stress session abandoned after a refused save");
            failed = true;
            return;
        }
        // The live unit set no longer matches what that frame saved - a unit spawned or
        // despawned inside the rollback window, and restore cannot recreate units. Rollback
        // cannot cross that transition, so reopen a session at the live frame and keep the
        // stress test running inside the new window.
        spdlog::screen(fmt::format("stress session reopened at the live frame (restore refused, {} of {})",
            restart_streak + 1, kRestartLimit), 0xFF4C4CFF);
        spdlog::error("netplay: stress session reopened after a refused restore");
        if (++restart_streak > kRestartLimit) {
            spdlog::screen("stress session stopped: unrestorable every frame", 0xFF4C4CFF);
            failed = true;
            return;
        }
        start_session(1, 0);
        return;
    }
    restart_streak = 0;

    spdlog::screen(fmt::format("stress: ticks {} saves {} loads {} desyncs {}",
        result.ticks, result.saves, result.loads, desyncs), 0xFF9ACDFF);
}

void StressTestComponent::after_move(sDevil4Main* main)
{
    if (failed) {
        netplay_test::page_failed();
        netplay_test::complete("session_failed", desyncs);
    } else if (desyncs != 0) {
        netplay_test::page_failed();
        netplay_test::complete("desync", desyncs);
    }
}

void StressTestComponent::draw_ui()
{
    ImGui::InputInt("check distance", &check_distance);
    if (check_distance < 2) {
        check_distance = 2;
    }
    if (check_distance > kMaxCheckDistance) {
        check_distance = kMaxCheckDistance;
    }
    ImGui::InputInt("local delay", &local_delay);
    if (local_delay < 0 || local_delay > 7) {
        local_delay = 0;
    }

    if (!session) {
        if (ImGui::Button("Start stress session")) {
            start_session(1, 0);
            if (failed) {
                netplay_test::complete("session_failed", desyncs);
            }
        }
    }
    else if (ImGui::Button("End stress session")) {
        end_session();
    }
    ImGui::Text("desyncs: %u   restarts: %d", desyncs, restart_streak);
    if (demo_stress) {
        ImGui::Text("demo stress: record %zu of %zu%s", demo_cursor + 1,
            demo_inputs.size(), demo_exhausted ? "  (exhausted, neutral inputs)" : "");
    }
}

void StressTestComponent::on_stage_start()
{
    if (utility::check_argument("-demorec")) {
        recording_demo = true;
        playback_demo = false;
    }
    if (utility::check_argument("-demoplay")) {
        playback_demo = true;
        recording_demo = false;
        if (!demo_loaded) {
            load_demo();
        }
    }
    // -stressdemo: a stress session driven by inputs.demo (the -demorec format), instead of the
    // live pad. Unlike -demoplay it stays inside the GekkoNet session, so the stage seed pin and
    // the rollback verification run unchanged. Restarting the session at every stage replays the
    // demo from frame 0 in the new stage.
    if (utility::check_argument("-stressdemo")) {
        demo_stress = true;
        recording_demo = false;
        playback_demo = false;
        if (!demo_loaded) {
            load_demo();
        }
        demo_cursor = 0;
        demo_exhausted = false;
        spdlog::screen(fmt::format("demo stress: armed ({} frames, check {})", demo_inputs.size(),
            check_distance), 0xFF9ACDFF);
    }
    if (!session && !failed) {
        start_session(1, 0);
        if (failed) {
            netplay_test::complete("session_failed", desyncs);
        }
    }
}

void StressTestComponent::on_config_load(const utility::Config& cfg)
{
    check_distance = cfg.get<int>("coop_online_check_distance").value_or(8);
    if (check_distance < 2) {
        check_distance = 2;
    }
    if (check_distance > kMaxCheckDistance) {
        check_distance = kMaxCheckDistance;
    }
    local_delay = cfg.get<int>("coop_online_local_delay").value_or(0);
    if (local_delay < 0 || local_delay > 7) {
        local_delay = 0;
    }
    g_tick_probe_enabled = cfg.get<bool>("coop_online_tick_probe").value_or(false);
    spdlog::screen(fmt::format("netplay: tail replay on (bisect full {})",
        g_replay_tail_full ? "on" : "off"), 0xFF9ACDFF);
}

void StressTestComponent::on_config_save(utility::Config& cfg)
{
    cfg.set<int>("coop_online_check_distance", check_distance);
    cfg.set<int>("coop_online_local_delay", local_delay);
    cfg.set<bool>("coop_online_tick_probe", g_tick_probe_enabled);
}
#pragma endregion

static StressTestComponent g_stress_component{};
static OnlineComponent g_online_component{};

enum class NetplayMode { None, Online, Stress };
static NetplayMode g_mode = NetplayMode::None;

static bool reseeding()
{
    static const bool off = test_switch("DMC4_NO_RESEED") != nullptr;
    return !off && g_mode == NetplayMode::Online;
}

// Swapping modes ends the old component's session first; the new one starts its own
// session from its UI or from on_stage_start().
static void install_fault_logger();

static void select_mode(NetplayMode mode) {
    if (g_mode == mode) {
        return;
    }
    if (g_mode == NetplayMode::Online) {
        g_online_component.leave();   // the lobby's port, the armed connect and the host's rules go with it
    } else if (g_netplay) {
        g_netplay->end_session();
    }
    g_netplay = mode == NetplayMode::Online ? (NetplayComponent*)&g_online_component
        : mode == NetplayMode::Stress ? (NetplayComponent*)&g_stress_component
        : nullptr;
    g_mode = mode;
    spdlog::screen(fmt::format("netplay mode: {}",
        mode == NetplayMode::Online ? "online"
        : mode == NetplayMode::Stress ? "stress test" : "none"), 0xFF9ACDFF);

    if (g_netplay) {
        g_netplay->ctx = &g_sctx;
        install_fault_logger();   // faults go to netplay_online_<pid>.log
    }
}

// The harness and demo arguments imply the stress component; -netplay wins for online play.
static void select_mode_from_args() {
    if (utility::check_argument("-netplay")) {
        select_mode(NetplayMode::Online);
        return;
    }
    if (utility::check_argument("-stress") || utility::check_argument("-netplay-run")
        || utility::check_argument("-netplay-log") || utility::check_argument("-demorec")
        || utility::check_argument("-demoplay") || utility::check_argument("-stressdemo")) {
        select_mode(NetplayMode::Stress);
    }
}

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
static void update_simulation_timing(sDevil4Main* main)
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

// NOTE(): hook for deterministic frame timing, static analysis suggests that game can 
// request 30fps lock. 30fps paths are not tested
// this locks to 60, from FramePacer.hpp
static std::unique_ptr<FunctionHook> g_smain_move_timing_hook;
void __fastcall sMain_move_fixed(uint8_t* self, void* unused0)
{
    // the game's own timing unless a netplay mode or the rollback probe needs the fixed clock
    if (!fixed_timing_wanted()) {
        g_smain_move_timing_hook->get_original<decltype(sMain_move_fixed)>()(self, unused0);
        return;
    }
    sDevil4Main* main = (sDevil4Main*)self;
    if (!g_sctx.g_resimulating) {
        // g_pace_scale <= 1: only ever slows the pacer, and only the online component sets it.
        LARGE_INTEGER w0, w1;
        QueryPerformanceCounter(&w0);
        wait_for_next_frame_deadline(main->mFps * g_sctx.g_pace_scale);
        QueryPerformanceCounter(&w1);
        g_cost_wait_ms += qpc_ms(w0.QuadPart, w1.QuadPart);
    }
    update_simulation_timing(main);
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
static void run_frame_prelude(sDevil4Main* main)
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

static bool g_smain_prelude_enabled = false;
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
static void settle_loads(sDevil4Main* main)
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

static void run_simulation_tick(sDevil4Main* main, GekkoGameEvent* event, SimCtx& ctx)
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
        static const bool shake_log = test_switch("DMC4_SHAKE_LOG") != nullptr;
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
    const bool prelude = replaying && (g_smain_prelude_enabled || heap_restoring());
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
        static int test_frame = -1, test_control = -1, test_every = 0;
        static bool parsed = false;
        if (!parsed) {
            parsed = true;
            if (const char* v = test_switch("DMC4_TEST_DESYNC")) {
                sscanf_s(v, "%d:%d:%d", &test_frame, &test_control, &test_every);
            }
        }
        const int f = event ? (int)event->data.adv.frame : -1;
        if (test_frame >= 0 && f >= test_frame && g_local_control == test_control &&
            (f == test_frame || (test_every > 0 && (f - test_frame) % test_every == 0))) {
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
static SessionPumpResult pump_gekko_events(GekkoSession* session, sDevil4Main* main, SimCtx& ctx, int input_players)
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


#pragma region rollback_probe
// Rollback probe, on one machine without a session: every `interval` frames the last `depth` frames are
// simulated again from the heap snapshot, first with made-up input (a mispredicted run whose attacks, jumps
// and shots the rewind has to undo), then with the input they really had, and heap_snapshot's verify compares
// every page the window wrote with the original run. GekkoNet's stress session can't find this kind of miss:
// it re-simulates with the same input. Results also go to netplay_probe.log in the game folder.
struct RollbackProbe {
    static constexpr int kHistory = 128;
    bool enabled = false;
    bool running = false;
    bool made_up_first = true;
    int depth = 8;
    int interval = 30;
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
static RollbackProbe g_probe;

// The probe's log, or in an online session one per process (two instances share the game folder in loopback tests).
static void probe_log(const char* text)
{
    char name[64] = "netplay_probe.log";
    if (g_netplay) {
        snprintf(name, sizeof name, "netplay_online_%lu.log", GetCurrentProcessId());
    }
    if (FILE* f = std::fopen(name, "a")) {
        std::fputs(text, f);
        std::fputc('\n', f);
        std::fclose(f);
    }
}

static volatile LONG g_probe_faults = 0;
static const char* g_probe_phase = "forward";   // what the probe is simulating (fault / watch logs)
static int g_probe_tick = 0;
static uintptr_t g_watch_address = 0;           // test switch DMC4_WATCH=<hex offset in the Unit heap>: writes logged
static volatile LONG g_watch_hits = 0;
constexpr DWORD kArmWatch = 0xE0D40001;

// Return addresses on the stack (the game's code and this DLL's), for the watch log.
static void stack_addresses(const CONTEXT& c, char* out, size_t n)
{
    static const uintptr_t dll = (uintptr_t)GetModuleHandleA("dinput8.dll");
    size_t at = 0;
    int found = 0;
    const uint32_t* sp = (const uint32_t*)c.Esp;
    for (int i = 0; i < 512 && found < 10 && at + 12 < n; ++i) {
        const uint32_t v = sp[i];
        const bool game = v >= 0x00401000 && v < 0x00B85000;
        const bool ours = v >= dll && v < dll + 0x1500000;
        if (game || ours) {
            at += snprintf(out + at, n - at, ours ? " d+%X" : " %08X", ours ? (unsigned)(v - dll) : (unsigned)v);
            ++found;
        }
    }
    out[at] = 0;
}

// The first faults while the probe runs: where each register points (heap, block), for the probe log.
static LONG CALLBACK probe_fault_logger(EXCEPTION_POINTERS* info)
{
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    CONTEXT& c = *info->ContextRecord;
    if (code == kArmWatch) {
        c.Dr0 = g_watch_address;
        c.Dr7 = 1u | (1u << 16) | (3u << 18);   // L0, break on write, 4 bytes
        c.Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && (c.Dr6 & 1) && g_speed_watch) {
        // DMC4_WATCH_SPEED: sDevil4Main's mGlobalSpeed (+0x74) changed: by what, on which tick
        c.Dr6 = 0;
        static uint32_t last = 0;
        const uint32_t now = *(const uint32_t*)g_watch_address;
        if (now != last && InterlockedIncrement(&g_watch_hits) <= 3000) {
            last = now;
            char stack[200];
            stack_addresses(c, stack, sizeof stack);
            float v;
            std::memcpy(&v, &now, 4);
            char line[320];
            snprintf(line, sizeof line, "speed f%d%s pass %u = %.6f at %08X, stack%s", g_tick_frame,
                g_sctx.g_resimulating ? " (again)" : "", g_tick_serial, v, (unsigned)c.Eip, stack);
            probe_log(line);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && (c.Dr6 & 1) && g_rng_watch) {
        c.Dr6 = 0;
        static const bool rng_hist = test_switch("DMC4_RNG_HIST") != nullptr;
        if (rng_hist) {
            // every draw site with the first code addresses on its stack, counted (netdump/rnghist_<pid>.txt)
            char stack[160];
            stack_addresses(c, stack, sizeof stack);
            char key[200];
            snprintf(key, sizeof key, "%s %08X%s", g_in_sim_tick ? "tick" : "out ", c.Eip == 0x00405603 ? *(const uint32_t*)c.Esp : (unsigned)c.Eip, stack);
            static std::unordered_map<std::string, uint32_t> hist;
            static uint32_t draws = 0;
            ++hist[key];
            if (++draws % 20000 == 0) {
                std::vector<std::pair<uint32_t, std::string>> rows;
                for (const auto& [k, n] : hist) rows.emplace_back(n, k);
                std::sort(rows.rbegin(), rows.rend());
                char name[MAX_PATH];
                sprintf_s(name, "netdump/rnghist_%lu.txt", GetCurrentProcessId());
                CreateDirectoryA("netdump", NULL);
                if (FILE* out = std::fopen(name, "w")) {
                    for (const auto& [n, k] : rows) std::fprintf(out, "%8u %s\n", n, k.c_str());
                    std::fclose(out);
                }
            }
        }
        if (g_rng_eips.size() < 8192) {
            // MtRandom::nextTable 0x4055E0 is a leaf: after its write the caller is at [esp]
            g_rng_eips.push_back(c.Eip == 0x00405603 ? *(const uint32_t*)c.Esp : (uint32_t)c.Eip);
            if (g_watch_values) {
                char stack[120];
                stack_addresses(c, stack, sizeof stack);
                char text[200];
                snprintf(text, sizeof text, " = %08X%s", *(const uint32_t*)g_watch_address, stack);
                g_rng_stacks.emplace_back(text);
            }
        }
        static const uint32_t stack_of = test_switch("DMC4_RNG_STACK") ? std::strtoul(test_switch("DMC4_RNG_STACK"), nullptr, 16) : 0;
        if (stack_of && c.Eip == 0x00405603 && *(const uint32_t*)c.Esp == stack_of && g_rng_stacks.size() < 64) {
            char stack[200];
            stack_addresses(c, stack, sizeof stack);
            g_rng_stacks.emplace_back(stack);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && (c.Dr6 & 1)) {
        c.Dr6 = 0;
        static const int watch_from = test_switch("DMC4_WATCH_FROM") ? std::atoi(test_switch("DMC4_WATCH_FROM")) : 0;
        if (g_probe.frame >= watch_from && InterlockedIncrement(&g_watch_hits) <= 3000) {
            char stack[160];
            stack_addresses(c, stack, sizeof stack);
            char line[300];
            snprintf(line, sizeof line, "watch: %08X now %08X at %08X, %s tick %d, probe frame %d, in sim %d f%d, stack%s",
                (unsigned)g_watch_address, *(const uint32_t*)g_watch_address, (unsigned)c.Eip, g_probe_phase, g_probe_tick,
                g_probe.frame, (int)g_in_sim_tick, g_tick_frame, stack);
            probe_log(line);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if ((!g_probe.running && !g_netplay) || code != EXCEPTION_ACCESS_VIOLATION || InterlockedIncrement(&g_probe_faults) > 2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    char line[200];
    snprintf(line, sizeof line, "fault at %08X reading %08X, %s tick %d, probe frame %d, f%d%s", (unsigned)c.Eip,
        (unsigned)info->ExceptionRecord->ExceptionInformation[1], g_probe_phase, g_probe_tick, g_probe.frame, g_tick_frame,
        g_sctx.g_resimulating ? " (again)" : "");
    probe_log(line);
    {
        char stack[160];
        stack_addresses(c, stack, sizeof stack);
        snprintf(line, sizeof line, "  stack%s", stack);
        probe_log(line);
    }
    // inside MtHeapAllocator (allocate / free walk the blocks): the words around each heap register, to see what wrote
    // over a block header. The tail's model pass (sub_8AFE20 0x8AFE42) meeting a unit without a vtable gets the unit
    // traces too (DMC4_TRACE_UNIT_ALLOCS: who made and freed that block).
    const bool in_allocator = (c.Eip >= 0x008BB000 && c.Eip < 0x008BC000) || c.Eip == 0x008AFE42;
    if (c.Eip == 0x008AFE42) {
        // which move line holds the dead unit (esi), the unit before it, and what its first word was in the frames kept
        if (const sUnit* su = (const sUnit*)*(const uintptr_t*)0x00E552CC) {
            for (int ln = 0; ln < 32; ++ln) {
                uintptr_t prev = 0;
                int n = 0;
                for (uintptr_t u = (uintptr_t)su->mMoveLine[ln].mTop; u && n < 4096; prev = u, u = *(const uintptr_t*)(u + 8), ++n) {
                    if (u != (uintptr_t)c.Esi) {
                        continue;
                    }
                    snprintf(line, sizeof line, "  dead unit %08X on move line %d, #%d, after %08X (first word %08X)",
                        (unsigned)c.Esi, ln, n, (unsigned)prev, prev ? *(const uint32_t*)prev : 0u);
                    probe_log(line);
                    break;
                }
            }
        }
        const heap_snapshot::Stats& st = heap_snapshot::stats();
        for (int f = st.newest_frame; f >= st.oldest_frame && f > st.newest_frame - 12; --f) {
            uint32_t words[4] = {};
            if (heap_snapshot::read_at(f, (uintptr_t)c.Esi, words, sizeof words)) {
                snprintf(line, sizeof line, "  f%d kept: %08X %08X %08X %08X", f, words[0], words[1], words[2], words[3]);
                probe_log(line);
            }
        }
    }
    // diagnostics: which co-op player a register's unit is, and Nero's models in the resource table (sDevil4Resource
    // +0x1038, 0x2000 slots; cResource +0x04 path, +0x44 count, +0x48 attr, +0x4C state)
    {
        const char* names[] = {"eax", "ebx", "ecx", "edx", "esi", "edi", "ebp"};
        const DWORD values[] = {c.Eax, c.Ebx, c.Ecx, c.Edx, c.Esi, c.Edi, c.Ebp};
        for (int i = 0; i < 7; ++i) {
            for (int p = 0; p < coop::kMaxPlayers; ++p) {
                if (coop::players[p].unit && values[i] == coop::players[p].unit) {
                    snprintf(line, sizeof line, "  %s = player %d's unit", names[i], p + 1);
                    probe_log(line);
                }
            }
        }
        if (const uintptr_t manager = *(const uintptr_t*)0x00E552D0) {
            const uintptr_t* slots = (const uintptr_t*)(manager + 0x1038);
            int shown = 0;
            static const char* const models[] = {"model\\game\\pl000\\pl000", "model\\game\\pl000\\pl000_01", "model\\game\\pl000\\pl000_02", "model\\game\\pl000\\pl000_03"};
            for (int i = 0; i < 0x2000 && shown < 24; ++i) {
                const uintptr_t r = slots[i];
                bool wanted = false;
                for (const char* m : models) {
                    wanted |= r && !std::strcmp((const char*)r + 4, m);
                }
                if (!wanted) {
                    continue;
                }
                char path[72] = {};
                std::memcpy(path, (const char*)r + 4, 64);
                snprintf(line, sizeof line, "  resource %08X %s count %d attr %08X state %08X", (unsigned)r, path,
                    *(const int32_t*)(r + 0x44), *(const uint32_t*)(r + 0x48), *(const uint32_t*)(r + 0x4C));
                probe_log(line);
                ++shown;
            }
            if (!shown) {
                probe_log("  no model\\game\\pl000\\pl000* in the resource table");
            }
        }
    }
    // diagnostics: a fault drawing a model (uModel::setupLitPass 0x9F5640, the model at [ebp+8], the mesh record at esi -
    // 0x30, its material at +0x02): which model, where it lives, its rModel and its material array (uModel +0xA30
    // mpRModel, +0xA78 mpMaterial, +0xA7C MaterialNum), and the frame's thread
    if (c.Eip >= 0x009F5640 && c.Eip < 0x009F6C36) {
        const auto readable = [](uintptr_t p, size_t n) { return p >= 0x10000 && !IsBadReadPtr((const void*)p, n); };
        const uintptr_t model = readable(c.Ebp + 8, 4) ? *(const uintptr_t*)(c.Ebp + 8) : 0;
        if (readable(model, 0xA80)) {
            uintptr_t block = 0;
            uint32_t bytes = 0;
            const char* heap = heap_snapshot::locate(model, block, bytes);
            const uintptr_t rmodel = *(const uintptr_t*)(model + 0xA30);
            char path[72] = "?";
            if (readable(rmodel, 0x44)) {
                std::memcpy(path, (const char*)rmodel + 4, 64);
                path[64] = 0;
            }
            const int material = readable(c.Esi - 0x2E, 2) ? (int)*(const uint16_t*)(c.Esi - 0x2E) : -1;
            snprintf(line, sizeof line, "  model %08X vtable %08X in %s block %08X +%X of %X, rModel %08X %s, materials %08X x %u, "
                "mesh material %d, thread %lu (the tick's %lu)", (unsigned)model, *(const uint32_t*)model, heap ? heap : "no heap",
                (unsigned)block, (unsigned)(block ? model - block : 0), bytes, (unsigned)rmodel, path,
                *(const uint32_t*)(model + 0xA78), *(const uint32_t*)(model + 0xA7C), material, GetCurrentThreadId(),
                (unsigned long)g_pres_thread);
            probe_log(line);
            // what the local heap did with the material array's block and the model's (DMC4_TRACE_LOCAL_HEAP)
            static const uintptr_t dll = (uintptr_t)GetModuleHandleA("dinput8.dll");
            for (uintptr_t block_of : {(uintptr_t)*(const uint32_t*)(model + 0xA78), model}) {
                local_world::HeapEvent events[8];
                const int n = local_world::local_heap_history(block_of, events, 8);
                for (int k = 0; k < n; ++k) {
                    const local_world::HeapEvent& e = events[k];
                    int at = snprintf(line, sizeof line, "    %08X %s seq %u f%d thread %u (%u bytes):", (unsigned)block_of,
                        e.size ? "made" : "freed", e.seq, e.frame, e.thread, e.size);
                    for (uintptr_t s : e.stack) {
                        if (s && at < (int)sizeof line - 12) {
                            const bool ours = s >= dll && s < dll + 0x1500000;
                            at += snprintf(line + at, sizeof line - at, ours ? " d+%X" : " %08X", ours ? (unsigned)(s - dll) : (unsigned)s);
                        }
                    }
                    probe_log(line);
                }
            }
        }
    }
    if (g_watched_water) {
        snprintf(line, sizeof line, "  last water seen: %s", g_water_state);
        probe_log(line);
    }
    const char* names[] = {"eax", "ebx", "ecx", "edx", "esi", "edi", "ebp"};
    const DWORD values[] = {c.Eax, c.Ebx, c.Ecx, c.Edx, c.Esi, c.Edi, c.Ebp};
    for (int i = 0; i < 7; ++i) {
        uintptr_t block = 0;
        uint32_t bytes = 0;
        const char* heap = heap_snapshot::locate(values[i], block, bytes);
        if (!heap) {
            continue;
        }
        snprintf(line, sizeof line, "  %s %08X %s: block %08X +%X of %X, first word %08X", names[i], (unsigned)values[i],
            heap, (unsigned)block, (unsigned)(block ? values[i] - block : 0), bytes, block ? *(const uint32_t*)block : 0u);
        probe_log(line);
        local_world::AllocTrace history[8];
        for (uintptr_t probe : {(uintptr_t)values[i], (uintptr_t)values[i] - 0x20}) {
            const int n = in_allocator ? local_world::unit_alloc_history(probe, history, 8) : 0;
            for (int k = 0; k < n; ++k) {
                const local_world::AllocTrace& trace = history[k];
                snprintf(line, sizeof line, "    %08X: in block %08X (%u bytes) made at f%d seq %u, %s %08X seq %u, by", (unsigned)probe,
                    (unsigned)trace.p, trace.size, trace.frame, trace.seq, trace.freed_seq ? "freed from" : "not freed",
                    (unsigned)trace.freed_from, trace.freed_seq);
                probe_log(line);
                int at = 0;
                char stack[160] = {};
                for (uintptr_t s : trace.stack) {
                    if (s) {
                        at += snprintf(stack + at, sizeof stack - at, " %08X", (unsigned)s);
                    }
                }
                probe_log(stack);
            }
            if (n) {
                break;
            }
        }
        if (in_allocator) {
            const uintptr_t from = (values[i] & ~(uintptr_t)0xF) - 0x40;
            MEMORY_BASIC_INFORMATION mbi{};
            const bool readable = VirtualQuery((const void*)from, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
                (uintptr_t)mbi.BaseAddress + mbi.RegionSize >= from + 0x100 &&
                (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE));
            for (uint32_t k = 0; readable && k < 0x100; k += 0x20) {
                const uint32_t* w = (const uint32_t*)(from + k);
                snprintf(line, sizeof line, "    %08X %08X %08X %08X %08X %08X %08X %08X %08X", (unsigned)(from + k), w[0], w[1],
                    w[2], w[3], w[4], w[5], w[6], w[7]);
                probe_log(line);
            }
        }
        if (block && bytes <= 0x100 && std::strcmp(heap, "Resource") == 0) {
            // a small Resource-heap object (a cResource): its words and its path
            const uint32_t* w = (const uint32_t*)block;
            for (uint32_t k = 0; k < bytes / 4; k += 8) {
                snprintf(line, sizeof line, "    +%02X %08X %08X %08X %08X %08X %08X %08X %08X", k * 4, w[k], w[k + 1],
                    w[k + 2], w[k + 3], w[k + 4], w[k + 5], w[k + 6], w[k + 7]);
                probe_log(line);
            }
            char path[80] = {};
            std::memcpy(path, (const char*)block + 0x0C, 64);
            for (char& ch : path) {
                if (ch && (ch < 32 || ch > 126)) ch = '?';
            }
            snprintf(line, sizeof line, "    path at +0C: %s", path);
            probe_log(line);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void arm_rng_watch()
{
    static bool armed = false;
    if (!armed && test_switch("DMC4_WATCH_PERM")) {
        // player 1's cancel permissions (uPlayer +0x1E14): every write, with its code and value, kept per tick like the
        // random draws (netdump/rng_<pid>_f<n>.txt at the first desync)
        const int which = std::atoi(test_switch("DMC4_WATCH_PERM")) - 1;   // 1 = player 1, 2 = player 2
        const uintptr_t pl = player_info::player(which < 0 ? 0 : which);
        if (!pl) {
            return;
        }
        armed = true;
        install_fault_logger();
        g_watch_address = pl + 0x1E14;
        g_rng_watch = true;
        g_watch_values = true;
        RaiseException(kArmWatch, 0, 0, nullptr);
        return;
    }
    if (!armed && test_switch("DMC4_WATCH_JOINT")) {
        // player 1's joint 0 world matrix, translation x (uModel +0x2E4 mpJoint, 0x90 a joint, world matrix +0x50)
        // DMC4_WATCH_JOINT=<move line>: the first unit there with joints and lock-on spheres (uActor +0xEF0); 0 = player 1
        const int line = std::atoi(test_switch("DMC4_WATCH_JOINT"));
        uintptr_t pl = line <= 0 ? player_info::player(0) : 0;
        const sUnit* su = (const sUnit*)*(const uintptr_t*)0x00E552CC;
        for (uintptr_t u = (line > 0 && line < 32 && su) ? (uintptr_t)su->mMoveLine[line].mTop : 0; u && !pl; u = *(const uintptr_t*)(u + 8))
            if (*(const uintptr_t*)(u + 0x2E4) && *(const int*)(u + 0xEF0) > 0) pl = u;
        const uintptr_t joints = pl ? *(const uintptr_t*)(pl + 0x2E4) : 0;
        if (!joints) {
            return;
        }
        char text[120];
        snprintf(text, sizeof text, "watching joint 0 of %08X (vtable %08X)", (unsigned)pl, *(const unsigned*)pl);
        probe_log(text);
        armed = true;
        install_fault_logger();
        // the joint lock-on sphere 0 hangs on (uActor +0xF10 joint number -> +0x2E8 table -> joint index), else joint 0
        uintptr_t joint = joints;
        const int no = *(const int*)(pl + 0xF10);
        const uintptr_t table = *(const uintptr_t*)(pl + 0x2E8);
        if (line > 0 && no >= 0 && table && *(const uint8_t*)(table + (uint8_t)no) != 255)
            joint = joints + 0x90 * *(const uint8_t*)(table + (uint8_t)no);
        g_watch_address = joint + 0x80;
        RaiseException(kArmWatch, 0, 0, nullptr);
        return;
    }
    if (!armed && test_switch("DMC4_WATCH_FRUSTUM")) {
        armed = true;
        install_fault_logger();
        g_watch_address = *(const uintptr_t*)0x00E552D4 + 0x60;   // sCamera::mpInstance, viewport 0's frustum
        RaiseException(kArmWatch, 0, 0, nullptr);
        return;
    }
    if (!armed && test_switch("DMC4_WATCH_SPEED")) {
        armed = true;
        install_fault_logger();
        g_watch_address = *(const uintptr_t*)0x00E5574C + 0x74;   // sDevil4Main::mpInstance, mGlobalSpeed
        g_speed_watch = true;
        RaiseException(kArmWatch, 0, 0, nullptr);
        return;
    }
    if (armed || !test_switch("DMC4_RNG_WATCH")) {
        return;
    }
    armed = true;
    install_fault_logger();
    g_watch_address = 0x00EAD070;   // MtRandom (0xEAC6B0) mti, +0x9C0
    g_rng_watch = true;
    RaiseException(kArmWatch, 0, 0, nullptr);
}

static void install_fault_logger()
{
    static PVOID handler = AddVectoredExceptionHandler(1, probe_fault_logger);
    (void)handler;
}

static void probe_stop()
{
    if (g_probe.running) {
        heap_snapshot::end();
        g_probe.running = false;
        clear_tick_rng_pin();
    }
}

// Buttons, the left stick and the triggers at random: face buttons, shoulders and the d-pad, never
// Select / L3 / R3 / Start (bits 0-3: the pause menu).
static NetplayInputInfo probe_made_up_input(const NetplayInputInfo& real, uint32_t& previous_on)
{
    auto next = [] {
        uint32_t& x = g_probe.rng;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return x;
    };
    NetplayInputInfo input = real;
    input.mBtnOn = next() & 0xFFF0u;
    input.mBtnTrg = input.mBtnOn & ~previous_on;
    input.mBtnRel = previous_on & ~input.mBtnOn;
    input.mBtnRep = input.mBtnTrg;
    previous_on = input.mBtnOn;
    input.mAnlgX = (float)((int)(next() % 2001) - 1000) / 1000.0f;
    input.mAnlgY = (float)((int)(next() % 2001) - 1000) / 1000.0f;
    input.mTrgL = (uint8_t)next();
    input.mTrgR = (uint8_t)next();
    return input;
}

// Diagnostics: the bytes the online checksum is taken from (save_game's scrubbed pack), for the probe's comparison.
static bool pack_checked(sDevil4Main* main, std::vector<uint8_t>& out)
{
    static netplay_snapshot::BattleSnapshot snap;
    static unsigned char bytes[netplay_snapshot::kWireScratchBytes];
    const char* reason = nullptr;
    out.clear();
    if (!netplay_snapshot::capture_battle(main, g_sctx.g_simTimeUs, snap, reason)) {
        return false;
    }
    for (uint32_t i = 0; i < snap.enemy_count; ++i) {
        netplay_snapshot::scrub_scratch_gate(snap.enemies[i].gate);
    }
    netplay_snapshot::scrub_scratch_camera(snap.camera);
    netplay_snapshot::scrub_desync_noise(snap);
    uint32_t len = 0;
    if (!netplay_snapshot::pack_into(bytes, netplay_snapshot::state_bytes(), len, snap, reason)) {
        return false;
    }
    out.assign(bytes, bytes + len);
    return true;
}

// The real-input replay of frame k against its forward run: the first replay that differs writes both packs to
// netdump/probe_fwd_f<k>.bin / probe_rep_f<k>.bin (netdump_tool diff).
static bool compare_checked(sDevil4Main* main, int k)
{
    const std::vector<uint8_t>& forward = g_probe.checked[k % RollbackProbe::kHistory];
    static std::vector<uint8_t> replay;
    if (forward.empty() || !pack_checked(main, replay)) {
        return true;
    }
    if (replay == forward) {
        return true;
    }
    uint32_t first = 0;
    while (first < replay.size() && first < forward.size() && replay[first] == forward[first]) {
        ++first;
    }
    char line[160];
    snprintf(line, sizeof line, "  checked state differs at f%d: %u vs %u bytes, first at +%X", k,
        (unsigned)forward.size(), (unsigned)replay.size(), first);
    probe_log(line);
    if (g_probe.checked_differ++ < 3) {
        CreateDirectoryA("netdump", NULL);
        char name[MAX_PATH];
        sprintf_s(name, "netdump/probe_fwd_f%d.bin", k);
        if (FILE* out = std::fopen(name, "wb")) {
            std::fwrite(forward.data(), 1, forward.size(), out);
            std::fclose(out);
        }
        sprintf_s(name, "netdump/probe_rep_f%d.bin", k);
        if (FILE* out = std::fopen(name, "wb")) {
            std::fwrite(replay.data(), 1, replay.size(), out);
            std::fclose(out);
        }
    }
    return false;
}

// Diagnostics: what turns a player's stick into a direction (uPlayer::setCameraAngle 0x7ABCB0 -> +0x16F8 / +0x16F4,
// setInterfaceAnlgInfo 0x7A9550 -> mAnlg), and the camera eye / target it reads.
static void trace_players(float out[2][10])
{
    std::memset(out, 0, sizeof(float) * 20);
    for (int i = 0; i < 2; ++i) {
        const uintptr_t pl = player_info::player(i);
        if (!pl) {
            continue;
        }
        out[i][0] = *(const float*)(pl + 0x16F8);
        out[i][1] = *(const float*)(pl + 0x16F4);
        out[i][2] = *(const float*)(pl + 0x141C);   // mAnlg.pow (as bits, a float view)
        out[i][3] = *(const float*)(pl + 0x1420);   // mAnlg.radian
        Coop* coop = get_coop_mod();
        const uintptr_t cam = i == 0 || !(coop && coop->mod_enabled) ? *(const uintptr_t*)(*(const uintptr_t*)0x00E558B8 + 0xD0)
                                                                      : (uintptr_t)coop::players[i].cam;
        if (cam) {
            for (int k = 0; k < 3; ++k) {
                out[i][4 + k] = *(const float*)(cam + 0x30 + 4 * k);
                out[i][7 + k] = *(const float*)(cam + 0x50 + 4 * k);
            }
        }
    }
}

// Diagnostics: player 2's camera unit, whole (heap block).
static void copy_cam_block(std::vector<uint8_t>& out)
{
    out.clear();
    Coop* coop = get_coop_mod();
    const uintptr_t cam = coop && coop->mod_enabled ? (uintptr_t)coop::players[1].cam : 0;
    uintptr_t block = 0;
    uint32_t bytes = 0;
    if (!cam || !heap_snapshot::locate(cam, block, bytes) || block != cam || bytes > 0x10000) {
        return;
    }
    out.assign((const uint8_t*)cam, (const uint8_t*)cam + bytes);
}

static void compare_cam_block(int k)
{
    static std::vector<uint8_t> now;
    copy_cam_block(now);
    const std::vector<uint8_t>& was = g_probe.cam_block[k % RollbackProbe::kHistory];
    static int reports = 0;
    if (now.empty() || now.size() != was.size() || now == was || reports >= 12) {
        return;
    }
    ++reports;
    char line[400];
    int at = snprintf(line, sizeof line, "  camera 2 block differs at f%d:", k);
    int runs = 0;
    for (uint32_t o = 0; o + 4 <= now.size() && runs < 24; o += 4) {
        if (std::memcmp(&now[o], &was[o], 4) != 0) {
            float a, b;
            std::memcpy(&a, &was[o], 4);
            std::memcpy(&b, &now[o], 4);
            at += snprintf(line + at, sizeof line - at, " +%X(%g/%g)", o, a, b);
            ++runs;
            if (at > (int)sizeof line - 40) {
                break;
            }
        }
    }
    probe_log(line);
}

static void compare_trace(int k)
{
    float now[2][10];
    trace_players(now);
    const float (&was)[2][10] = g_probe.trace[k % RollbackProbe::kHistory];
    static const char* names[10] = { "cam angle", "angle", "pow", "radian", "eye x", "eye y", "eye z", "at x", "at y", "at z" };
    static int lines = 0;
    for (int i = 0; i < 2; ++i) {
        for (int f = 0; f < 10; ++f) {
            if (std::memcmp(&now[i][f], &was[i][f], 4) != 0 && lines < 400) {
                ++lines;
                char line[160];
                snprintf(line, sizeof line, "  trace f%d player %d %s: forward %.6f, replay %.6f", k, i + 1, names[f],
                    was[i][f], now[i][f]);
                probe_log(line);
            }
        }
    }
}

static void probe_save(sDevil4Main* main, int frame, bool keep_timing)
{
    heap_snapshot::save(frame);
    if (keep_timing) {
        netplay_snapshot::capture_timing_state(main, g_sctx.g_simTimeUs,
            g_probe.timing[frame % RollbackProbe::kHistory]);
    }
    pin_tick_rng_from_live();
}

// Simulates the frames after `base` up to the newest save again, from the state saved at `base`.
static bool probe_rerun(sDevil4Main* main, int base, bool made_up)
{
    RollbackProbe& p = g_probe;
    char line[96];
    snprintf(line, sizeof line, "  rerun f%d from f%d%s", p.frame, base, made_up ? " made-up" : "");
    probe_log(line);
    if (!heap_snapshot::load(base)) {
        return false;
    }
    sound_after_rewind();
    netplay_snapshot::apply_timing_state(main, p.timing[base % RollbackProbe::kHistory], g_sctx.g_simTimeUs);
    pin_tick_rng_from_live();
    run_tail_simulation(main);   // the save sits between a frame's tick and its tail
    uint32_t previous_on = p.inputs[base % RollbackProbe::kHistory].mBtnOn;
    g_probe_phase = made_up ? "made-up" : "real";
    bool reported = false;   // one line per replay: the first frame whose checksummed state differs
    for (int k = base + 1; k < p.frame; ++k) {
        g_probe_tick = k;
        const NetplayInputInfo& real = p.inputs[k % RollbackProbe::kHistory];
        const NetplayInputInfo input = made_up ? probe_made_up_input(real, previous_on) : real;
        apply_recorded_input((const unsigned char*)&input);
        if (g_probe_coop) {
            static uint32_t previous_on2 = 0;
            const NetplayInputInfo& real2 = p.inputs2[k % RollbackProbe::kHistory];
            const NetplayInputInfo input2 = made_up ? probe_made_up_input(real2, previous_on2) : real2;
            apply_recorded_input_control(input2, 1);
        }
        g_probe_replay = true;
        run_simulation_tick(main, nullptr, g_sctx);
        g_probe_replay = false;
        if (!made_up && !reported) {
            compare_trace(k);
            compare_cam_block(k);
            reported = !compare_checked(main, k);
        }
        probe_save(main, k, !made_up);
        run_tail_simulation(main);
    }
    g_probe_phase = "forward";
    return true;
}

static void probe_run(sDevil4Main* main, int base)
{
    RollbackProbe& p = g_probe;
    if (!heap_snapshot::verify_begin(base)) {
        ++p.skipped;
        return;
    }
    g_sctx.g_resimulating = true;
    const bool ok = (!p.made_up_first || probe_rerun(main, base, true)) && probe_rerun(main, base, false);
    g_sctx.g_resimulating = false;
    if (!ok) {
        // the state is whatever the failed step left: stop probing rather than build on it
        char line[160];
        snprintf(line, sizeof line, "probe f%d: load failed (%s), probe stopped", p.frame, heap_snapshot::stats().last_error);
        probe_log(line);
        p.enabled = false;
        ++p.skipped;
        return;
    }
    p.replay_next = true;
    heap_snapshot::VerifyResult result;
    if (!heap_snapshot::verify_end(result)) {
        ++p.skipped;
        return;
    }
    ++p.runs;
    p.last = result;
    if (result.pages_differing) {
        ++p.failures;
    }
    static const bool quiet = test_switch("DMC4_PROBE_VARY") != nullptr;   // many probes: the checked-state lines only
    if (!quiet && (result.pages_differing || result.data_bytes_differing)) {
        char line[256];
        snprintf(line, sizeof line, "probe f%d depth %d%s: %u of %u pages differ, .data (not restored) %u bytes",
            p.frame, p.depth, p.made_up_first ? " made-up first" : "", result.pages_differing,
            result.pages_checked, result.data_bytes_differing);
        probe_log(line);
        const local_world::Stats lw = local_world::stats();
        snprintf(line, sizeof line, "  local world %s: %u units, %u bytes, %u frees rerouted, %u outside allocations (first from %08X)",
            lw.ready ? "ready" : "not made", lw.units, lw.used, lw.frees_rerouted, lw.outside_allocs, (unsigned)lw.outside_from);
        probe_log(line);
        snprintf(line, sizeof line, "  local world: %u allocations routed from presentation code", lw.routed_allocs);
        probe_log(line);
        local_world::Site sites[12];
        const int n = local_world::sites(sites, 12);
        for (int i = 0; i < n; ++i) {
            snprintf(line, sizeof line, "  temp heap allocation from %08X: %u times, %u bytes", (unsigned)sites[i].from,
                sites[i].count, sites[i].bytes);
            probe_log(line);
        }
        for (int i = 0; i < result.mismatch_count; ++i) {
            const heap_snapshot::Mismatch& m = result.mismatches[i];
            snprintf(line, sizeof line, "  %08X %s: %u bytes, block %08X +%X of %X, first word %08X, referrer %08X (%08X) +%X",
                (unsigned)m.address, m.where, m.bytes, (unsigned)m.block, (unsigned)(m.block ? m.address - m.block : 0),
                m.block_bytes, m.first_word, (unsigned)m.referrer, m.referrer_word, m.referrer_offset);
            probe_log(line);
        }
    }
}

// Diagnostics: units of the local heap on a synced line (a rewind can't put their links back), with the stack that made them.
static void report_stray_local_units()
{
    static std::unordered_set<uintptr_t> seen;
    sUnit* su = (sUnit*)*(uintptr_t*)0x00E552CC;
    if (!su || !local_world::enabled()) {
        return;
    }
    static const uintptr_t dll = (uintptr_t)GetModuleHandleA("dinput8.dll");
    for (int line = 0; line < 32; ++line) {
        if (line == local_world::kLine) {
            continue;
        }
        int guard = 0;
        for (uintptr_t u = (uintptr_t)su->mMoveLine[line].mTop; u && guard < 100000; u = *(uintptr_t*)(u + 8), ++guard) {
            if (!local_world::contains(u) || !seen.insert(u).second) {
                continue;
            }
            void* stack[12];
            const int n = local_world::origin(u, stack, 12);
            char text[400];
            int at = snprintf(text, sizeof text, "local unit %08X (vtable %08X) on synced line %d, made by", (unsigned)u,
                *(const uint32_t*)u, line);
            for (int k = 0; k < n && at < (int)sizeof text - 16; ++k) {
                const uintptr_t a = (uintptr_t)stack[k];
                at += snprintf(text + at, sizeof text - at, a >= dll && a < dll + 0x1500000 ? " d+%X" : " %08X",
                    (unsigned)(a >= dll && a < dll + 0x1500000 ? a - dll : a));
            }
            probe_log(text);
        }
    }
}

static void probe_frame(sDevil4Main* main)
{
    RollbackProbe& p = g_probe;
    // test switch DMC4_PROBE_COOP: a second (idle) Coop player, armed as netplay arms it
    static bool coop_armed = false;
    if (!coop_armed && test_switch("DMC4_PROBE_COOP")) {
        coop_armed = true;
        g_probe_coop = true;
        if (Coop* coop = get_coop_mod()) {
            coop->player_num = 2;
            if (!coop->mod_enabled) {
                coop->mod_enabled = true;
                coop->toggle(true);
            }
        }
    }
    // only inside a loaded room with a player, after it settled: loading can't be rewound (a rewind into the mission's
    // load left a black screen), so the snapshot starts again in every room
    sArea* area = devil4_sdk::get_sArea();
    const uintptr_t room = area ? (uintptr_t)area->aRoomPtr : 0;
    if (!room || player_info::count() == 0 || room != p.room) {
        probe_stop();
        p.room = room;
        p.settled = 0;
    }
    static const int settle = test_switch("DMC4_PROBE_SETTLE") ? std::atoi(test_switch("DMC4_PROBE_SETTLE")) : 120;   // test switch
    if (!p.running && (!room || player_info::count() == 0 || ++p.settled < settle)) {
        clear_tick_rng_pin();
        run_simulation_tick(main, nullptr, g_sctx);
        return;
    }
    if (!p.running) {
        clear_tick_rng_pin();
        if (!heap_snapshot::begin(p.depth + 4)) {
            p.enabled = false;
            spdlog::screen(fmt::format("rollback probe: {}", heap_snapshot::stats().last_error), 0xFF4C4CFF);
            run_simulation_tick(main, nullptr, g_sctx);
            return;
        }
        heap_snapshot::set_track_data(true);
        install_fault_logger();
        {
            char line[120];
            const uintptr_t unit = heap_snapshot::region_base("Unit");
            snprintf(line, sizeof line, "Unit heap at %08X", (unsigned)unit);
            probe_log(line);
            if (const char* watch = test_switch("DMC4_WATCH")) {
                g_watch_address = unit + std::strtoul(watch, nullptr, 16);
                RaiseException(kArmWatch, 0, 0, nullptr);
                snprintf(line, sizeof line, "watching writes to %08X", (unsigned)g_watch_address);
                probe_log(line);
            }
        }
        local_world::count_sites(0x00C307AC, true);   // what allocates from the Temp heap during play
        p.running = true;
        p.frame = 0;
        p.last_probe = 0;
        p.replay_next = false;
    }
    {
        // diagnostics (DMC4_TRACE_RES): every write of the traced resource's count, on the game thread
        static uintptr_t armed = 0;
        const uintptr_t traced = heap_snapshot::traced_resource();
        if (traced && traced != armed && !test_switch("DMC4_WATCH")) {
            armed = traced;
            g_watch_address = traced + 0x44;
            RaiseException(kArmWatch, 0, 0, nullptr);
            char line[80];
            snprintf(line, sizeof line, "watching the count of %08X", (unsigned)traced);
            probe_log(line);
        }
    }
    NetplayInputInfo live{};
    fill_live_input(live, game_pad());
    // test switch: random input on the forward ticks and no rewinds (does the input alone crash the game?)
    static const bool random_live = test_switch("DMC4_RANDOM_LIVE") != nullptr;
    static uint32_t random_previous = 0;
    if (random_live) {
        live = probe_made_up_input(live, random_previous);
    }
    // test switch DMC4_PROBE_VARY: rewinds as online makes them, 1-8 frames deep every 1-4 frames
    static const bool vary = test_switch("DMC4_PROBE_VARY") != nullptr;
    static int vary_depth = 8, vary_interval = 1;
    const int depth = vary ? vary_depth : p.depth;
    const int base = p.frame - 1 - depth;
    if (!random_live && p.frame - p.last_probe >= (vary ? vary_interval : p.interval) && base >= 0 &&
        heap_snapshot::has_frame(base)) {
        if (vary) {
            p.rng ^= p.rng << 13;
            p.rng ^= p.rng >> 17;
            p.rng ^= p.rng << 5;
            vary_depth = 1 + (int)(p.rng % 8);
            vary_interval = 1 + (int)((p.rng >> 8) % 4);
        }
        p.last_probe = p.frame;
        probe_run(main, base);
    }
    apply_recorded_input((const unsigned char*)&live);
    NetplayInputInfo live2{};
    if (g_probe_coop) {
        random_online_input(live2, 1);   // player 2 plays random input, as the peer does online
        apply_recorded_input_control(live2, 1);
    }
    g_probe_tick = p.frame;
    g_probe_replay = p.replay_next;
    p.replay_next = false;
    run_simulation_tick(main, nullptr, g_sctx);
    g_probe_replay = false;
    report_stray_local_units();
    pack_checked(main, p.checked[p.frame % RollbackProbe::kHistory]);
    trace_players(p.trace[p.frame % RollbackProbe::kHistory]);
    copy_cam_block(p.cam_block[p.frame % RollbackProbe::kHistory]);
    p.inputs[p.frame % RollbackProbe::kHistory] = live;
    p.inputs2[p.frame % RollbackProbe::kHistory] = live2;
    probe_save(main, p.frame, true);
    ++p.frame;
}

static bool fixed_timing_wanted()
{
    return g_netplay != nullptr || g_probe.enabled;
}

static void draw_rollback_ui()
{
    if (!ImGui::CollapsingHeader("Rollback state")) {
        return;
    }
    const bool session = g_netplay && g_netplay->get_session();
    ImGui::BeginDisabled(session);
    ImGui::Checkbox("Restore from heap pages", &g_heap_restore);
    ImGui::EndDisabled();
    ImGui::SameLine();
    gui::help_marker("On: a rollback puts back the game's own memory (its heaps, page by page), so everything the "
        "mispredicted frames did is undone. Off: only the fields the battle snapshot lists are restored. "
        "Takes effect at the next session.");
    ImGui::BeginDisabled(session || g_probe.running);
    if (ImGui::Checkbox("Also the Resource heap", &g_heap_resource)) {
        heap_snapshot::set_optional_heaps(g_heap_resource, g_heap_sound);
    }
    ImGui::SameLine();
    gui::help_marker("Rolls back the heap loaded files live in as well. The loader thread uses it too.");
    if (ImGui::Checkbox("Also the Sound heap", &g_heap_sound)) {
        heap_snapshot::set_optional_heaps(g_heap_resource, g_heap_sound);
    }
    ImGui::SameLine();
    gui::help_marker("Rolls back the sound system's heap as well. The sound thread uses it too.");
    ImGui::EndDisabled();

    const heap_snapshot::Stats& s = heap_snapshot::stats();
    if (!s.installed || s.heap_count == 0) {
        ImGui::TextDisabled("heap snapshot unavailable: %s", s.last_error);
    }
    if (ImGui::Checkbox("Rollback probe", &g_probe.enabled) && !g_probe.enabled) {
        probe_stop();
    }
    ImGui::SameLine();
    gui::help_marker("Without a session: every few frames the last frames are simulated again, first with "
        "random input, then with the real input, and the game's memory is compared with the first run. "
        "Mismatches show here and go to netplay_probe.log. Play normally while it runs.");
    ImGui::BeginDisabled(g_probe.running);
    ImGui::SliderInt("Probe depth", &g_probe.depth, 1, 30);
    ImGui::SameLine();
    gui::help_marker("Frames rewound by each probe.");
    ImGui::EndDisabled();
    ImGui::SliderInt("Probe interval", &g_probe.interval, 1, 300);
    ImGui::SameLine();
    gui::help_marker("Frames between probes.");
    ImGui::Checkbox("Random input first", &g_probe.made_up_first);
    ImGui::SameLine();
    gui::help_marker("Off: the frames are only simulated again with the input they had (what the stress test does).");
    ImGui::Text("probes %u, failed %u, skipped %u", g_probe.runs, g_probe.failures, g_probe.skipped);
    const heap_snapshot::VerifyResult& r = g_probe.last;
    ImGui::Text("last: %u of %u pages differ, .data (not restored) %u bytes", r.pages_differing, r.pages_checked,
        r.data_bytes_differing);
    for (int i = 0; i < r.mismatch_count && i < 8; ++i) {
        ImGui::Text("  %08X %s: %u bytes", (unsigned)r.mismatches[i].address, r.mismatches[i].where,
            r.mismatches[i].bytes);
    }
    if (s.active) {
        ImGui::Text("frames %d..%d, save %.2f ms (max %.2f), load %.2f ms (max %.2f, %u pages)", s.oldest_frame,
            s.newest_frame, s.last_save_ms, s.max_save_ms, s.last_load_ms, s.max_load_ms, s.last_load_pages);
        ImGui::Text("pool %.1f MiB, %u exclusions, %u root allocations while active", s.pool_bytes / 1048576.0,
            s.exclusions, s.direct_allocs);
    }
    for (int i = 0; i < s.heap_count; ++i) {
        const heap_snapshot::HeapStats& h = s.heaps[i];
        ImGui::Text("%-9s %08X %6.1f MiB %s shadow %u, dirty %u (max %u)", h.name, (unsigned)h.base,
            h.size / 1048576.0, h.included ? "in " : "out", h.shadow_pages, h.last_dirty, h.max_dirty);
    }
    const local_world::Stats lw = local_world::stats();
    ImGui::Text("local world %s: %u units, %.1f of %.0f MiB, %u ticks, %u frees rerouted, %u outside allocations (first from %08X)",
        local_world::enabled() ? "on" : "off", lw.units, lw.used / 1048576.0, lw.size / 1048576.0, lw.ticks, lw.frees_rerouted,
        lw.outside_allocs, (unsigned)lw.outside_from);
    ImGui::SameLine();
    gui::help_marker("Units only this machine sees (ModelExtension's chains and attachments) live in their own heap and line, "
        "kept out of rollback. Outside allocations are ones local code made from a synced heap anyway: they should stay 0.");
    ImGui::Checkbox("Allocator overlay", &g_show_allocator_statistics);
    ImGui::SameLine();
    gui::help_marker("Draws the game's heaps' use over the game.");
}
#pragma endregion

static void __stdcall devil4_main_move_loop(sDevil4Main* main) {
#if defined(_DEBUG) || !defined(PUBLIC_BUILD)
    struct LoopTimer {   // diagnostics: the cost line's move loop
        LARGE_INTEGER t0{};
        LoopTimer() { QueryPerformanceCounter(&t0); }
        ~LoopTimer() { LARGE_INTEGER t1; QueryPerformanceCounter(&t1); g_cost_loop_ms += qpc_ms(t0.QuadPart, t1.QuadPart); }
    } loop_timer;
#endif
    // Every presented frame opens a page-observation interval; the journal's loop clock
    // only advances here so a rollback burst stays inside one interval.
    netplay_test::page_loop_begin();

    // the local world is on while a netplay mode or the rollback probe is (sdk/LocalWorld.hpp)
    if (local_world::enabled() != fixed_timing_wanted()) {
        static bool routed = false;
        if (!routed) {
            // the GPU particles' own per-frame allocations (their prelude and tail calls, 0xAA0000..0xAB0000), but not the
            // units the stages make whose newInstance lies there: shadow lights (Bloody Palace 80 has cuboid ones) and flat
            // water spawned in the local heap and linked on the synced lines, so every rewind left those lists pointing at
            // units of the abandoned frames (a dead unit in the tail's model pass 0x8AFE42, heap faults), and the water
            // never went back with the frames (Bloody Palace 79: desyncs from f0)
            if (!test_switch("DMC4_NO_ROUTE")) {
                local_world::route_code(0x00AA0000, 0x00AB0000);
                local_world::keep_code(0x00AA0690, 0x00AA072E);   // uPointShadowLight
                local_world::keep_code(0x00AA0AA0, 0x00AA0BF1);   // uSpotShadowLight
                local_world::keep_code(0x00AA14F0, 0x00AA15DC);   // uCapsuleShadowLight
                local_world::keep_code(0x00AA1B20, 0x00AA1EF6);   // uCuboidShadowLight
                local_world::keep_code(0x00AA9360, 0x00AA9385);   // uFlatWater
                local_world::keep_code(0x00AAF3F0, 0x00AAF454);   // uAdhesion
            }
            routed = true;
        }
        local_world::set_enabled(fixed_timing_wanted());
    }

    // while netplay or the probe runs the ticks, the mods' per-tick work runs at each tick's start (frame_hooks::TICK_START),
    // and new game memory starts as zeros (no machine's heap history in fields nothing set)
    frame_hooks::set_ticks_driven(fixed_timing_wanted());
    local_world::set_zero_fill(fixed_timing_wanted());
    shake_cap(!fixed_timing_wanted());
    presentation_rng::set_enabled(fixed_timing_wanted());

    // re-armed below by whichever path actually ticks forward this presented frame
    g_native_tail_due = false;
    if (g_netplay && g_netplay->get_session()) {
        g_netplay->before_move(main);
        g_netplay->move(main);
        g_netplay->after_move(main);
    } else {
        // No session: every presented frame is a real tick of the plain (vanilla) simulation,
        // and the RNG pin must not survive into it - a stale pin would rewind the stream here.
        g_native_tail_due = true;
        if (g_probe.enabled) {
            probe_frame(main);
        } else {
            probe_stop();
            clear_tick_rng_pin();
            run_simulation_tick(main, nullptr, g_sctx);
        }
    }

    // main->mpCollision->sync(); // actually a nullsub :shrug:
}


// TODO(): unhook on freeing OnlineComponent
static std::unique_ptr<FunctionHook> g_sDevil4Main_update_loop_hook;
static const uintptr_t g_sDevil4Main_loop_jmp_back = 0x008AF04C;
// The first instruction after the tail block (0x8AF04C..0x8AF13B in the IDB): the save-error
// check that closes sDevil4Main::move. A presented frame without a forward tick jumps here
// after running only the presentation systems, so tail-only state stays where its tick left it
// (see g_native_tail_due).
static const uintptr_t g_sDevil4Main_tail_post_jmp_back = 0x008AF13D;
naked void detour_sDevil4Main_move_loop() {
    _asm {
        pushad
        push ebp
        call devil4_main_move_loop
        popad
        cmp byte ptr [g_native_tail_due], 0
        jne run_native_tail

        // presentation-only tail, in sDevil4Main::move order (0x8AF0E1..0x8AF130 in the IDB):
        // mpRender's per-frame move, its vertex-buffer unlock, the present and the focus check.
        // ebp = main and ebx = 1 survive (popad, then callee-saved through the calls).
        mov ecx, [ebp+10348h]
        mov edx, [ecx]
        mov eax, [edx+18h]
        call eax
        mov esi, [ebp+10378h]
        mov eax, 0xAA7F40
        call eax
        mov esi, [ebp+10348h]
        mov eax, 0x8F33B0
        call eax
        mov eax, 0x8AFD60
        call eax
        jmp DWORD PTR [g_sDevil4Main_tail_post_jmp_back]
    run_native_tail:
        jmp DWORD PTR [g_sDevil4Main_loop_jmp_back]
    }
}
#pragma endregion

void CoopOnline::on_gui_frame(int display) {
        help_marker(_("CoopOnlineHelpMarker"));

        const char* mode_names[] = { "None", "Online (gekkonet)", "Stress test (rollback verify)" };
        int mode = (int)g_mode;
        if (ImGui::Combo(_("Netplay testing"), &mode, mode_names, 3)) {
            select_mode((NetplayMode)mode);
        }
        ImGui::SameLine();
        help_marker(_("Online play is set up in the Co-op panel (Co-op: Online). Stress test: rolls back and simulates "
                      "again on one machine to check the rollback"));
        draw_rollback_ui();
        if (g_netplay && g_mode == NetplayMode::Stress) {
            g_netplay->draw_ui();
        }
}

// void CoopOnline::on_game_pause(bool toggle) {}
// bool CoopOnline::on_message(HWND wnd, UINT message, WPARAM wParam, LPARAM lParam) {}
std::optional<std::string> install_hooks(CoopOnline* mod) {

    if (!mod->install_hook_absolute(0x008AEFD5, g_sDevil4Main_update_loop_hook, &detour_sDevil4Main_move_loop, NULL)) {
        spdlog::error("Failed to hook sDevil4Main::update loop\n");
        return "Failed to init online coop";
    }

    if (!mod->install_hook_absolute(0x0090D690, g_smain_move_timing_hook, &sMain_move_fixed, NULL)) {
        spdlog::error("Failed to hook sMain::move\n");
        return "Failed to hook sMain::move";
    }

    return std::nullopt;
}

// diagnostics (DMC4_SHAKE_LOG): every camera shake request (uDevilCamera::vibReq 0x531B60, its edi form 0x531A80,
// vib2Req 0x531AF0), with the tick and who asked, in the probe / online log
static std::unique_ptr<FunctionHook> g_shake_hooks[6];
static uintptr_t g_shake_original[6];
// a unit as both machines name it: its move line and place there (0xFFFFFFFF = not on a line)
static uint32_t unit_tag(uintptr_t unit)
{
    sUnit* su = (sUnit*)*(uintptr_t*)0x00E552CC;
    if (!su || !unit) {
        return 0xFFFFFFFFu;
    }
    for (int line = 0; line < 32; ++line) {
        int index = 0;
        for (uintptr_t u = (uintptr_t)su->mMoveLine[line].mTop; u && index < 4096; u = *(uintptr_t*)(u + 8), ++index) {
            if (u == unit) {
                return (uint32_t)(line << 16 | index);
            }
        }
    }
    return 0xFFFFFFFFu;
}
// uDamage::calc 0x51BE10 (esi = the uDamage, args: the attacking and the hit collision groups, +0x98 manager, +0xD8 the
// actor it reports for)
static void __stdcall log_hit(uintptr_t damage, uintptr_t attack_group, uintptr_t hit_group)
{
    const auto actor = [](uintptr_t group) -> uintptr_t {
        const uintptr_t mgr = group ? *(const uintptr_t*)(group + 0x98) : 0;
        return mgr ? *(const uintptr_t*)(mgr + 0xD8) : 0;
    };
    const uintptr_t a = actor(attack_group), v = actor(hit_group);
    const uint32_t ta = unit_tag(a), tv = unit_tag(v);
    char text[240];
    snprintf(text, sizeof text, "hit f%d%s pass %u att L%d#%d (%08X) at %.1f %.1f %.1f vic L%d#%d (%08X) at %.1f %.1f %.1f",
        g_tick_frame, g_sctx.g_resimulating ? " (again)" : "", g_tick_serial, (int)(ta >> 16), (int)(ta & 0xFFFF),
        a ? *(const uint32_t*)a : 0u, a ? *(const float*)(a + 0x30) : 0.0f, a ? *(const float*)(a + 0x34) : 0.0f,
        a ? *(const float*)(a + 0x38) : 0.0f, (int)(tv >> 16), (int)(tv & 0xFFFF), v ? *(const uint32_t*)v : 0u,
        v ? *(const float*)(v + 0x30) : 0.0f, v ? *(const float*)(v + 0x34) : 0.0f, v ? *(const float*)(v + 0x38) : 0.0f);
    (void)damage;
    probe_log(text);
}
static void __stdcall log_style(uint32_t from, uint32_t type, uint32_t a, uint32_t b, uint32_t c)
{
    float fa, fb, fc;
    std::memcpy(&fa, &a, 4);
    std::memcpy(&fb, &b, 4);
    std::memcpy(&fc, &c, 4);
    void* frames[16];
    const USHORT n = RtlCaptureStackBackTrace(1, 16, frames, nullptr);
    static const uintptr_t dll = (uintptr_t)GetModuleHandleA("dinput8.dll");
    char text[400];
    uintptr_t block = 0;
    uint32_t bytes = 0;
    const char* heap = heap_snapshot::locate(type, block, bytes);
    int at = snprintf(text, sizeof text, "style f%d%s pass %u from %08X type %u (%s +%X of %X, %08X) %g %g %g:", g_tick_frame,
        g_sctx.g_resimulating ? " (again)" : "", g_tick_serial, from, type, heap ? heap : "-",
        (unsigned)(block ? type - block : 0), bytes, block ? *(const uint32_t*)block : 0u, fa, fb, fc);
    for (USHORT k = 0; k < n && at < (int)sizeof text - 16; ++k) {
        const uintptr_t x = (uintptr_t)frames[k];
        at += snprintf(text + at, sizeof text - at, x >= dll && x < dll + 0x1500000 ? " d+%X" : " %08X",
            (unsigned)(x >= dll && x < dll + 0x1500000 ? x - dll : x));
    }
    probe_log(text);
}
static void __stdcall log_shake(int which, uintptr_t camera)
{
    void* frames[16];
    const USHORT n = RtlCaptureStackBackTrace(1, 16, frames, nullptr);
    static const uintptr_t dll = (uintptr_t)GetModuleHandleA("dinput8.dll");
    char text[400];
    int at = snprintf(text, sizeof text, "shake %d f%d%s pass %u camera %08X:", which, g_tick_frame,
        g_sctx.g_resimulating ? " (again)" : "", g_tick_serial, (unsigned)camera);
    for (USHORT k = 0; k < n && at < (int)sizeof text - 16; ++k) {
        const uintptr_t a = (uintptr_t)frames[k];
        at += snprintf(text + at, sizeof text - at, a >= dll && a < dll + 0x1500000 ? " d+%X" : " %08X",
            (unsigned)(a >= dll && a < dll + 0x1500000 ? a - dll : a));
    }
    probe_log(text);
}
naked void shake_detour0()
{
    __asm {
        pushad
        push dword ptr [esp + 36]   // vibReq(camera, ...): the camera
        push 0
        call log_shake
        popad
        jmp dword ptr [g_shake_original]
    }
}
naked void shake_detour1()
{
    __asm {
        pushad
        push edi
        push 1
        call log_shake
        popad
        jmp dword ptr [g_shake_original + 4]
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
    static const bool log = test_switch("DMC4_SHAKE_LOG") != nullptr;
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
// sUnit::addBottom 0x8DC540 (eax = sUnit, esi = the unit, stack: the line): every unit put on a move line
static void __stdcall log_spawn(uintptr_t unit, uint32_t line, const uint32_t* stack)
{
    if (line == (uint32_t)local_world::kLine || !unit) {
        return;
    }
    static const uintptr_t dll = (uintptr_t)GetModuleHandleA("dinput8.dll");
    char text[400];
    int at = snprintf(text, sizeof text, "spawn f%d%s pass %u line %u vtable %08X:", g_tick_frame,
        g_sctx.g_resimulating ? " (again)" : "", g_tick_serial, line, *(const uint32_t*)unit);
    // return addresses on the stack, the game's and this DLL's (the game's frames can't be walked)
    int found = 0;
    for (int k = 0; k < 300 && found < 12 && at < (int)sizeof text - 16; ++k) {
        const uint32_t x = stack[k];
        const bool game = x >= 0x00401000u && x < 0x00B85000u;
        const bool ours = x >= dll && x < dll + 0x1500000;
        if (game || ours) {
            at += snprintf(text + at, sizeof text - at, ours ? " d+%X" : " %08X", (unsigned)(ours ? x - dll : x));
            ++found;
        }
    }
    probe_log(text);
}
naked void spawn_detour()
{
    __asm {
        pushad
        lea eax, [esp + 32]         // the caller's stack
        push eax
        push dword ptr [esp + 40]   // the line
        push esi
        call log_spawn
        popad
        jmp dword ptr [g_shake_original + 12]
    }
}
// uEnemy::grabMessage 0x734EE0 (ecx = the enemy; stack: the grabbing collision group, the hit one)
static void __stdcall log_grab(uintptr_t enemy, uintptr_t group)
{
    const uint32_t tag = unit_tag(enemy);
    char text[200];
    snprintf(text, sizeof text, "grab f%d%s pass %u enemy L%d#%d (%08X) kind %d +EAC %d +14F0 %08X", g_tick_frame,
        g_sctx.g_resimulating ? " (again)" : "", g_tick_serial, (int)(tag >> 16), (int)(tag & 0xFFFF),
        enemy ? *(const uint32_t*)enemy : 0u, group ? *(const int*)(group + 180) : -1, enemy ? *(const int*)(enemy + 0xEAC) : -1,
        enemy ? *(const uint32_t*)(enemy + 0x14F0) : 0u);
    probe_log(text);
}
naked void grab_detour()
{
    __asm {
        pushad
        push dword ptr [esp + 36]   // the grabbing group
        push ecx
        call log_grab
        popad
        jmp dword ptr [g_shake_original + 20]
    }
}
naked void hit_detour()
{
    __asm {
        pushad
        push dword ptr [esp + 40]   // the hit group
        push dword ptr [esp + 40]   // the attacking group
        push esi
        call log_hit
        popad
        jmp dword ptr [g_shake_original + 16]
    }
}
naked void shake_detour2()
{
    __asm {
        pushad
        push edi
        push 2
        call log_shake
        popad
        jmp dword ptr [g_shake_original + 8]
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

// diagnostics (DMC4_SHL_LOG): uEm030Shl::moveFan's two kills, the timer +0x187C at 0 or, once the scale +0x1870 reaches
// 0.7, the stage line cast sub_70F090 (100 cm above it to 100 cm below) finding nothing; with the frame and the shell's
// position, so the two machines' logs show which one fired where
static std::unique_ptr<FunctionHook> g_shl_cast_hook, g_shl_kill_hook;
static uintptr_t g_shl_cast_fn = 0x0070F090, g_shl_cast_ret = 0x0070EBB3, g_shl_kill_ret = 0x0070EBBC;
static void __stdcall shl_note(uintptr_t shl, uint32_t what)
{
    char text[240];
    snprintf(text, sizeof text, "shl %s f%d%s pass %u type %d pos %.4f %.4f %.4f timer %.4f scale %.4f",
        what ? "kill" : "cast miss", g_tick_frame, g_sctx.g_resimulating ? " (again)" : "", g_tick_serial,
        *(const int*)(shl + 0x1878), *(const float*)(shl + 0x30), *(const float*)(shl + 0x34), *(const float*)(shl + 0x38),
        *(const float*)(shl + 0x187C), *(const float*)(shl + 0x1870));
    probe_log(text);
}
naked void shl_cast_detour()
{
    __asm {
        call dword ptr [g_shl_cast_fn]   // eax = the shell's position, as in the original call
        test al, al
        jnz cast_hit
        pushad
        push 0
        push esi
        call shl_note
        popad
    cast_hit:
        jmp dword ptr [g_shl_cast_ret]
    }
}
// the shells that die with their effect (sub_70E6B0 move 2 stores it at +0x1848, move 3 kills the shell once it's null)
static std::unique_ptr<FunctionHook> g_shl_effect_hook, g_shl_gone_hook;
static uintptr_t g_shl_effect_ret = 0x0070E8A2, g_shl_gone_ret = 0x0070E8F2;
static void __stdcall shl_effect_note(uintptr_t shl, uintptr_t effect, uint32_t made)
{
    char text[240];
    snprintf(text, sizeof text, "shl %s f%d%s pass %u pos %.4f %.4f %.4f effect vtable %08X", made ? "effect made" : "effect gone, kill",
        g_tick_frame, g_sctx.g_resimulating ? " (again)" : "", g_tick_serial, *(const float*)(shl + 0x30),
        *(const float*)(shl + 0x34), *(const float*)(shl + 0x38), effect ? *(const uint32_t*)effect : 0u);
    probe_log(text);
}
naked void shl_effect_detour()
{
    __asm {
        pushad
        push 1
        push eax
        push ebx
        call shl_effect_note
        popad
        mov [ebx+0x1848], eax
        jmp dword ptr [g_shl_effect_ret]
    }
}
naked void shl_gone_detour()
{
    __asm {
        pushad
        push 0
        push 0
        push ebx
        call shl_effect_note
        popad
        mov edx, [ebx]
        mov eax, [edx+0x30]
        jmp dword ptr [g_shl_gone_ret]
    }
}
naked void shl_kill_detour()
{
    __asm {
        pushad
        push 1
        push esi
        call shl_note
        popad
        mov eax, [esi]
        mov edx, [eax+0x30]
        jmp dword ptr [g_shl_kill_ret]
    }
}

// diagnostics (DMC4_SHAKE_LOG): every enemy step that starts (uPlayer::checkEmJumpBegin 0x804970, this@edi, al = started),
// with the jumper, sMediator::mpPlayer (isEmJump 0x4AB170 measures the enemies' step points against that player) and both
// positions
static std::unique_ptr<FunctionHook> g_emjump_hook;
static uintptr_t g_emjump_original = 0;
static void __stdcall emjump_note(uintptr_t jumper, uint32_t started)
{
    if (!(started & 0xFF) || !jumper) {
        return;
    }
    const uintptr_t med = *(const uintptr_t*)0x00E558B8;
    const uintptr_t mp = med ? *(const uintptr_t*)(med + 0x24) : 0;
    char text[260];
    snprintf(text, sizeof text, "emjump jumper %X (%.0f %.0f %.0f) mpPlayer %X (%.0f %.0f %.0f)", unit_tag(jumper),
        *(const float*)(jumper + 0x30), *(const float*)(jumper + 0x34), *(const float*)(jumper + 0x38), mp ? unit_tag(mp) : 0u,
        mp ? *(const float*)(mp + 0x30) : 0.f, mp ? *(const float*)(mp + 0x34) : 0.f, mp ? *(const float*)(mp + 0x38) : 0.f);
    rollback::diag(text);
}
naked void emjump_detour()
{
    __asm {
        call dword ptr [g_emjump_original]
        pushad
        push eax
        push edi
        call emjump_note
        popad
        ret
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

std::optional<std::string> CoopOnline::on_initialize() {
    if (!player_types::hook_installed) {   // player 1 built by us when a start names it (sdk/PlayerTypes.hpp)
        if (install_hook_absolute(player_types::kSite, hook1, &player_types::detour, &player_types::jmp_ret, 6)) {
            player_types::hook_installed = true;
        } else {
            spdlog::error("CoopOnline: failed to hook aRoom::setRoom's player 1 (0x40D899)");
        }
    }
    if (!session_save::install()) {   // saving keeps this machine's own save while it plays with the host's
        spdlog::error("CoopOnline: failed to hook sSave::getData (0x49F8F0)");
    }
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
    if (test_switch("DMC4_SHAKE_LOG")) {
        g_emjump_hook = std::make_unique<FunctionHook>(0x00804970, (uintptr_t)&emjump_detour);
        if (g_emjump_hook->create()) {
            g_emjump_original = g_emjump_hook->get_original();
        }
    }
    g_spada_hook = std::make_unique<FunctionHook>(0x0070FE70, (uintptr_t)&spada_detour);
    if (!g_spada_hook->create()) {
        return "Failed to hook uEm030Spada's effect update (0x70FE70)";
    }
    g_spada_original = g_spada_hook->get_original();
    if (test_switch("DMC4_SHL_LOG")) {
        g_shl_cast_hook = std::make_unique<FunctionHook>(0x0070EBAE, (uintptr_t)&shl_cast_detour);
        g_shl_kill_hook = std::make_unique<FunctionHook>(0x0070EBB7, (uintptr_t)&shl_kill_detour);
        if (!g_shl_cast_hook->create() || !g_shl_kill_hook->create()) {
            spdlog::error("CoopOnline: failed to hook uEm030Shl::moveFan's kills");
        }
        g_shl_effect_hook = std::make_unique<FunctionHook>(0x0070E89C, (uintptr_t)&shl_effect_detour);
        g_shl_gone_hook = std::make_unique<FunctionHook>(0x0070E8ED, (uintptr_t)&shl_gone_detour);
        if (!g_shl_effect_hook->create() || !g_shl_gone_hook->create()) {
            spdlog::error("CoopOnline: failed to hook uEm030Shl's effect kill");
        }
    }
    if (test_switch("DMC4_SHAKE_LOG")) {
        rollback::diag_writer = [](const char* text) {
            char line[400];
            snprintf(line, sizeof line, "%s f%d%s pass %u", text, g_tick_frame, g_sctx.g_resimulating ? " (again)" : "", g_tick_serial);
            probe_log(line);
        };
        // + uDamage::calc (sStylishCount::addComboGauge logs through combo_gauge_entry)
        // + sUnit::addBottom, uEnemy::grabMessage
        const uintptr_t sites[6] = {0x00531B60, 0x00531A80, 0x00531AF0, 0x008DC540, 0x0051BE10, 0x00734EE0};
        const uintptr_t detours[6] = {(uintptr_t)&shake_detour0, (uintptr_t)&shake_detour1, (uintptr_t)&shake_detour2,
            (uintptr_t)&spawn_detour, (uintptr_t)&hit_detour, (uintptr_t)&grab_detour};
        for (int i = 0; i < 6; ++i) {
            if (!sites[i]) {
                continue;
            }
            g_shake_hooks[i] = std::make_unique<FunctionHook>(sites[i], detours[i]);
            if (g_shake_hooks[i]->create()) {
                g_shake_original[i] = g_shake_hooks[i]->get_original();
            }
        }
    }
    // the game's counter for hit IDs (sMediator::getCollisionUniqueID 0x494990) lives in .data, which a rewind leaves:
    // a re-simulated attack took the next ID instead of the one it had, and the machines' IDs went apart
    rollback::add_range("uCollisionMgr::mCurrentUniqueID", (void*)0x00E558D4, 4);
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
        if (const char* v = test_switch("DMC4_TEST_STRAY_DRAW")) {
            sscanf_s(v, "%d:%d:%d", &g_stray_control, &g_stray_line, &g_stray_every);
            if (g_stray_every <= 0) {
                g_stray_every = 30;
            }
        }
    }
    if (auto res = install_hooks(this)) {
        return res;
    }
    spdlog::screen(fmt::format("netplay state_size: {} bytes", netplay_snapshot::state_bytes()));
    return std::nullopt;
}

// g_to_mission_menu: once a stage runs (player 1 is in it and the area is aGame), the area changes to aMission00 (the
// Mission Menu) as the game over screen's Mission Select does (sub_743880 case 6): sArea::changeArea (vtable +0x24,
// 0x8DB7C0) only files the request (sArea +0x3828), and sArea's move makes the change. Already in the Mission Menu:
// nothing to do.
static void back_to_mission_menu()
{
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

void CoopOnline::on_frame(fmilliseconds& dt) {
    player_types::enforce();   // the start's player 1 (Bloody Palace), from the room area's first frame
    if (g_test_leave_due) {   // DMC4_TEST_LEAVE: the Leave button, outside the session's tick
        g_test_leave_due = false;
        g_online_component.leave(true);
    }
    if (g_test_restart_due) {   // DMC4_TEST_RESTART
        g_test_restart_due = false;
        g_online_component.test_restart();
    }
    back_to_mission_menu();
    if (g_netplay) {
        g_netplay->on_frame();
    }
    spdlog::hehe_draw();
    spdlog::hehe_flush();
}

// Test switch DMC4_TEST_ROOM=<frames>: every <frames> session frames of an online session, every machine sends Bloody
// Palace on to the next floor at the start of that tick, as clearing a floor does: a room change on the same tick
// everywhere, so the session ends with the room and starts again in the next one (the session frame counts from 0 again
// there).
static int g_test_room_every = 0;
static void test_room_tick(void*)
{
    const int f = frame_hooks::tick_frame();
    if (g_test_room_every <= 0 || f <= 0 || f % g_test_room_every != 0) {
        return;
    }
    sArea* area = devil4_sdk::get_sArea();
    const int floor = area && area->aGamePtr ? area->aGamePtr->bp_floor : 0;
    if (floor <= 0 || floor >= 101 || !AreaJump::jump_to_bp_floor(floor + 1)) {
        return;
    }
    char text[80];
    snprintf(text, sizeof text, "test: room change to Bloody Palace floor %d at f%d%s", floor + 1, f,
        g_sctx.g_resimulating ? " (again)" : "");
    probe_log(text);
}

// Test switch DMC4_TEST_SPAWN=<every>:<most>: every <every> session frames, while the enemy line (15) holds fewer than
// <most> units, a ground enemy (scarecrows, Frost, Assault, Bianco Angelo in turn; flying ones never reach the water or
// the floor) is made above player 1 at the start of the tick, on every machine and in every re-run of the tick, as the
// game's own spawns are.
static int g_test_spawn_every = 0, g_test_spawn_most = 0;
static void test_spawn_tick(void*)
{
    const int f = frame_hooks::tick_frame();
    if (g_test_spawn_every <= 0 || f <= 0 || f % g_test_spawn_every != 0) {
        return;
    }
    const sUnit* su = devil4_sdk::get_sUnit();
    if (!su) {
        return;
    }
    int units = 0;
    for (uintptr_t u = (uintptr_t)su->mMoveLine[15].mTop; u && units < 1000; u = (uintptr_t)((const cUnit*)u)->mp_next_unit) {
        ++units;
    }
    if (units >= g_test_spawn_most) {
        return;
    }
    static constexpr SpawnableEnemyType kTypes[] = {SpawnableEnemyType::SCARECROW_LEG, SpawnableEnemyType::SCARECROW_ARM,
        SpawnableEnemyType::FROST, SpawnableEnemyType::ASSAULT, SpawnableEnemyType::SCARECROW_MEGA, SpawnableEnemyType::ANGELO_BIANCO};
    const SpawnableEnemyType type = kTypes[(f / g_test_spawn_every) % (sizeof kTypes / sizeof kTypes[0])];
    EnemySpawn::spawn_em00x(type);
    char text[80];
    snprintf(text, sizeof text, "test: enemy %d spawned at f%d (%d on line 15)%s", (int)type, f, units,
        g_sctx.g_resimulating ? " (again)" : "");
    probe_log(text);
}

// Test switches DMC4_TEST_LEAVE=<frame> / DMC4_TEST_QUIT=<frame>: on the forward tick of session frame <frame> (the
// first session that gets there), this machine leaves as the Leave button does (after the frame: the session can't end
// inside its own tick) or ends its process at once, as a crash or a closed window does. DMC4_TEST_RESTART=<frame> (on
// every machine): back to the Mission Menu with the lobby kept, where the command line's start starts a second run.
static void test_leave_tick(void*)
{
    const int f = frame_hooks::tick_frame();
    if (g_sctx.g_resimulating || f <= 0) {
        return;
    }
    char text[80];
    if (g_test_quit_at > 0 && f == g_test_quit_at) {
        snprintf(text, sizeof text, "test: quitting at f%d", f);
        probe_log(text);
        TerminateProcess(GetCurrentProcess(), 0);
    }
    if (g_test_leave_at > 0 && f == g_test_leave_at) {
        g_test_leave_at = 0;
        g_test_leave_due = true;
        snprintf(text, sizeof text, "test: leaving at f%d", f);
        probe_log(text);
    }
    if (g_test_restart_at > 0 && f == g_test_restart_at) {
        g_test_restart_at = 0;
        g_test_restart_due = true;
        snprintf(text, sizeof text, "test: back to the Mission Menu at f%d, for a second start", f);
        probe_log(text);
    }
}

void CoopOnline::on_config_load(const utility::Config& cfg) {
    netplay_test::configure_from_command_line();

    // Component selection: -netplay for online play, -stress for the stress test; the
    // harness/demo arguments imply the stress component. Otherwise restore the saved mode.
    select_mode_from_args();
    if (!g_netplay) {
        int saved = cfg.get<int>("coop_online_mode").value_or(0);
        if (saved < 0 || saved > 2) {
            saved = 0;
        }
        select_mode((NetplayMode)saved);
    }

    g_stress_component.on_config_load(cfg);

    g_smain_prelude_enabled = utility::check_argument("-netplay-prelude");

    g_online_split = cfg.get<bool>("netplay_split_screen").value_or(false);
    g_online_split_test = test_switch("DMC4_NET_SPLIT") != nullptr;
    if (const char* v = test_switch("DMC4_TEST_ROOM")) {
        g_test_room_every = std::atoi(v);
        frame_hooks::add(frame_hooks::TICK_START, &test_room_tick, nullptr, "netplay test room changes");
    }
    if (const char* v = test_switch("DMC4_TEST_SPAWN")) {
        g_test_spawn_every = std::atoi(v);
        const char* most = std::strchr(v, ':');
        g_test_spawn_most = most ? std::atoi(most + 1) : 12;
        frame_hooks::add(frame_hooks::TICK_START, &test_spawn_tick, nullptr, "netplay test enemy spawns");
    }
    if (const char* v = test_switch("DMC4_TEST_LEAVE")) {
        g_test_leave_at = std::atoi(v);
    }
    if (const char* v = test_switch("DMC4_TEST_QUIT")) {
        g_test_quit_at = std::atoi(v);
    }
    if (const char* v = test_switch("DMC4_TEST_RESTART")) {
        g_test_restart_at = std::atoi(v);
    }
    if (g_test_leave_at > 0 || g_test_quit_at > 0 || g_test_restart_at > 0) {
        frame_hooks::add(frame_hooks::TICK_START, &test_leave_tick, nullptr, "netplay test leave / quit");
    }
    g_heap_restore = cfg.get<bool>("netplay_heap_restore").value_or(true);
    g_heap_resource = cfg.get<bool>("netplay_heap_resource").value_or(false);
    g_heap_sound = cfg.get<bool>("netplay_heap_sound").value_or(false);
    heap_snapshot::set_optional_heaps(g_heap_resource, g_heap_sound);
    g_probe.enabled = cfg.get<bool>("netplay_probe").value_or(false);
    g_probe.depth = std::clamp(cfg.get<int>("netplay_probe_depth").value_or(8), 1, 30);
    g_probe.interval = std::clamp(cfg.get<int>("netplay_probe_interval").value_or(30), 1, 300);
    g_probe.made_up_first = cfg.get<bool>("netplay_probe_random_first").value_or(true);
    if (!g_probe.enabled) {
        probe_stop();
    }

    OnlineComponent& on = g_online_component;
    on.cfg_join = cfg.get<bool>("coop_online_join").value_or(false);
    if (const auto a = cfg.get("coop_online_host_address")) {
        on.cfg_join_address = *a;
    }
    on.cfg_host_port = (uint16_t)std::clamp(cfg.get<int>("coop_online_port").value_or(7000), 1, 65535);
    on.lobby_kind = on.cfg_join ? lobby::Kind::Join : lobby::Kind::Host;
    strncpy_s(on.join_address, on.cfg_join_address.c_str(), _TRUNCATE);
    on.host_port = on.cfg_host_port;

    if (g_mode == NetplayMode::Online) {
        g_online_component.arm_from_command_line();
    }
}

void CoopOnline::on_config_save(utility::Config& cfg) {
    cfg.set<int>("coop_online_mode", (int)g_mode);
    OnlineComponent& on = g_online_component;
    if (!on.armed_by_command_line) {
        on.cfg_join = on.lobby_kind == lobby::Kind::Join;
        on.cfg_join_address = on.join_address;
        on.cfg_host_port = on.host_port;
    }
    cfg.set<bool>("coop_online_join", on.cfg_join);
    cfg.set("coop_online_host_address", on.cfg_join_address);
    cfg.set<int>("coop_online_port", on.cfg_host_port);
    g_stress_component.on_config_save(cfg);
    cfg.set<bool>("netplay_heap_restore", g_heap_restore);
    cfg.set<bool>("netplay_split_screen", g_online_split);
    cfg.set<bool>("netplay_heap_resource", g_heap_resource);
    cfg.set<bool>("netplay_heap_sound", g_heap_sound);
    cfg.set<bool>("netplay_probe", g_probe.enabled);
    cfg.set<int>("netplay_probe_depth", g_probe.depth);
    cfg.set<int>("netplay_probe_interval", g_probe.interval);
    cfg.set<bool>("netplay_probe_random_first", g_probe.made_up_first);
}

// Test switch DMC4_TRACE_UNIT_ALLOCS: each moving water (uInteractiveWater) and its two Unit-heap buffers (+0xF0 the
// vertices, 0x1E000 bytes; +0x104 the force list, 0x2000), as the heap's block list sees them, logged when that changes:
// a buffer outside any block is memory the heap hands out again while the water still writes it.
static void water_state(uintptr_t water, char* out, size_t n)
{
    auto where = [](uintptr_t p, char* text, size_t size) {
        uintptr_t block = 0;
        uint32_t bytes = 0;
        const char* heap = heap_snapshot::locate(p, block, bytes);
        if (!heap) {
            snprintf(text, size, "%08X in no heap", (unsigned)p);
        } else if (!block) {
            snprintf(text, size, "%08X %s, in no block", (unsigned)p, heap);
        } else {
            snprintf(text, size, "%08X %s block %08X +%X of %X", (unsigned)p, heap, (unsigned)block, (unsigned)(p - block), bytes);
        }
    };
    char w[64], v[64], f[64];
    where(water, w, sizeof w);
    where(*(const uintptr_t*)(water + 0xF0), v, sizeof v);
    where(*(const uintptr_t*)(water + 0x104), f, sizeof f);
    snprintf(out, n, "water %s; vertices %s; forces %s", w, v, f);
}
static void watch_water(uintptr_t water)
{
    // the last move's vertex scratch use (its tail quads start at +0x178 and end 80 bytes on; WaterWakes.hpp), logged from
    // 0x18000 bytes up as it grows
    static uintptr_t most_water = 0;
    static uint32_t most = 0;
    const uintptr_t vb = *(const uintptr_t*)(water + 0xF0), tail = *(const uintptr_t*)(water + 0x178);
    if (water != most_water) {
        most_water = water;
        most = 0;
    }
    if (tail > vb && tail - vb < 0x40000) {
        const uint32_t used = (uint32_t)(tail - vb) + 80;
        if (used > most && used >= 0x18000) {
            most = used;
            char text[120];
            snprintf(text, sizeof text, "water %08X: its last move used %X of 1E000 vertex bytes, at f%d%s", (unsigned)water, used,
                g_tick_frame, g_sctx.g_resimulating ? " (again)" : "");
            probe_log(text);
        }
    }
    char state[200];
    water_state(water, state, sizeof state);
    if (water == g_watched_water && std::strcmp(state, g_water_state) == 0) {
        return;
    }
    g_watched_water = water;
    std::memcpy(g_water_state, state, sizeof state);
    char line[260];
    snprintf(line, sizeof line, "%s at f%d%s", state, g_tick_frame, g_sctx.g_resimulating ? " (again)" : "");
    probe_log(line);
}

// Test switch DMC4_TRACE_PLMODELS: at every stage start and end, Nero's models and archive in the resource table (path,
// count, attr, state), local play included, to compare what a room change keeps with and without a session.
static void trace_player_models(const char* when)
{
    static const bool on = test_switch("DMC4_TRACE_PLMODELS") != nullptr;
    const uintptr_t manager = on ? *(const uintptr_t*)0x00E552D0 : 0;
    if (!manager) {
        return;
    }
    static const char* const wanted[] = {"model\\game\\pl000\\pl000", "model\\game\\pl000\\pl000_01", "model\\game\\pl000\\pl000_02", "model\\game\\pl000\\pl000_03", "rom\\player\\uPlayerNero"};
    char line[200];
    snprintf(line, sizeof line, "plmodels %s, session %d", when, g_netplay && g_netplay->get_session() ? 1 : 0);
    probe_log(line);
    const uintptr_t* slots = (const uintptr_t*)(manager + 0x1038);
    for (int i = 0; i < 0x2000; ++i) {
        const uintptr_t r = slots[i];
        if (!r) {
            continue;
        }
        for (const char* w : wanted) {
            if (!std::strcmp((const char*)r + 4, w)) {
                snprintf(line, sizeof line, "  %08X %s count %d attr %08X state %08X vtable %08X", (unsigned)r, w,
                    *(const int32_t*)(r + 0x44), *(const uint32_t*)(r + 0x48), *(const uint32_t*)(r + 0x4C),
                    *(const uint32_t*)r);
                probe_log(line);
            }
        }
    }
}

void CoopOnline::on_stage_start() {
    trace_player_models("stage start");
    static const bool watch = test_switch("DMC4_TRACE_UNIT_ALLOCS") != nullptr;
    water_wakes::set_watch(watch ? &watch_water : nullptr);
    // Safety net: a stage can load before on_config_load ran, so re-check the arguments.
    if (!g_netplay) {
        select_mode_from_args();
    }
    if (!netplay_test::wait_for_recorder()) {
        g_stress_component.failed = true;
        netplay_test::page_failed();
        netplay_test::complete("harness_error", 0);
        return;
    }
    probe_stop();
    if (g_netplay) {
        static constexpr uint32_t kStageRngSeed = 0xB16B00B5;
        mt_random_init(kStageRngSeed, mt_random_global());
        g_netplay->on_stage_start();
    }
    // The stage seed is the pin, taken here and not inside start_session so no end_session in
    // between can clear it: the session's first save runs before any tick (g_tick_rng_fresh)
    // and records this seed, whatever the machines' differing connect waits drew before it.
}

void CoopOnline::on_stage_end() {
    trace_player_models("stage end");
    probe_stop();
    if (g_netplay) {
        g_netplay->on_stage_end();
    }
    netplay_test::complete(g_stress_component.desyncs ? "desync" : "stage_end",
        g_stress_component.desyncs);
}

namespace coop_online {

bool online()
{
    return g_mode == NetplayMode::Online;
}

void set_online(bool on)
{
    if (on) {
        select_mode(NetplayMode::Online);
    } else if (g_mode == NetplayMode::Online) {
        select_mode(NetplayMode::None);
    }
}

bool rules_from_host()
{
    return online() && lobby::is_open() && !lobby::host();
}

bool rules_fixed()
{
    return online() && g_rules_fixed;
}

bool session_armed()
{
    return online() && g_online_component.session_wanted();
}

int local_player()
{
    return online() ? g_online_component.local_control : 0;
}

const char* player_status(int player)
{
    if (!online() || !lobby::is_open()) {
        return "";
    }
    if (player == g_online_component.local_control) {
        return _("this machine");
    }
    const lobby::Peer& p = lobby::peer(player);
    if (!p.connected) {
        return _("waiting");
    }
    if (p.build != lobby::build_id()) {
        return _("connected, another build");
    }
    return p.where == lobby::Where::Stage ? _("connected, in a stage")
        : p.where == lobby::Where::MissionMenu ? _("connected, in the Mission Menu") : _("connected");
}

void draw_panel()
{
    if (online()) {
        g_online_component.draw_ui();
    }
}

} // namespace coop_online
