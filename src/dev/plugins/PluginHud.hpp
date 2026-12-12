#pragma once

struct dmc4_hud_api;

// api->hud for plugins (dmc4_plugin.h, version 20): a character's own HUD on Dante's cockpit (sdk/Cockpits).
namespace plugins {
const dmc4_hud_api* hud_api();
}
