#include "RendererSwitch.hpp"
#include "../../sdk/ConfigFile.hpp"
#include "../../utility/Config.hpp"
#include <spdlog/spdlog.h>
#include <shellapi.h>
#include <atomic>
#include <cstring>
#include <fstream>
#include <sstream>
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

// DXVK options this game needs, through DXVK_CONFIG (read after dxvk.conf, so it wins): graphics pipeline libraries off,
// else switching fullscreen -> windowed lost the GPU device and hung the game, without dmc4_hook too (DXVK 3.1.1 on the
// user's NVIDIA driver, 2026-12-02, Vibed\DXVK\README.md). Left alone when the game folder's dxvk.conf sets it, so a
// deliberate choice there stands.
void dxvk_defaults(const std::wstring& dir) {
    std::ifstream conf(dir + L"dxvk.conf");
    std::stringstream text;
    text << conf.rdbuf();
    if (text.str().find("enableGraphicsPipelineLibrary") != std::string::npos) return;
    char old[4096] = {};
    const DWORD n = GetEnvironmentVariableA("DXVK_CONFIG", old, sizeof old);
    std::string value = n && n < sizeof old ? std::string(old) + "; " : std::string();
    value += "dxvk.enableGraphicsPipelineLibrary = False";
    SetEnvironmentVariableA("DXVK_CONFIG", value.c_str());
}

// The machine a DLL is built for (IMAGE_FILE_MACHINE_*), 0 when it can't be read.
WORD dll_machine(const std::wstring& path) {
    std::ifstream f(path, std::ios::binary);
    IMAGE_DOS_HEADER dos{};
    if (!f.read(reinterpret_cast<char*>(&dos), sizeof dos) || dos.e_magic != IMAGE_DOS_SIGNATURE) return 0;
    DWORD sig = 0;
    IMAGE_FILE_HEADER fh{};
    f.seekg(dos.e_lfanew);
    if (!f.read(reinterpret_cast<char*>(&sig), sizeof sig) || sig != IMAGE_NT_SIGNATURE) return 0;
    if (!f.read(reinterpret_cast<char*>(&fh), sizeof fh)) return 0;
    return fh.Machine;
}

// Why renderer `k` can't be used from renderers\, or "" when it can. The startup falls back to vanilla with this as the
// reason, and the menu shows it, so a config naming a renderer that isn't (properly) installed never starts the game
// on a broken one: a missing DLL, the 64-bit build, Remix without its .trex (the bridge loads, then the game freezes
// at startup), DXVK on a PC without a 32-bit Vulkan driver (DXVK loads, then can't make the device).
std::string unavailable(Kind k) {
    if (k == Kind::vanilla) return "";
    const std::string sub = std::string("renderers\\") + (k == Kind::dxvk ? "dxvk" : "remix") + "\\";
    const std::wstring dir = game_dir() + L"renderers\\" + (k == Kind::dxvk ? L"dxvk" : L"remix") + L"\\";
    if (GetFileAttributesW((dir + L"d3d9.dll").c_str()) == INVALID_FILE_ATTRIBUTES) return sub + "d3d9.dll isn't there";
    const WORD machine = dll_machine(dir + L"d3d9.dll");
    if (machine == IMAGE_FILE_MACHINE_AMD64)
        return sub + "d3d9.dll is the 64-bit build: DMC4 needs the 32-bit one" + (k == Kind::dxvk ? " (DXVK's x32 folder)" : "");
    if (machine != 0 && machine != IMAGE_FILE_MACHINE_I386) return sub + "d3d9.dll isn't a 32-bit Windows DLL";
    if (k == Kind::remix && GetFileAttributesW((dir + L".trex\\NvRemixBridge.exe").c_str()) == INVALID_FILE_ATTRIBUTES)
        return sub + ".trex\\NvRemixBridge.exe isn't there (NVIDIA's .trex folder goes next to Remix's d3d9.dll)";
    if (k == Kind::dxvk) {
        static const bool vulkan = [] {          // the 32-bit Vulkan loader (SysWOW64), installed with the GPU driver
            const HMODULE v = LoadLibraryW(L"vulkan-1.dll");
            if (v) FreeLibrary(v);
            return v != nullptr;
        }();
        if (!vulkan) return "no 32-bit Vulkan driver on this PC (vulkan-1.dll): DXVK needs one";
    }
    return "";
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
    const std::string why = unavailable(g_chosen);
    if (!why.empty()) {
        g_note = why + ": vanilla instead";
        g_fell_back = true;
        return;
    }
    if (g_chosen == Kind::dxvk) dxvk_defaults(dir);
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
// why each renderer can't be used, "" when it can (vanilla always can)
std::string g_why[3];
const ImVec4 kWarn(1.0f, 0.75f, 0.2f, 1.0f);

void open_url(const wchar_t* url) { ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL); }

