#include "dev/netplay/RollbackProbe.hpp"
#include "dev/coop/Coop.hpp"
#include "sdk/Players.hpp"
#include "sdk/sUnit.hpp"
#include "sdk/sDevil4Main.hpp"
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/HeapSnapshot.hpp"
#include "sdk/sArea.hpp"
#include "sdk/Devil4.hpp"
#include "dev/netplay/AllocatorThings.hpp"
#include "GuiFunctions.hpp"
#include "sdk/LocalWorld.hpp"
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/NetplayInput.hpp"
#include "dev/netplay/NetplayDemo.hpp"
#include "dev/netplay/NetplaySimulation.hpp"
#include "dev/netplay/NetplayDiagnostics.hpp"
#include "utility/ScreenLog.hpp"
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <algorithm>

#pragma region rollback_probe
void sound_after_rewind();   // below, with the sound hooks

// Rollback probe, on one machine without a session: every `interval` frames the last `depth` frames are
// simulated again from the heap snapshot, first with made-up input (a mispredicted run whose attacks, jumps
// and shots the rewind has to undo), then with the input they really had, and heap_snapshot's verify compares
// every page the window wrote with the original run. GekkoNet's stress session can't find this kind of miss:
// it re-simulates with the same input. Results also go to netplay_probe.log in the game folder.
RollbackProbe g_probe;

bool g_probe_replay = false;   // the rollback probe's re-run ticks (no GekkoNet event)
static bool g_probe_coop = false;     // test switch DMC4_PROBE_COOP: a second player with random input

static volatile LONG g_probe_faults = 0;
const char* g_probe_phase = "forward";   // what the probe is simulating (fault / watch logs)
int g_probe_tick = 0;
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

// arm_rng_watch lives in NetplayDiagnostics.cpp (the watch state is shared)

void probe_stop()
{
    if (g_probe.running) {
        heap_snapshot::end();
        g_probe.running = false;
        clear_tick_rng_pin();
    }
}

