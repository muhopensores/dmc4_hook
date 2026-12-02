#include "RendererSwitch.hpp"
#include "../../sdk/ConfigFile.hpp"
#include "../../utility/Config.hpp"
#include <spdlog/spdlog.h>
#include <atomic>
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
Kind        g_wanted = Kind::vanilla;   // the choice this start was made with
bool        g_fell_back = false;        // the wanted renderer couldn't be loaded: vanilla instead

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

// DXVK subclasses the game window while fullscreen (its D3D9WindowProc: borderless through WM_NCCALCSIZE, focus handling)
// and can only take its procedure off when nothing subclassed the window after it. Here three things do (dmc4_hook's
// message hook, DirectInput's subclass, OpenGL32's for NVIDIA's Vulkan present), so on leaving fullscreen DXVK's procedure
// stayed in the chain without its record: the windowed window lost its border (WM_NCCALCSIZE still eaten), messages
// stopped reaching the game (Alt+Enter dead), and going fullscreen again hooked it a second time, a loop round the chain
// -> stack overflow in USER32 (0xc000041d), 2026-12-02. So DXVK's own SetWindowLong calls that would install a window
// procedure inside its module are refused (it's told the current one, as if installed): it never joins the chain. The
// game handles focus itself, and DXVK sets the fullscreen window's style with GWL_STYLE, which still goes through.
uintptr_t g_dxvk_lo = 0, g_dxvk_hi = 0;           // DXVK's image
std::atomic<int> g_refused{ 0 };
LONG(WINAPI* g_set_long_a)(HWND, int, LONG) = nullptr;
LONG(WINAPI* g_set_long_w)(HWND, int, LONG) = nullptr;

bool dxvk_proc(int index, LONG value) {
    const uintptr_t v = static_cast<uintptr_t>(static_cast<ULONG>(value));
    return index == GWL_WNDPROC && v >= g_dxvk_lo && v < g_dxvk_hi;
}
LONG WINAPI dxvk_set_window_long_a(HWND w, int index, LONG value) {
    if (dxvk_proc(index, value)) { ++g_refused; return GetWindowLongA(w, GWL_WNDPROC); }
    return g_set_long_a(w, index, value);
}
LONG WINAPI dxvk_set_window_long_w(HWND w, int index, LONG value) {
    if (dxvk_proc(index, value)) { ++g_refused; return GetWindowLongW(w, GWL_WNDPROC); }
    return g_set_long_w(w, index, value);
}

// `m`'s import of `dll`!`fn` pointed at `repl`; the old target in `*orig`. False when it has no such import.
bool patch_module_import(HMODULE m, const char* dll, const char* fn, void* repl, void** orig) {
    auto* base = reinterpret_cast<uint8_t*>(m);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        if (_stricmp(reinterpret_cast<const char*>(base + d->Name), dll) != 0) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto* by = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(by->Name), fn) != 0) continue;
            DWORD old = 0;
            if (!VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), PAGE_READWRITE, &old)) return false;
            *orig = reinterpret_cast<void*>(slots->u1.Function);
            slots->u1.Function = reinterpret_cast<uintptr_t>(repl);
            VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), old, &old);
            return true;
        }
    }
    return false;
}

// DXVK's window procedure kept off the game window (above). False when its imports weren't found.
bool keep_dxvk_off_window(HMODULE m) {
    auto* base = reinterpret_cast<uint8_t*>(m);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    g_dxvk_lo = reinterpret_cast<uintptr_t>(base);
    g_dxvk_hi = g_dxvk_lo + nt->OptionalHeader.SizeOfImage;
    void* a = nullptr;
    void* w = nullptr;
    const bool ok_a = patch_module_import(m, "USER32.dll", "SetWindowLongA", reinterpret_cast<void*>(&dxvk_set_window_long_a), &a);
    const bool ok_w = patch_module_import(m, "USER32.dll", "SetWindowLongW", reinterpret_cast<void*>(&dxvk_set_window_long_w), &w);
    if (ok_a) g_set_long_a = reinterpret_cast<decltype(g_set_long_a)>(a);
    if (ok_w) g_set_long_w = reinterpret_cast<decltype(g_set_long_w)>(w);
    return ok_a && ok_w;
}

bool write_import(uintptr_t slot, FARPROC fn) {
    DWORD old = 0;
    if (!fn || !VirtualProtect(reinterpret_cast<void*>(slot), 4, PAGE_READWRITE, &old)) return false;
    *reinterpret_cast<FARPROC*>(slot) = fn;
    VirtualProtect(reinterpret_cast<void*>(slot), 4, old, &old);
    return true;
}

} // namespace

bool borderless_now() {
    if (g_running != Kind::dxvk || g_dxvk_lo == 0) return false;
    const uintptr_t render = *reinterpret_cast<const uintptr_t*>(0xE552D8);   // sRender::mpInstance
    return render && *reinterpret_cast<const uint8_t*>(render + 0x21) != 0;  // +0x21: fullscreen (the game's Alt+Enter reads it)
}

