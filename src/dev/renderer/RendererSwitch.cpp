#include "RendererSwitch.hpp"
#include "../../sdk/ConfigFile.hpp"
#include "../../utility/Config.hpp"
#include <spdlog/spdlog.h>
#include <cstring>
#include <string>

namespace renderer_switch {
namespace {

constexpr uintptr_t kImportDirect3DCreate9 = 0x00B85374;   // the game's import table: d3d9!Direct3DCreate9
constexpr uintptr_t kImportPerfGetStatus   = 0x00B85370;   // d3d9!D3DPERF_GetStatus

Kind        g_running = Kind::vanilla;
bool        g_decided = false;
HMODULE     g_module = nullptr;
std::string g_note;          // what install_early did, logged once the log is up
Kind        g_chosen = Kind::vanilla;   // the menu's choice (for the next start)

std::wstring game_dir() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring p(path);
    return p.substr(0, p.find_last_of(L"\\/") + 1);
}

std::wstring module_path(HMODULE m) {
    wchar_t path[MAX_PATH] = {};
    if (m) GetModuleFileNameW(m, path, MAX_PATH);
    return path;
}

bool same_folder(const std::wstring& file, const std::wstring& dir) {
    return file.size() > dir.size() && _wcsnicmp(file.c_str(), dir.c_str(), dir.size()) == 0 &&
           file.find_first_of(L"\\/", dir.size()) == std::wstring::npos;
}

Kind parse(const std::string& s) {
    if (_stricmp(s.c_str(), "dxvk") == 0) return Kind::dxvk;
    if (_stricmp(s.c_str(), "remix") == 0) return Kind::remix;
    return Kind::vanilla;
}

bool exports_remix(HMODULE m) {
    return m && (GetProcAddress(m, "remixapi_InitializeLibrary") || GetProcAddress(m, "remixapi_initializeLibrary"));
}

bool write_import(uintptr_t slot, FARPROC fn) {
    DWORD old = 0;
    if (!fn || !VirtualProtect(reinterpret_cast<void*>(slot), 4, PAGE_READWRITE, &old)) return false;
    *reinterpret_cast<FARPROC*>(slot) = fn;
    VirtualProtect(reinterpret_cast<void*>(slot), 4, old, &old);
    return true;
}

} // namespace

const char* name(Kind k) {
    switch (k) {
    case Kind::dxvk: return "dxvk";
    case Kind::remix: return "remix";
    default: return "vanilla";
    }
}

void install_early() {
    const std::wstring dir = game_dir();
    const HMODULE imported = GetModuleHandleW(L"d3d9.dll");
    g_module = imported;
    {
        utility::Config cfg(config_file::name());
        g_chosen = parse(cfg.get("renderer").value_or("vanilla"));
    }
    // a d3d9.dll in the game folder was loaded with the game: it decides (DXVK or Remix installed the old way)
    if (same_folder(module_path(imported), dir)) {
        g_running = exports_remix(imported) ? Kind::remix : Kind::dxvk;   // (no other d3d9.dll is installed that way)
        g_note = "the game folder's d3d9.dll is in use (" + std::string(name(g_running)) + "); the renderer choice (" +
                 name(g_chosen) + ") applies once it's moved out";
        return;
    }
    g_decided = true;
    if (g_chosen == Kind::vanilla) {
        g_running = Kind::vanilla;
        g_note = "vanilla (the system's d3d9.dll)";
        return;
    }
    const std::wstring path = dir + L"renderers\\" + (g_chosen == Kind::dxvk ? L"dxvk" : L"remix") + L"\\d3d9.dll";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        g_note = std::string("renderers\\") + name(g_chosen) + "\\d3d9.dll isn't there: vanilla instead";
        return;
    }
    // (startup_proc runs from the game's entry point, outside the loader lock: loading a DLL is fine here)
    const HMODULE m = LoadLibraryW(path.c_str());
    FARPROC create = m ? GetProcAddress(m, "Direct3DCreate9") : nullptr;
    if (!create || !write_import(kImportDirect3DCreate9, create)) {
        g_note = std::string("renderers\\") + name(g_chosen) + "\\d3d9.dll didn't load (error " + std::to_string(GetLastError()) +
                 "): vanilla instead";
        return;
    }
    write_import(kImportPerfGetStatus, GetProcAddress(m, "D3DPERF_GetStatus"));
    g_module = m;
    g_running = g_chosen;
    g_note = std::string(name(g_chosen)) + " (renderers\\" + name(g_chosen) + "\\d3d9.dll)";
}

HMODULE d3d9_module() { return g_module ? g_module : GetModuleHandleW(L"d3d9.dll"); }
Kind running() { return g_running; }
bool decided() { return g_decided; }

} // namespace renderer_switch

using namespace renderer_switch;

std::optional<std::string> RendererSwitch::on_initialize() {
    spdlog::info("Renderer: {}", g_note);
    return Mod::on_initialize();
}

void RendererSwitch::on_gui_frame(int) {
    const char* labels[] = { _("Vanilla (Direct3D 9)"), _("DXVK (Vulkan)"), _("RTX Remix") };
    int choice = static_cast<int>(g_chosen);
    ImGui::SetNextItemWidth(sameLineItemWidth);
    if (ImGui::Combo(_("Renderer"), &choice, labels, 3)) g_chosen = static_cast<Kind>(choice);
    ImGui::SameLine();
    help_marker(_("Which d3d9.dll the game draws with. Vanilla is the system's; DXVK and RTX Remix are loaded from the game "
                  "folder's renderers\\dxvk and renderers\\remix (each holding that renderer's d3d9.dll). The game sets up "
                  "its renderer once at startup, so a change applies from the next start. A d3d9.dll left in the game folder "
                  "itself is loaded by Windows before the hook and wins: move it into renderers\\ to choose."));
    ImGui::Indent(lineIndent);
    ImGui::TextDisabled(_("Running: %s"), g_note.c_str());
    if (g_decided && g_chosen != g_running) ImGui::TextDisabled(_("Restart the game to switch."));
    ImGui::Unindent(lineIndent);
}

void RendererSwitch::on_config_load(const utility::Config& cfg) {
    g_chosen = parse(cfg.get("renderer").value_or(name(g_chosen)));
}

void RendererSwitch::on_config_save(utility::Config& cfg) { cfg.set("renderer", std::string(name(g_chosen))); }
