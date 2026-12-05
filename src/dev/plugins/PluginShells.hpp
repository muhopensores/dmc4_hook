#pragma once

struct dmc4_shells_api;

// api->shells for plugins (dmc4_plugin.h, version 15): a character's hit objects on sdk/PlayerShells.
namespace plugins {
const dmc4_shells_api* shells_api();
}
