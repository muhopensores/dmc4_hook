#pragma once

#include "../../mod.hpp"
#include <windows.h>

// RendererSwitch (2026-11-30): which d3d9.dll the game draws with, picked in the menu for the next start: vanilla (the
// system's), DXVK (renderers\dxvk\d3d9.dll) or RTX Remix (renderers\remix\d3d9.dll). The game imports Direct3DCreate9
// from d3d9.dll and calls it once at startup; before its main runs (startup_proc), install_early reads the config's
// `renderer` key, loads the chosen DLL by its full path and points the game's import (and D3DPERF_GetStatus) at it.
// The game folder then holds no d3d9.dll of its own: one there is loaded by Windows before the hook runs, so it decides
// (the old way: the choice is shown but not applied). The Remix bridge (PostFX's remix settings) follows the choice.
// A renderer can't change while the game runs: the game makes its device once.
namespace renderer_switch {

enum class Kind { vanilla = 0, dxvk = 1, remix = 2 };

void        install_early();   // startup_proc, before the game's main
HMODULE     d3d9_module();     // the d3d9.dll the game's Direct3DCreate9 comes from
Kind        running();         // what this run draws with
bool        decided();         // the choice was applied (false: a d3d9.dll in the game folder is in use)
const char* name(Kind k);
// The game window's WM_NCCALCSIZE answered with 0 (no frame) now: DXVK runs and the game is fullscreen. DXVK's own window
// procedure did this, and it's kept off the window (RendererSwitch.cpp), so dmc4_hook's message hook does it instead.
bool        borderless_now();
// When borderless_now: has Windows ask the window's frame again (SWP_FRAMECHANGED), so the answer above applies to a
// window set up before the message hook existed, and after each reset.
void        refresh_frame(HWND wnd);

} // namespace renderer_switch

class RendererSwitch : public Mod {
public:
    RendererSwitch() = default;
    std::string get_mod_name() override { return "RendererSwitch"; };
    std::vector<std::string> get_search_terms() override { return {"renderer", "dxvk", "vulkan", "remix", "rtx", "d3d9", "vanilla"}; }

    std::optional<std::string> on_initialize() override;
    void on_gui_frame(int display) override;
    void on_config_load(const utility::Config& cfg) override;
    void on_config_save(utility::Config& cfg) override;
};
