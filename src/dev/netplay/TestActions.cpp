#include "dev/netplay/TestActions.hpp"
#include "dev/netplay/NetplayDiagnostics.hpp"
#include "dev/netplay/NetplayResync.hpp"
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/OnlineSession.hpp"
#include "sdk/Devil4.hpp"
#include "sdk/FrameHooks.hpp"
#include "sdk/MtRandom.hpp"
#include "sdk/aGame.hpp"
#include "sdk/cUnit.hpp"
#include "sdk/sArea.hpp"
#include "sdk/sUnit.hpp"
#include "mods/AreaJump.hpp"
#include "mods/EnemySpawn.hpp"
#include "gekkonet.h"
#include <cstdint>
#include <cstdio>

static int g_test_leave_at = 0, g_test_quit_at = 0;   // DMC4_TEST_LEAVE / DMC4_TEST_QUIT (test_leave_tick)
static bool g_test_leave_due = false;
static int g_test_restart_at = 0;                     // DMC4_TEST_RESTART (test_leave_tick)
static bool g_test_restart_due = false;

namespace test_actions {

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

void configure()
{
    static bool attempted = false;
    if (attempted) {
        return;
    }
    attempted = true;
    const netplay_settings::Settings::TestSettings& test = netplay_settings::get().test;
    g_test_room_every = test.room_every;
    g_test_spawn_every = test.spawn_every;
    g_test_spawn_most = test.spawn_most;
    g_test_leave_at = test.leave_at;
    g_test_quit_at = test.quit_at;
    g_test_restart_at = test.restart_at;
    if (test.room_every >= 0) {
        frame_hooks::add(frame_hooks::TICK_START, &test_room_tick, nullptr, "netplay test room changes");
    }
    if (test.spawn_every > 0) {
        frame_hooks::add(frame_hooks::TICK_START, &test_spawn_tick, nullptr, "netplay test enemy spawns");
    }
    if (test.leave_at >= 0 || test.quit_at >= 0 || test.restart_at >= 0) {
        frame_hooks::add(frame_hooks::TICK_START, &test_leave_tick, nullptr, "netplay test leave / quit");
    }
}

void on_frame()
{
    if (g_test_leave_due) {   // DMC4_TEST_LEAVE: the Leave button, outside the session's tick
        g_test_leave_due = false;
        g_online_component.leave(OnlineComponent::LeaveKind::Menu);
    }
    if (g_test_restart_due) {   // DMC4_TEST_RESTART
        g_test_restart_due = false;
        g_online_component.test_restart();
    }
}

void desync(const GekkoGameEvent* event, const SimCtx& ctx)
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

bool pause(int local_control)
{
    // Test switch DMC4_TEST_PAUSE=<frame>:<control>:<length>: that control presses Start once its machine has run
    // <frame>, and again <length> frames later
    static int test_presses = 0;   // a process-lifetime latch: it survives a session restart
    const netplay_settings::PauseTest& pause = netplay_settings::get().test.pause;
    if (pause.frame >= 0 && local_control == pause.control && test_presses < 2 &&
        g_rs_last_forward >= pause.frame + test_presses * pause.length) {
        ++test_presses;
        char text[64];
        snprintf(text, sizeof text, "test pause: Start at f%d", g_rs_last_forward);
        probe_log(text);
        return true;
    }
    return false;
}

void rng_skew(int local_control)
{
    const netplay_settings::RngSkew& skew = netplay_settings::get().test.rng_skew;
    if (skew.amount != 0 || skew.control != -1) {
        // test switch DMC4_TEST_RNG_SKEW=<n>:<player index>: that machine's random stream is thrown off before
        // the stage loads, as menus leave it on a real machine (on_stage_start's seed has to make it not matter)
        const int n = skew.amount;
        const int control = skew.control;
        if (control == local_control) {
            uint32_t* mt = (uint32_t*)kMtRandom;
            for (uint32_t i = 0; i < kMtRandomWords; ++i) {
                mt[i] ^= (uint32_t)n * 2654435761u + i;
            }
            probe_log("test: this machine's random stream thrown off");
        }
    }
}

} // namespace test_actions
