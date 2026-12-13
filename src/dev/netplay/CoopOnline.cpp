#include "CoopOnline.hpp"
#include "dev/netplay/BattleSnapshot.hpp"
#include "dev/netplay/HeapSnapshot.hpp"
#include "dev/netplay/Lobby.hpp"
#include "dev/netplay/MainHook.hpp"
#include "dev/netplay/NetplayDemo.hpp"
#include "dev/netplay/NetplayDiagnostics.hpp"
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/NetplaySettings.hpp"
#include "dev/netplay/NetplaySimulation.hpp"
#include "dev/netplay/NetplayTestHarness.hpp"
#include "dev/netplay/OnlineSession.hpp"
#include "dev/netplay/RollbackProbe.hpp"
#include "dev/netplay/SessionSave.hpp"
#include "dev/netplay/StressSession.hpp"
#include "dev/netplay/TestActions.hpp"
#include "sdk/MtRandom.hpp"
#include "sdk/PlayerTypes.hpp"
#include "sdk/Rollback.hpp"
#include "sdk/LocalWorld.hpp"
#include "sdk/sUnit.hpp"
#include "sdk/Devil4.hpp"
#include "sdk/cUnit.hpp"
#include <cstring>
#include "utility/ScreenLog.hpp"

// The Mod facade: the required correctness hooks, the settings load/save order, and the
// per-frame callbacks that dispatch to the active component. Everything else lives in the
// netplay_* modules (see COOP_ONLINE_REFACTOR_PLAN.md).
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
    if (auto res = install_simulation_hooks(this)) {
        return res;
    }
    if (auto res = install_main_hooks(this)) {
        return res;
    }
    utility::screen(fmt::format("netplay state_size: {} bytes", netplay_snapshot::state_bytes()));
    return std::nullopt;
}

void CoopOnline::on_frame(fmilliseconds& dt) {
    player_types::enforce();   // the start's player 1 (Bloody Palace), from the room area's first frame
    test_actions::on_frame();  // DMC4_TEST_LEAVE / DMC4_TEST_RESTART: deferred outside the session's tick
    online_back_to_menu();
    if (g_netplay) {
        g_netplay->on_frame();
    }
    //spdlog::hehe_draw();
    //spdlog::hehe_flush();
}

void CoopOnline::on_config_load(const utility::Config& cfg) {
    {
        static bool attempted = false;
        if (!attempted) {
            attempted = true;
            netplay_test::configure_from_command_line();
        }
    }
    netplay_settings::load(cfg);
    install_diagnostics();
    if (!select_mode_from_args() && !g_netplay) {
        select_mode((NetplayMode)netplay_settings::get().mode);
    }
    // The lobby's address, port and side, whatever the mode: Online can be switched on later (the Co-op panel's
    // set_online), and the save below writes them back.
    g_online_component.load_settings();
    heap_snapshot::set_optional_heaps(netplay_settings::get().heap.resource, netplay_settings::get().heap.sound);
    if (!netplay_settings::get().probe.enabled) {
        probe_stop();
    }
    test_actions::configure();
    if (netplay_settings::get().prelude) {
        utility::screen(fmt::format("netplay: tail replay on (bisect full {})",
            replay_tail_full() ? "on" : "off"), 0xFF9ACDFF);
    }
    if (g_mode == NetplayMode::Online) {
        g_online_component.arm_from_command_line();
    }
}

void CoopOnline::on_config_save(utility::Config& cfg) {
    g_online_component.save_settings();
    netplay_settings::save(cfg, (int)g_mode);
}

