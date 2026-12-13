// Desync evidence, RNG histories, memory watch, traces, and the fault logger.
#include "dev/netplay/NetplayDiagnostics.hpp"
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/NetplaySimulation.hpp"
#include "dev/netplay/RollbackState.hpp"
#include "dev/netplay/RollbackProbe.hpp"
#include "dev/coop/Coop.hpp"
#include "sdk/Players.hpp"
#include "sdk/sUnit.hpp"
#include "sdk/sDevil4Main.hpp"
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/HeapSnapshot.hpp"
#include "sdk/Devil4.hpp"
#include "dev/water/WaterWakes.hpp"
#include "sdk/LocalWorld.hpp"
#include "utility/ScreenLog.hpp"
#include <map>
#include <string>
#include <vector>
#include <unordered_map>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <algorithm>

// the resync controller's latest saves of recent frames (defined in NetplayResync.cpp)
extern std::map<int, std::vector<uint8_t>> g_latest_saves;
// the thread running the ticks; on any other the thunks only pass through (defined in NetplaySimulation.cpp)
extern DWORD g_pres_thread;

#pragma region rng_watch
std::vector<uint32_t> g_rng_eips;
std::map<int, std::vector<uint32_t>> g_rng_by_frame;
std::vector<std::string> g_rng_stacks;                  // the stacks of draws from DMC4_RNG_STACK's caller
std::map<int, std::vector<std::string>> g_rng_stacks_by_frame;

// diagnostics (DMC4_UNIT_HASH): every unit's bytes hashed in 256-byte chunks at each save, written out at the first desync
// (netdump/units_<pid>_f<n>.bin: per unit its move line and place in it, vtable, bytes, then its chunk hashes, words that
// point into a heap hashed as 0: the two processes' heaps lie at other addresses), to find the first unit that differs
std::map<int, std::vector<uint32_t>> g_unit_hashes;
static std::vector<uint8_t> g_committed(0x10000);
void hash_units(std::vector<uint32_t>& out)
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
            char tag[8];
            snprintf(tag, sizeof tag, ",%d,", line);
            static const std::string& raw_list = netplay_settings::get().diag.unit_raw;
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
void flush_latest_saves(int frame)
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
                for (const std::string& stack : g_rng_stacks_by_frame[f]) {
                    std::fprintf(out, "stack%s%c", stack.c_str(), 10);
                }
                for (uint32_t eip : draws->second) {
                    std::fprintf(out, "%08X\n", eip);
                }
                std::fclose(out);
            }
        }
    }
}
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

std::vector<DesyncSample> g_desync_samples;
int g_dump_count = 0;             // netdump files written this process
static constexpr int kDumpLimit = 256;   // desync-every-frame otherwise floods disk
bool g_dumped_history = false;    // the first desync also flushes the save window


void reset_desync_diff()
{
    g_desync_samples.clear();
    g_dump_count = 0;
    g_dumped_history = false;
}

void note_saved_state(int frame, uint32_t checksum, const unsigned char* bytes, uint32_t len)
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
        utility::screen(fmt::format("netdump: failed to open {}", name), 0xFF4C4CFF);
        return;
    }
    const size_t written = std::fwrite(sample.bytes.data(), 1, sample.bytes.size(), f);
    std::fclose(f);
    ++g_dump_count;
    utility::screen(fmt::format("netdump: {} ({} of {} bytes)", name, written,
        sample.bytes.size()), 0xFF9ACDFF);
}

void dump_desync_states(int frame, uint32_t local, uint32_t remote)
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
std::vector<DesyncSample> g_desync_samples;
int g_dump_count = 0;
bool g_dumped_history = false;
void reset_desync_diff() {}
void note_saved_state(int frame, uint32_t checksum, const unsigned char* bytes, uint32_t len) {}
void dump_desync_states(int frame, uint32_t local, uint32_t remote) {}
#endif

// Restoring the same bytes twice and running one tick from each must produce the same bytes. When
// it does not, the tick reads something the snapshot does not carry: the first differing offset
// names the field, and no amount of GekkoNet frame bookkeeping is involved. Runs at most 10 times
// per process.
#ifdef _DEBUG
void probe_tick_determinism(sDevil4Main* main, const netplay_snapshot::BattleSnapshot& state, SimCtx& ctx)
{
    if (!netplay_settings::get().stress.tick_probe) {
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
            utility::screen(fmt::format("tick determinism probe: restore failed: {}", reason), 0xFF4C4CFF);
            return;
        }
        pin_tick_rng_from_live();
        run_simulation_tick(main, nullptr, ctx);
        if (!netplay_snapshot::capture_battle(main, ctx.g_simTimeUs, pass_state[pass], reason)) {
            utility::screen(fmt::format("tick determinism probe: capture failed: {}", reason), 0xFF4C4CFF);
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
            utility::screen(fmt::format("tick determinism probe: capture failed: {}", reason), 0xFF4C4CFF);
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
        utility::screen("tick determinism probe: two ticks from the same state agree",
            0xFF9ACDFF);
    } else if (first_diff == common) {
        utility::screen(fmt::format("tick determinism probe: lengths {} vs {}", len[0], len[1]),
            0xFF4C4CFF);
    } else {
        utility::screen(fmt::format("TICK not a function of state at {:#X}: {:02X} vs {:02X}, {} of {} bytes",
            first_diff, bytes[0][first_diff], bytes[1][first_diff], differs, common), 0xFF4C4CFF);
        spdlog::error("netplay: tick diverges from an identical restored state at byte {}", first_diff);
    }
}
#else
void probe_tick_determinism(sDevil4Main*, const netplay_snapshot::BattleSnapshot&, SimCtx&) {}
#endif
#pragma endregion