void refresh_frame(HWND wnd) {
    if (wnd && borderless_now())
        SetWindowPos(wnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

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
    g_wanted = g_chosen;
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
        g_fell_back = true;
        return;
    }
    // (startup_proc runs from the game's entry point, outside the loader lock: loading a DLL is fine here)
    const HMODULE m = LoadLibraryW(path.c_str());
    FARPROC create = m ? GetProcAddress(m, "Direct3DCreate9") : nullptr;
    if (!create || !write_import(kImportDirect3DCreate9, create)) {
        g_note = std::string("renderers\\") + name(g_chosen) + "\\d3d9.dll didn't load (error " + std::to_string(GetLastError()) +
                 "): vanilla instead";
        g_fell_back = true;
        return;
    }
    write_import(kImportPerfGetStatus, GetProcAddress(m, "D3DPERF_GetStatus"));
    g_module = m;
    g_running = g_chosen;
    g_note = std::string(name(g_chosen)) + " (renderers\\" + name(g_chosen) + "\\d3d9.dll)";
    if (g_chosen == Kind::dxvk)
        g_note += keep_dxvk_off_window(m) ? "; its window procedure kept off the game window"
                                          : "; its SetWindowLong imports weren't found (window switching may misbehave)";
}

HMODULE d3d9_module() { return g_module ? g_module : GetModuleHandleW(L"d3d9.dll"); }
Kind running() { return g_running; }
bool decided() { return g_decided; }

} // namespace renderer_switch

using namespace renderer_switch;

namespace {
// renderers\<kind>\d3d9.dll is in the game folder (vanilla always is)
bool installed(Kind k) {
    if (k == Kind::vanilla) return true;
    const std::wstring path = game_dir() + L"renderers\\" + (k == Kind::dxvk ? L"dxvk" : L"remix") + L"\\d3d9.dll";
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}
const ImVec4 kWarn(1.0f, 0.75f, 0.2f, 1.0f);
} // namespace

std::optional<std::string> RendererSwitch::on_initialize() {
    if (g_fell_back || !g_decided) spdlog::warn("Renderer: {}", g_note);
    else spdlog::info("Renderer: {}", g_note);
    return Mod::on_initialize();
}

void RendererSwitch::on_gui_frame(int) {
    // (what's installed: looked up every 2 s, not every frame)
    static bool have[3] = { true, true, true };
    static DWORD checked = 0;
    if (checked == 0 || GetTickCount() - checked > 2000) {
        checked = GetTickCount();
        for (int k = 0; k < 3; ++k) have[k] = installed(static_cast<Kind>(k));
    }
    const std::string labels[3] = {
        _("Vanilla (Direct3D 9)"),
        std::string(_("DXVK (Vulkan)")) + (have[1] ? "" : _(" - not installed")),
        std::string(_("RTX Remix")) + (have[2] ? "" : _(" - not installed")),
    };
    const char* items[3] = { labels[0].c_str(), labels[1].c_str(), labels[2].c_str() };
    int choice = static_cast<int>(g_chosen);
    ImGui::SetNextItemWidth(sameLineItemWidth);
    if (ImGui::Combo(_("Renderer"), &choice, items, 3)) g_chosen = static_cast<Kind>(choice);
    ImGui::SameLine();
    help_marker(_("Which d3d9.dll the game draws with. Vanilla is the system's; DXVK and RTX Remix are loaded from the game "
                  "folder's renderers\\dxvk and renderers\\remix (each holding that renderer's 32-bit d3d9.dll). The game sets "
                  "up its renderer once at startup, so a change applies from the next start. A d3d9.dll left in the game "
                  "folder itself is loaded by Windows before the hook and wins: move it into renderers\\ to choose."));
    ImGui::Indent(lineIndent);
    ImGui::TextDisabled(_("Running: %s"), g_note.c_str());
    if (!g_decided)
        ImGui::TextColored(kWarn, "%s", _("A d3d9.dll in the game folder decides the renderer: move it into renderers\\ to "
                                         "choose here."));
    else if (g_fell_back)
        ImGui::TextColored(kWarn, _("%s was chosen but couldn't be loaded: the game runs on vanilla Direct3D 9."),
                           g_wanted == Kind::dxvk ? "DXVK" : "RTX Remix");
    if (!have[static_cast<int>(g_chosen)])
        ImGui::TextColored(kWarn, _("renderers\\%s\\d3d9.dll isn't there: put that renderer's 32-bit d3d9.dll there, or the "
                                    "game starts on vanilla."), name(g_chosen));
    else if (g_decided && g_chosen != g_running)
        ImGui::TextDisabled(_("Restart the game to switch."));
    ImGui::Unindent(lineIndent);
}

void RendererSwitch::on_config_load(const utility::Config& cfg) {
    g_chosen = parse(cfg.get("renderer").value_or(name(g_chosen)));
}

void RendererSwitch::on_config_save(utility::Config& cfg) { cfg.set("renderer", std::string(name(g_chosen))); }