// sShader's shader-constant pool (sShader::allocConstantHandle 0x8FEC80 / freeConstantHandle 0x8FEC10: a bitmap of 512
// words at sShader +0x605C; a handle = word | bit position << 12 | size << 24) goes back with the frames. uModel::setModel
// frees a model's skinning handles (SkinRemap) and allocates new ones from it; a rewind across a model swap (Vergil's Devil
// Trigger forms, his clones) restored the model's old handles while the pool kept the forward run's, so two models could
// share one skinning buffer and one drew with the other's bone palette (stretched geometry with a sane simulation,
// 2026-12-13). Restored with the frames, the replay allocates exactly as the forward run did. A load then marks again the
// handles of the models on the local world's line (made outside the simulation, so the saved frame may predate them): their
// handles stay theirs. A local model freed during the undone ticks keeps its bits until the room ends (a harmless leak).
namespace {
constexpr uintptr_t kShaderInstance = 0x00E55700;   // sShader::mpInstance
constexpr uintptr_t kEnvelopeBitmap = 0x605C;       // sShader::mEnvelope[512]
constexpr size_t kEnvelopeWords = 512;
constexpr uintptr_t kModelDti = 0x00EADDC0;         // uModel::DTI
constexpr uintptr_t kDtiParent = 0x10;              // MtDTI::mp_parent
constexpr uintptr_t kGetDtiSlot = 0x10;             // cUnit vtable: getDTI
constexpr uintptr_t kSkinRemap = 0x17C, kSkinRemapNum = 0x27C;   // uModel::SkinRemap[64], SkinRemapNum

uint32_t* envelope_bitmap()
{
    const uintptr_t shader = *reinterpret_cast<const uintptr_t*>(kShaderInstance);
    return shader ? reinterpret_cast<uint32_t*>(shader + kEnvelopeBitmap) : nullptr;
}

bool is_model(uintptr_t unit)
{
    const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(unit);
    if (!vtable) {
        return false;
    }
    using GetDti = uintptr_t(__thiscall*)(uintptr_t);
    uintptr_t dti = reinterpret_cast<GetDti>(*reinterpret_cast<const uintptr_t*>(vtable + kGetDtiSlot))(unit);
    for (int depth = 0; dti && depth < 32; ++depth, dti = *reinterpret_cast<const uintptr_t*>(dti + kDtiParent)) {
        if (dti == kModelDti) {
            return true;
        }
    }
    return false;
}

// the bits a handle holds, set again (the inverse of freeConstantHandle)
void claim_handle(uint32_t* bitmap, uint32_t handle)
{
    if (handle == 0xFFFFFFFFu) {
        return;
    }
    const uint32_t word = handle & 0xFFF;
    const uint32_t bit_position = (handle >> 12) & 0x1F;
    const uint32_t registers = handle >> 24;
    if (word >= kEnvelopeWords || registers == 0 || registers + bit_position > 21) {
        return;
    }
    bitmap[word] |= ((1u << registers) - 1u) << bit_position;
}

void save_shader_handles(std::vector<uint8_t>& out)
{
    const uint32_t* bitmap = envelope_bitmap();
    if (!bitmap) {
        return;
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(bitmap);
    out.insert(out.end(), bytes, bytes + kEnvelopeWords * sizeof(uint32_t));
}

void load_shader_handles(const uint8_t* in, size_t bytes)
{
    uint32_t* bitmap = envelope_bitmap();
    if (!bitmap || bytes != kEnvelopeWords * sizeof(uint32_t)) {
        return;
    }
    std::memcpy(bitmap, in, bytes);
    sUnit* units = devil4_sdk::get_sUnit();
    if (!units || !local_world::enabled()) {
        return;
    }
    int walked = 0;
    for (cUnit* unit = (cUnit*)units->mMoveLine[local_world::kLine].mTop; unit && walked < 4096;
         unit = unit->mp_next_unit, ++walked) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(unit);
        if (!local_world::contains(address) || !is_model(address)) {
            continue;
        }
        const uint32_t count = *reinterpret_cast<const uint32_t*>(address + kSkinRemapNum);
        const uint32_t* handles = reinterpret_cast<const uint32_t*>(address + kSkinRemap);
        for (uint32_t index = 0; index < count && index < 64; ++index) {
            claim_handle(bitmap, handles[index]);
        }
    }
}
} // namespace

static void register_shader_handles()
{
    static bool registered = false;
    if (registered || !envelope_bitmap()) {
        return;
    }
    registered = true;
    rollback::add("sShader constant handles", &save_shader_handles, &load_shader_handles);
    uintptr_t block = 0;
    uint32_t bytes = 0;
    const char* heap = heap_snapshot::locate(reinterpret_cast<uintptr_t>(envelope_bitmap()), block, bytes);
    spdlog::info("CoopOnline: sShader constant handles at {:x} go back with the frames (heap: {})",
        reinterpret_cast<uintptr_t>(envelope_bitmap()), heap ? heap : "none, not otherwise rewound");
}

void CoopOnline::on_stage_start() {
    trace_player_models("stage start");
    register_shader_handles();
    set_water_watch();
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
    } else if (const auto demo = Demo::requested(); Demo::is_raw(demo)) {
        g_demo.start(demo);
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
    g_demo.finish();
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
    return online() && online_rules_fixed();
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