#pragma region fault_watch
// The probe's log, or in an online session one per process (two instances share the game folder in loopback tests).
void probe_log(const char* text)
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
uintptr_t g_watch_address = 0;           // test switch DMC4_WATCH=<hex offset in the Unit heap>: writes logged
volatile LONG g_watch_hits = 0;
int g_watch_from = 0;                    // DMC4_WATCH_FROM: the watch logs from this probe frame
bool g_watch_frustum = false;            // DMC4_WATCH_FRUSTUM: sCamera's viewport-0 frustum writes
bool g_watch_speed = false;              // DMC4_WATCH_SPEED: sDevil4Main's mGlobalSpeed writes
bool g_watch_perm = false;               // diag_watch_perm: a player's cancel-permission byte writes
int g_watch_perm_player = 0;             // diag_perm_player: which player (1 = player 1, 2 = player 2)
bool g_watch_joint = false;              // diag_watch_joint: a unit's joint 0 world matrix writes
int g_watch_joint_line = 0;              // diag_joint_line: the move line to take the joint unit from (0 = player 1)
constexpr DWORD kArmWatch = 0xE0D40001;
uintptr_t g_watched_water = 0;   // DMC4_TRACE_UNIT_ALLOCS: the last water watch_water saw, and its state
char g_water_state[200] = {};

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

