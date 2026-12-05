#pragma once

struct dmc4_weapons_api;

// api->weapons for plugins (dmc4_plugin.h, version 16): a character's weapons as real game weapons on sdk/PlayerWeapons.
namespace plugins {
const dmc4_weapons_api* weapons_api();
}
