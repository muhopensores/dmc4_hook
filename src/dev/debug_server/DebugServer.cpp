#include <cstring>
#include "DebugServer.hpp"
#include "Server.hpp"
#include "Tools.hpp"
#include "../../sdk/FrameHooks.hpp"
#include "../../sdk/TestSwitch.hpp"
#include <cstdlib>
#include <spdlog/spdlog.h>

bool DebugServer::mod_enabled = false;
int DebugServer::server_port = 13350;
bool DebugServer::dev_tools_at_start = false;

namespace {

std::string g_error;
bool g_cfg_enabled = false;   // the cfg's debug_server_enabled
// test switch DMC4_DEBUG_SERVER: on, with Dev tools, whatever the cfg says (test instances); the cfg keeps its own values
bool forced()
{
    static const char* const v = test_switch("DMC4_DEBUG_SERVER");
    static const bool on = v != nullptr && std::strcmp(v, "0") != 0;
    return on;
}

bool forced_off()   // test switch DMC4_DEBUG_SERVER=0: off whatever the cfg says (a second instance on the same port)
{
    static const char* const v = test_switch("DMC4_DEBUG_SERVER");
    static const bool off = v != nullptr && std::strcmp(v, "0") == 0;
    return off;
}

void drain_jobs(void*) {
    debug_server::sdl_frame();       // load_gen first, so this frame's jobs see the new one
    debug_server::input_frame();     // a step a job starts this frame runs from the next one
    debug_server::on_game_frame();
    debug_server::actions_frame();
    debug_server::drive_frame();     // after the jobs: a camera or a walk set this frame applies at once
}

void apply(bool on) {
    if (on) {
        // test switch DMC4_DEBUG_PORT: this instance's port (a second instance on one PC), the setting left as it is
        static const char* test_port = test_switch("DMC4_DEBUG_PORT");
        const int port = test_port ? std::atoi(test_port) : DebugServer::server_port;
        if (!debug_server::start(port, g_error)) {
            spdlog::error("DebugServer: {}", g_error);
            DebugServer::mod_enabled = false;
        } else {
            g_error.clear();
        }
    } else {
        debug_server::stop();
    }
}

} // namespace

std::optional<std::string> DebugServer::on_initialize() {
    debug_server::install_log_sink();
    debug_server::register_tools();
    if (!frame_hooks::install() || !frame_hooks::add(frame_hooks::FRAME_END, drain_jobs, nullptr, "DebugServer"))
        spdlog::error("DebugServer: no frame hook; game-thread tools will time out");
    return Mod::on_initialize();
}

namespace {
// Test switch DMC4_PRESENT_STATS: Present-to-Present times (this runs in the Present hook, on the render thread), every
// 300 presents a line with their spread and the game frames (FRAME_END) counted meanwhile; a present over 40 ms at once.
// For stutter that the game thread's own frame clock doesn't show (2026-12-01).
void present_stats() {
    static const bool on = test_switch("DMC4_PRESENT_STATS") != nullptr;
    if (!on) return;
    static LARGE_INTEGER freq{}, last{}, start{};
    static std::vector<float> ms;
    static uint64_t game0 = 0;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        last = start = now;
        game0 = frame_hooks::frames();
        ms.reserve(320);
        return;
    }
    const float d = static_cast<float>(static_cast<double>(now.QuadPart - last.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart));
    last = now;
    ms.push_back(d);
    if (d > 40.0f)
        spdlog::info("PresentStats: present took {:.1f} ms at {:.1f} s", d,
                     static_cast<double>(now.QuadPart - start.QuadPart) / static_cast<double>(freq.QuadPart));
    if (ms.size() < 300) return;
    std::vector<float> s = ms;
    std::sort(s.begin(), s.end());
    const auto pct = [&](double p) { return s[(std::min)(s.size() - 1, static_cast<size_t>(p * s.size()))]; };
    int over20 = 0, over25 = 0, under12 = 0;
    for (const float x : s) { over20 += x > 20.0f; over25 += x > 25.0f; under12 += x < 12.0f; }
    const uint64_t g = frame_hooks::frames();
    spdlog::info("PresentStats: {} presents, {} game frames: median {:.2f}, p5 {:.2f}, p95 {:.2f}, p99 {:.2f}, max {:.1f} ms; "
                 "over 20 ms {}, over 25 ms {}, under 12 ms {}", s.size(), g - game0, pct(0.5), pct(0.05), pct(0.95), pct(0.99),
                 s.back(), over20, over25, under12);
    game0 = g;
    ms.clear();
}
} // namespace

void DebugServer::on_frame(fmilliseconds&) {
    debug_server::screenshot_present();
    present_stats();
}

void DebugServer::on_config_load(const utility::Config& cfg) {
    server_port = cfg.get<int>("debug_server_port").value_or(13350);
    g_cfg_enabled = cfg.get<bool>("debug_server_enabled").value_or(false);
    mod_enabled = (g_cfg_enabled || forced()) && !forced_off();
    dev_tools_at_start = cfg.get<bool>("debug_server_dev_tools").value_or(false);
    debug_server::set_dev_tools(dev_tools_at_start || forced());
    if (mod_enabled) apply(true);
}

void DebugServer::on_config_save(utility::Config& cfg) {
    cfg.set<int>("debug_server_port", server_port);
    cfg.set<bool>("debug_server_enabled", forced() || forced_off() ? g_cfg_enabled : mod_enabled);
    cfg.set<bool>("debug_server_dev_tools", dev_tools_at_start);   // the cfg's choice, not this session's checkbox
}

void DebugServer::on_gui_frame(int display) {
    if (display != DISPLAY_SYSTEM_A) return;
    ImGui::PushID("DebugServer");
    if (ImGui::Checkbox(_("Debug server (DebugServer)"), &mod_enabled)) apply(mod_enabled);
    ImGui::SameLine();
    help_marker(_("Lets tools talk to the running game: Claude through MCP, Albam and scripts through the same calls. "
                  "Listens on this PC only (127.0.0.1), at the port below, path /mcp. Off by default."));
    if (ImGui::TreeNode(_("Debug server details"))) {
        ImGui::SetNextItemWidth(sameLineItemWidth);
        ImGui::InputInt(_("Port"), &server_port);
        ImGui::SameLine();
        help_marker(_("Takes effect the next time the server starts (switch it off and on)."));
        if (debug_server::running())
            ImGui::Text(_("Listening on http://127.0.0.1:%d/mcp"), debug_server::port());
        else if (!g_error.empty())
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", g_error.c_str());
        else
            ImGui::TextDisabled("%s", _("Not running"));
        bool dev = debug_server::dev_tools();
        if (ImGui::Checkbox(_("Dev tools"), &dev)) debug_server::set_dev_tools(dev);
        ImGui::SameLine();
        help_marker(_("Lets the server's tools change the game: write memory, call functions, enter rooms, show text, "
                      "spawn and delete units, change mod settings. For this session only; it starts on only when "
                      "dmc4_hook.cfg has debug_server_dev_tools = true (for test runs)."));
        for (const auto& c : debug_server::recent_calls())
            ImGui::BulletText("%s %s %.1f ms", c.tool.c_str(), c.ok ? "ok" : "error", c.ms);
        ImGui::TreePop();
    }
    ImGui::PopID();
}