// The same scan as words (the header's stack entries): absolute addresses, the dump's "dll" line names the module
static std::vector<uint32_t> stack_words(const CONTEXT& c)
{
    std::vector<uint32_t> words;
    static const uintptr_t dll = (uintptr_t)GetModuleHandleA("dinput8.dll");
    const uint32_t* sp = (const uint32_t*)c.Esp;
    for (int i = 0; i < 512 && (int)words.size() < 10; ++i) {
        const uint32_t v = sp[i];
        const bool game = v >= 0x00401000 && v < 0x00B85000;
        const bool ours = v >= dll && v < dll + 0x1500000;
        if (game || ours) {
            words.push_back(v);
        }
    }
    return words;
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
        static const bool rng_hist = netplay_settings::get().diag.rng_hist;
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
        static const uint32_t stack_of = netplay_settings::get().diag.rng_stack;
        if (stack_of && c.Eip == 0x00405603 && *(const uint32_t*)c.Esp == stack_of && g_rng_stacks.size() < 64) {
            char stack[200];
            stack_addresses(c, stack, sizeof stack);
            g_rng_stacks.emplace_back(stack);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && (c.Dr6 & 1)) {
        c.Dr6 = 0;
        static const int watch_from = netplay_settings::get().diag.watch_from;
        g_watch_from = watch_from;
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
    // with the Unit heap traced (DMC4_TRACE_UNIT_ALLOCS), every fault gets the registers' alloc / free history: a fault
    // through a freed block (a stale pointer after a rewind) names who made and who freed it
    const bool with_history = in_allocator || netplay_settings::get().diag.trace_units;
    if (c.Eip == 0x008AFE42) {
        // which move line holds the dead unit (esi), the unit before it, and what its first word was in the frames kept
        if (const sUnit* su = (const sUnit*)*(const uintptr_t*)0x00E552CC) {
            for (int ln = 0; ln < 32; ++ln) {
                uintptr_t prev = 0;
                int n = 0;
                for (uintptr_t u = (uintptr_t)su->mMoveLine[ln].mTop; u && n < 4096; prev = u, u = *(uintptr_t*)(u + 8), ++n) {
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
            const int n = with_history ? local_world::unit_alloc_history(probe, history, 8) : 0;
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

void arm_rng_watch()
{
    static bool armed = false;
    if (!armed && netplay_settings::get().diag.watch_perm) {
        // player 1's cancel permissions (uPlayer +0x1E14): every write, with its code and value, kept per tick like the
        // random draws (netdump/rng_<pid>_f<n>.txt at the first desync)
        const int which = netplay_settings::get().diag.perm_player;   // 1 = player 1, 2 = player 2
        const uintptr_t pl = player_info::player(which < 0 ? 0 : which);
        if (!pl) {
            return;
        }
        armed = true;
        g_watch_perm = true;
        g_watch_perm_player = which;
        install_fault_logger();
        g_watch_address = pl + 0x1E14;
        g_rng_watch = true;
        g_watch_values = true;
        RaiseException(kArmWatch, 0, 0, nullptr);
        return;
    }
    if (!armed && netplay_settings::get().diag.watch_joint) {
        // player 1's joint 0 world matrix, translation x (uModel +0x2E4 mpJoint, 0x90 a joint, world matrix +0x50)
        // DMC4_WATCH_JOINT=<move line>: the first unit there with joints and lock-on spheres (uActor +0xEF0); 0 = player 1
        const int line = (int)netplay_settings::get().diag.joint_line;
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
        g_watch_joint = true;
        g_watch_joint_line = line;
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
    if (!armed && netplay_settings::get().diag.watch_frustum) {
        armed = true;
        g_watch_frustum = true;
        install_fault_logger();
        g_watch_address = *(const uintptr_t*)0x00E552D4 + 0x60;   // sCamera::mpInstance, viewport 0's frustum
        RaiseException(kArmWatch, 0, 0, nullptr);
        return;
    }
    if (!armed && netplay_settings::get().diag.watch_speed) {
        armed = true;
        g_watch_speed = true;
        install_fault_logger();
        g_watch_address = *(const uintptr_t*)0x00E5574C + 0x74;   // sDevil4Main::mpInstance, mGlobalSpeed
        g_speed_watch = true;
        RaiseException(kArmWatch, 0, 0, nullptr);
        return;
    }
    if (armed || !netplay_settings::get().diag.rng_watch) {
        return;
    }
    armed = true;
    install_fault_logger();
    g_watch_address = 0x00EAD070;   // MtRandom (0xEAC6B0) mti, +0x9C0
    g_rng_watch = true;
    RaiseException(kArmWatch, 0, 0, nullptr);
}

void install_fault_logger()
{
    static PVOID handler = AddVectoredExceptionHandler(1, probe_fault_logger);
    (void)handler;
}
#pragma endregion

#pragma region diag_hooks
// diagnostics (DMC4_SHAKE_LOG): every camera shake request (uDevilCamera::vibReq 0x531B60, its edi form 0x531A80,
// vib2Req 0x531AF0), with the tick and who asked, in the probe / online log
static std::unique_ptr<FunctionHook> g_shake_hooks[6];
static uintptr_t g_shake_original[6];

// a unit as both machines name it: its move line and place there (0xFFFFFFFF = not on a line)
uint32_t unit_tag(uintptr_t unit)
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
#pragma endregion

#pragma region traces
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

void set_water_watch()
{
    static const bool watch = netplay_settings::get().diag.trace_units;
    water_wakes::set_watch(watch ? &watch_water : nullptr);
}

// Test switch DMC4_TRACE_PLMODELS: at every stage start and end, Nero's models and archive in the resource table (path,
// count, attr, state), local play included, to compare what a room change keeps with and without a session.
void trace_player_models(const char* when)
{
    static const bool on = netplay_settings::get().diag.trace_models;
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
#pragma endregion

void install_diagnostics()
{
    static bool attempted = false;
    if (attempted) {
        return;
    }
    attempted = true;
    g_watch_from = netplay_settings::get().diag.watch_from;
    if (netplay_settings::get().diag.shake_log) {
        g_emjump_hook = std::make_unique<FunctionHook>(0x00804970, (uintptr_t)&emjump_detour);
        if (g_emjump_hook->create()) {
            g_emjump_original = g_emjump_hook->get_original();
        }
    }
    if (netplay_settings::get().diag.shl_log) {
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
    if (netplay_settings::get().diag.shake_log) {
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
    install_fault_logger();
}

SaveEventCost save_event_cost()
{
    return { Devil4State::s_save_event_ms, Devil4State::s_save_events };
}

// sStylishCount::addComboGauge's style draw (called from the combo hook in NetplaySimulation.cpp)
void __stdcall log_style(uint32_t from, uint32_t type, uint32_t a, uint32_t b, uint32_t c)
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

#ifdef _DEBUG
void verify_restore_roundtrip(sDevil4Main* main, const unsigned char* loaded, uint32_t loaded_len, uint64_t sim_time)
{
    static netplay_snapshot::BattleSnapshot again{};
    static unsigned char scratch[netplay_snapshot::kWireScratchBytes];
    const char* reason = nullptr;
    if (!netplay_snapshot::capture_battle(main, sim_time, again, reason)) {
        utility::screen(fmt::format("restore round trip: capture failed: {}", reason), 0xFF4C4CFF);
        return;
    }
    uint32_t written = 0;
    if (!netplay_snapshot::pack_into(scratch, netplay_snapshot::state_bytes(), written, again, reason)) {
        utility::screen(fmt::format("restore round trip: pack failed: {}", reason), 0xFF4C4CFF);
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
            utility::screen(fmt::format("RESTORE not lossless: {} bytes loaded, {} captured",
                loaded_len, written), 0xFF4C4CFF);
        }
        return;
    }
    utility::screen(fmt::format("RESTORE not lossless at {:#X}: applied {:02X} captured {:02X}, {} of {} bytes",
        first_diff, loaded[first_diff], scratch[first_diff], differs, len), 0xFF4C4CFF);
    spdlog::error("netplay: restore is not the inverse of capture at byte {}", first_diff);
}
#else
inline void verify_restore_roundtrip(sDevil4Main* main, const unsigned char* loaded, uint32_t loaded_len, uint64_t sim_time) {}
#endif
