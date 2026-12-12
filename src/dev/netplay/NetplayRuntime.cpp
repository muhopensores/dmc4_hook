#include "dev/coop/Coop.hpp"
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/NetplayDemo.hpp"
#include "dev/netplay/OnlineSession.hpp"
#include "dev/netplay/NetplayDiagnostics.hpp"
#include "utility/ScreenLog.hpp"
#include "utility/CommandLineArgs.hpp"
#include "Mods.hpp"
#include <cstdlib>
#include <windows.h>

void fatal_msgbox(const char* text)
{
    MessageBoxA(NULL, text, "DMC4", MB_ICONERROR);
    std::abort();
}

uint32_t mix32(uint32_t h)
{
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    h *= 0x846CA68Bu;
    h ^= h >> 16;
    return h;
}

double qpc_ms(int64_t a, int64_t b)
{
    static const double per_ms = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return (double)f.QuadPart / 1000.0;
    }();
    return (double)(b - a) / per_ms;
}

Coop* get_coop_mod()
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

NetplayMode g_mode = NetplayMode::None;

bool reseeding()
{
    return !netplay_settings::get().test.no_reseed && g_mode == NetplayMode::Online;
}

// Swapping modes ends the old component's session first; the new one starts its own
// session from its UI or from on_stage_start().
void select_mode(NetplayMode mode) {
    if (g_mode == mode) {
        return;
    }
    if (g_mode == NetplayMode::Online) {
        g_online_component.leave();   // the lobby's port, the armed connect and the host's rules go with it
    } else if (g_netplay) {
        g_netplay->end_session();
    } else if (g_demo.raw()) {
        g_demo.finish();
    }
    g_netplay = mode == NetplayMode::Online ? (NetplayComponent*)&g_online_component
        : mode == NetplayMode::Stress ? (NetplayComponent*)&g_stress_component
        : nullptr;
    g_mode = mode;
    utility::screen(fmt::format("netplay mode: {}",
        mode == NetplayMode::Online ? "online"
        : mode == NetplayMode::Stress ? "stress test" : "none"), 0xFF9ACDFF);

    if (g_netplay) {
        g_netplay->ctx = &g_sctx;
        install_fault_logger();   // faults go to netplay_online_<pid>.log
    }
}

// Explicit startup modes override the saved mode.
bool select_mode_from_args() {
    if (utility::check_argument("-netplay")) {
        select_mode(NetplayMode::Online);
        return true;
    }
    const Demo::Mode demo = Demo::requested();
    if (Demo::is_raw(demo)) {
        select_mode(NetplayMode::None);
        return true;
    }
    if (demo != Demo::Mode::Off || utility::check_argument("-stress")
        || utility::check_argument("-netplay-run") || utility::check_argument("-netplay-log")) {
        select_mode(NetplayMode::Stress);
        return true;
    }
    return false;
}

// The base's empty virtuals: the two components override them, the base keeps the vtable linkable.
NetplayComponent::~NetplayComponent() = default;
void NetplayComponent::start_session(uint8_t, uint8_t) {}
void NetplayComponent::end_session() {}
void NetplayComponent::before_move(sDevil4Main*) {}
void NetplayComponent::move(sDevil4Main*) {}
void NetplayComponent::after_move(sDevil4Main*) {}
void NetplayComponent::on_frame() {}
void NetplayComponent::on_stage_start() {}
void NetplayComponent::on_stage_end() {}
void NetplayComponent::draw_ui() {}
GekkoSession* NetplayComponent::get_session() { return nullptr; }

SimCtx g_sctx = {};         // Simulation Context
NetplayComponent* g_netplay = nullptr;