// Buttons, the left stick and the triggers at random: face buttons, shoulders and the d-pad, never
// Select / L3 / R3 / Start (bits 0-3: the pause menu).
NetplayInputInfo probe_made_up_input(const NetplayInputInfo& real, uint32_t& previous_on)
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
    const bool ok = (!netplay_settings::get().probe.random_first || probe_rerun(main, base, true)) && probe_rerun(main, base, false);
    g_sctx.g_resimulating = false;
    if (!ok) {
        // the state is whatever the failed step left: stop probing rather than build on it
        char line[160];
        snprintf(line, sizeof line, "probe f%d: load failed (%s), probe stopped", p.frame, heap_snapshot::stats().last_error);
        probe_log(line);
        netplay_settings::get().probe.enabled = false;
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
    static const bool quiet = netplay_settings::get().diag.probe_vary;   // many probes: the checked-state lines only
    if (!quiet && (result.pages_differing || result.data_bytes_differing)) {
        char line[256];
        snprintf(line, sizeof line, "probe f%d depth %d%s: %u of %u pages differ, .data (not restored) %u bytes",
            p.frame, netplay_settings::get().probe.depth,
            netplay_settings::get().probe.random_first ? " made-up first" : "", result.pages_differing,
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

void probe_frame(sDevil4Main* main)
{
    RollbackProbe& p = g_probe;
    // test switch DMC4_PROBE_COOP: a second (idle) Coop player, armed as netplay arms it
    static bool coop_armed = false;
    if (!coop_armed && netplay_settings::get().diag.probe_coop) {
        coop_armed = true;
        g_probe_coop = true;
        if (class Coop* coop = get_coop_mod()) {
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
    static const int settle = netplay_settings::get().diag.probe_settle;   // test switch
    if (!p.running && (!room || player_info::count() == 0 || ++p.settled < settle)) {
        clear_tick_rng_pin();
        run_simulation_tick(main, nullptr, g_sctx);
        return;
    }
    if (!p.running) {
        clear_tick_rng_pin();
        if (!heap_snapshot::begin(netplay_settings::get().probe.depth + 4)) {
            netplay_settings::get().probe.enabled = false;
            utility::screen(fmt::format("rollback probe: {}", heap_snapshot::stats().last_error), 0xFF4C4CFF);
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
            if (netplay_settings::get().diag.watch_unit) {
                g_watch_address = unit + netplay_settings::get().diag.watch_offset;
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
        if (traced && traced != armed && !netplay_settings::get().diag.watch_unit) {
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
    const bool random_live = netplay_settings::get().test.random_live != netplay_settings::RandomLive::Off;
    static uint32_t random_previous = 0;
    if (random_live) {
        live = probe_made_up_input(live, random_previous);
    }
    // test switch DMC4_PROBE_VARY: rewinds as online makes them, 1-8 frames deep every 1-4 frames
    static const bool vary = netplay_settings::get().diag.probe_vary;
    static int vary_depth = 8, vary_interval = 1;
    const int depth = vary ? vary_depth : netplay_settings::get().probe.depth;
    const int base = p.frame - 1 - depth;
    if (!random_live && p.frame - p.last_probe >= (vary ? vary_interval : netplay_settings::get().probe.interval) && base >= 0 &&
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

bool fixed_timing_wanted()
{
    return g_netplay != nullptr || (netplay_settings::get().probe.enabled && !g_demo.raw());
}

void draw_rollback_ui()
{
    if (!ImGui::CollapsingHeader("Rollback state")) {
        return;
    }
    const bool session = g_netplay && g_netplay->get_session();
    ImGui::BeginDisabled(session);
    bool heap_restore = netplay_settings::get().heap.restore;
    ImGui::Checkbox("Restore from heap pages", &heap_restore);
    netplay_settings::get().heap.restore = heap_restore;
    ImGui::EndDisabled();
    ImGui::SameLine();
    gui::help_marker("On: a rollback puts back the game's own memory (its heaps, page by page), so everything the "
        "mispredicted frames did is undone. Off: only the fields the battle snapshot lists are restored. "
        "Takes effect at the next session.");
    ImGui::BeginDisabled(session || g_probe.running);
    bool heap_resource = netplay_settings::get().heap.resource;
    if (ImGui::Checkbox("Also the Resource heap", &heap_resource)) {
        netplay_settings::get().heap.resource = heap_resource;
        heap_snapshot::set_optional_heaps(heap_resource, netplay_settings::get().heap.sound);
    }
    ImGui::SameLine();
    gui::help_marker("Rolls back the heap loaded files live in as well. The loader thread uses it too.");
    bool heap_sound = netplay_settings::get().heap.sound;
    if (ImGui::Checkbox("Also the Sound heap", &heap_sound)) {
        netplay_settings::get().heap.sound = heap_sound;
        heap_snapshot::set_optional_heaps(netplay_settings::get().heap.resource, heap_sound);
    }
    ImGui::SameLine();
    gui::help_marker("Rolls back the sound system's heap as well. The sound thread uses it too.");
    ImGui::EndDisabled();

    const heap_snapshot::Stats& s = heap_snapshot::stats();
    if (!s.installed || s.heap_count == 0) {
        ImGui::TextDisabled("heap snapshot unavailable: %s", s.last_error);
    }
    bool probe_enabled = netplay_settings::get().probe.enabled;
    if (ImGui::Checkbox("Rollback probe", &probe_enabled) && !probe_enabled) {
        probe_stop();
    }
    netplay_settings::get().probe.enabled = probe_enabled;
    ImGui::SameLine();
    gui::help_marker("Without a session: every few frames the last frames are simulated again, first with "
        "random input, then with the real input, and the game's memory is compared with the first run. "
        "Mismatches show here and go to netplay_probe.log. Play normally while it runs.");
    ImGui::BeginDisabled(g_probe.running);
    int probe_depth = netplay_settings::get().probe.depth;
    ImGui::SliderInt("Probe depth", &probe_depth, 1, 30);
    netplay_settings::get().probe.depth = probe_depth;
    ImGui::SameLine();
    gui::help_marker("Frames rewound by each probe.");
    ImGui::EndDisabled();
    int probe_interval = netplay_settings::get().probe.interval;
    ImGui::SliderInt("Probe interval", &probe_interval, 1, 300);
    netplay_settings::get().probe.interval = probe_interval;
    ImGui::SameLine();
    gui::help_marker("Frames between probes.");
    bool probe_random_first = netplay_settings::get().probe.random_first;
    ImGui::Checkbox("Random input first", &probe_random_first);
    netplay_settings::get().probe.random_first = probe_random_first;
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
static void __stdcall devil4_main_move_loop(sDevil4Main* main);   // defined in MainHook.cpp

#pragma endregion
