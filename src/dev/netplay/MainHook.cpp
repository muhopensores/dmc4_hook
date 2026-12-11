// The sDevil4Main::move hooks: fixed timing, the native tail, and the cost counters.
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/MainHook.hpp"
#include "dev/netplay/FramePacer.hpp"
#include "sdk/FrameHooks.hpp"
#include "sdk/LocalWorld.hpp"
#include "sdk/PresentationRng.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/NetplayTestHarness.hpp"
#include "dev/netplay/NetplayDemo.hpp"
#include "dev/netplay/RollbackProbe.hpp"
#include "dev/netplay/NetplaySimulation.hpp"
#include "sdk/sDevil4Main.hpp"
#include "utility/FunctionHook.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <windows.h>

void __stdcall devil4_main_move_loop(sDevil4Main* main);   // the presented-frame move driver (MainHook.cpp)

static std::unique_ptr<FunctionHook> g_smain_move_timing_hook;
static std::unique_ptr<FunctionHook> g_sDevil4Main_update_loop_hook;
static const uintptr_t g_sDevil4Main_loop_jmp_back = 0x008AF04C;
// The first instruction after the tail block (0x8AF04C..0x8AF13B in the IDB): the save-error
// check that closes sDevil4Main::move. A presented frame without a forward tick jumps here
// after running only the presentation systems, so tail-only state stays where its tick left it
// (see g_native_tail_due).
static const uintptr_t g_sDevil4Main_tail_post_jmp_back = 0x008AF13D;

double g_cost_wait_ms = 0.0;
double g_cost_loop_ms = 0.0;
bool g_native_tail_due = false;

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

void __stdcall devil4_main_move_loop(sDevil4Main* main)
{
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
            if (!netplay_settings::get().test.no_route) {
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
        if (netplay_settings::get().probe.enabled && !g_demo.raw()) {
            probe_frame(main);
        } else {
            probe_stop();
            clear_tick_rng_pin();
            g_demo.raw_input();
            run_simulation_tick(main, nullptr, g_sctx);
        }
    }

    // main->mpCollision->sync(); // actually a nullsub :shrug:
}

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

std::optional<std::string> install_main_hooks(CoopOnline* mod) {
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