// renderers\<name> (made if missing) opened in Explorer
void open_folder(Kind k) {
    const std::wstring root = game_dir() + L"renderers";
    const std::wstring dir = root + (k == Kind::dxvk ? L"\\dxvk" : L"\\remix");
    CreateDirectoryW(root.c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// Where to get a renderer and which of its files go where.
void draw_source(Kind k) {
    ImGui::PushID(static_cast<int>(k));
    if (k == Kind::dxvk) {
        ImGui::TextUnformatted("DXVK");
        ImGui::TextWrapped("%s", _("Download dxvk-<version>.tar.gz from DXVK's GitHub releases and put its x32\\d3d9.dll (the 32-bit "
                                   "one, not x64) in renderers\\dxvk\\. Tested with 3.1.1. Settings go in a dxvk.conf in the game "
                                   "folder, not in renderers\\dxvk. dmc4_hook's DXVK-only graphics come in plugins\\dxvk_features.dll: "
                                   "a dmc4_hook build makes it in build86\\bin\\plugins\\ (the dxvk_features target), and it goes in "
                                   "the game folder's plugins\\."));
        if (ImGui::Button(_("Open download page"))) open_url(L"https://github.com/doitsujin/dxvk/releases");
    } else {
        ImGui::TextUnformatted("RTX Remix");
        ImGui::TextWrapped("%s", _("Download rtx-remix-for-x86-games-...zip from NVIDIA's RTX Remix GitHub releases and put its "
                                   "d3d9.dll and .trex folder in renderers\\remix\\ (the .trex_arm64 folder isn't needed; keep the "
                                   "dot in .trex). Then dmc4_hook's own Remix files from its remix folder: .trex\\bridge.conf into "
                                   "renderers\\remix\\.trex\\, rtx.conf and rtx-remix\\ into the game folder. Tested with 1.6.1. "
                                   "Needs an RTX graphics card."));
        if (ImGui::Button(_("Open download page"))) open_url(L"https://github.com/NVIDIAGameWorks/rtx-remix/releases");
    }
    ImGui::SameLine();
    if (ImGui::Button(_("Open renderers folder"))) open_folder(k);
    ImGui::PopID();
}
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
        for (int k = 0; k < 3; ++k) {
            g_why[k] = unavailable(static_cast<Kind>(k));
            have[k] = g_why[k].empty();
        }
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
        ImGui::TextColored(kWarn, _("%s: the game will start on vanilla Direct3D 9 until that's fixed (below)."),
                           g_why[static_cast<int>(g_chosen)].c_str());
    else if (g_decided && g_chosen != g_running)
        ImGui::TextDisabled(_("Restart the game to switch."));
    // where to get them: opens by itself while the chosen one is missing
    const bool missing = g_chosen != Kind::vanilla && !have[static_cast<int>(g_chosen)];
    static bool was_missing = false;
    if (missing != was_missing) ImGui::SetNextItemOpen(missing);
    was_missing = missing;
    if (ImGui::TreeNode(_("Getting DXVK / RTX Remix"))) {
        draw_source(Kind::dxvk);
        ImGui::Spacing();
        draw_source(Kind::remix);
        ImGui::TreePop();
    }
    ImGui::Unindent(lineIndent);
}

void RendererSwitch::on_config_load(const utility::Config& cfg) {
    g_chosen = parse(cfg.get("renderer").value_or(name(g_chosen)));
}

void RendererSwitch::on_config_save(utility::Config& cfg) { cfg.set("renderer", std::string(name(g_chosen))); }
