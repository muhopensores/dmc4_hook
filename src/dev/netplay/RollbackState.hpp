#pragma once
// Devil4State save/restore cost and the GekkoSession pump.
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/HeapSnapshot.hpp"
#include "dev/netplay/NetplayDiagnostics.hpp"
#include "dev/netplay/NetplayResync.hpp"
#include "dev/coop/Coop.hpp"
#include "dev/coop/CoopContext.hpp"
#include "sdk/Players.hpp"
#include "dev/netplay/SessionSave.hpp"
#include "sdk/sDevil4Main.hpp"
#include "sdk/sUnit.hpp"
#include "sdk/MtRandom.hpp"
#include "sdk/Rollback.hpp"
#include "utility/ScreenLog.hpp"
#include "gekkonet.h"

// the tick's observation state (defined in NetplaySimulation.cpp)
extern uint32_t g_tick_serial;
extern uint32_t g_tick_input_hash;
extern uint32_t g_tick_pad_hash[2];
extern uint32_t g_tick_raw_hash[2];
extern bool g_tick_rng_fresh;
extern bool g_place_players;
extern bool g_rng_watch;
extern std::map<int, std::vector<uint32_t>> g_rng_by_frame;
extern std::map<int, std::vector<std::string>> g_rng_stacks_by_frame;
extern std::vector<uint32_t> g_rng_eips;
extern std::vector<std::string> g_rng_stacks;
extern uint32_t g_rng_salt;
extern bool reseeding();
extern void restore_tick_rng();
extern void pin_tick_rng_from_live();
extern void hold_fps_lock(bool on);
extern void arm_rng_watch();
#ifdef _DEBUG
void verify_restore_roundtrip(sDevil4Main* main, const unsigned char* state, uint32_t len, uint64_t sim_time_us);
#endif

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
        static const bool shake_log = netplay_settings::get().diag.shake_log;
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
                for (int line : { 15, 16 }) {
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
                static const bool emj_raw = netplay_settings::get().diag.emj_raw;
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
                static const bool cam_raw = netplay_settings::get().diag.cam_raw;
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
                    for (uintptr_t mgr : { pl + 0x1DD4, pl + 0x1DF8 }) {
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
        static const bool unit_hash = netplay_settings::get().diag.unit_hash;
        static const int unit_upto = (int)netplay_settings::get().diag.unit_upto;
        if (unit_hash && (int)event->data.save.frame <= unit_upto) {
            const int f = (int)event->data.save.frame;
            hash_units(g_unit_hashes[f]);
            static const int keep = (int)netplay_settings::get().diag.unit_keep;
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
            utility::screen(fmt::format("netplay capture failed: {}", reason), 0xFF4C4CFF);
            return false;
        }
        pin_tick_rng_from_live();
        unsigned char* buffer   = event->data.save.state;
        const uint32_t capacity = netplay_snapshot::state_bytes(); // allocated bytes, not the entry's length
        uint32_t written        = 0;
        if (!netplay_snapshot::pack_into(buffer, capacity, written, snapshot, reason)) {
            utility::screen(fmt::format("netplay pack failed: {} (stopped at {} of capacity {}, {}p {}e)", reason, written, capacity,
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
                note_latest_save((int)event->data.save.frame, crc_bytes, crc_len);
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
        utility::screen(fmt::format("netplay heap save failed at f{}: {}{}", event->data.save.frame, why,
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
            utility::screen(fmt::format("netplay unpack failed: {}", reason), 0xFF4C4CFF);
            return false;
        }
        if (heap_restoring()) {
            if (!heap_snapshot::load((int)event->data.load.frame)) {
                utility::screen(fmt::format("netplay heap load failed at f{}: {}", event->data.load.frame,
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
            utility::screen(fmt::format("netplay restore failed at f{}: {}", event->data.load.frame, reason), 0xFF4C4CFF);
            return false;
        }
        pin_tick_rng_from_live();
#ifdef _DEBUG
        verify_restore_roundtrip(main, event->data.load.state, event->data.load.state_len, ctx.g_simTimeUs);
#endif
        return true;
    }
};

extern Devil4State g_devil4_state;

struct SaveEventCost {
    double ms = 0.0;
    uint32_t events = 0;
};

SaveEventCost save_event_cost();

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

SessionPumpResult pump_gekko_events(GekkoSession* session, sDevil4Main* main, SimCtx& ctx, int input_players);
