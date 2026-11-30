#pragma once

struct dmc4_render_api;
struct IDirect3DDevice9;

// api->render for plugins (dmc4_plugin.h, version 9): the D3D9 device and render-thread callbacks (device ready, reset,
// opaque scene done, before Present), the frame's depth texture and view-projection. Plan: Vibed\DXVK\README.md (the
// DXVK features ship as a plugin on top of this).
namespace plugins {
const dmc4_render_api* render_api();
void render_install();                      // Plugins::on_initialize: registers the opaque callback with PostFX
void render_present(IDirect3DDevice9* dev); // Plugins::on_frame (the Present hook, before the menu draws)
void render_reset();                        // Plugins::on_reset (before the device resets)
}
