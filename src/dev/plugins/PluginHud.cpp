#include "PluginHud.hpp"
#include "PluginHost.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../../sdk/PlayerTypes.hpp"
#include "../../sdk/Cockpits.hpp"
#include "../../sdk/Menus.hpp"
#include "../../sdk/Devil4.hpp"
#include "../../sdk/sMediator.hpp"
#include "../coop/CoopHud.hpp"
#include <vector>

namespace plugins {

namespace {

static_assert(sizeof(dmc4_hud_sprite) == sizeof(sprMap), "dmc4_hud_sprite mirrors the game's sprMap");
static_assert(sizeof(dmc4_hud_frame_part) == sizeof(ANM_SPRITE), "dmc4_hud_frame_part mirrors the game's ANM_SPRITE");

struct Bridge {
    int character;
    dmc4_plugin* self;   // the plugin that set it: only it may replace or remove it
    dmc4_hud_tick fn;
    void* user;
};
std::vector<Bridge*> g_bridges;   // never freed: the cockpit module keeps a pointer to each as its user data

void bridge_tick(uintptr_t player, uintptr_t cockpit, bool shown, int alpha, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->fn)   // game thread
        call_plugin(bridge->self, "a HUD tick", [&] { bridge->fn((void*)player, (void*)cockpit, shown ? 1 : 0, alpha, bridge->user); });
}

// fn NULL removes the tick
int __cdecl set_tick(dmc4_plugin* self, int character, dmc4_hud_tick fn, void* user) {
    if (!self || character < 0 || character >= player_types::count()) {
        plugin_log(self, DMC4_LOG_ERROR, "hud->set_tick: no character " + std::to_string(character));
        return 0;
    }
    if (!cockpits::install()) return 0;
    for (Bridge* bridge : g_bridges) {
        if (bridge->character == character) {
            if (bridge->self != self) {
                plugin_log(self, DMC4_LOG_ERROR, "hud->set_tick: another plugin drives character " + std::to_string(character) + "'s HUD");
                return 0;
            }
            bridge->fn = fn;
            bridge->user = user;
            return 1;
        }
    }
    Bridge* bridge = new Bridge{character, self, fn, user};
    g_bridges.push_back(bridge);
    cockpits::set_tick(character, &bridge_tick, bridge);
    return 1;
}

void* __cdecl of_player(void* player) { return (void*)cockpits::of_player((uintptr_t)player); }
dmc4_hud_sprite* __cdecl sprite(void* hud, int unit, int index) {
    return reinterpret_cast<dmc4_hud_sprite*>(cockpits::sprite((uintptr_t)hud, unit, index));
}
int __cdecl sprite_count(void* hud, int unit) { return cockpits::sprite_count((uintptr_t)hud, unit); }
dmc4_hud_frame_part* __cdecl frame_part(void* hud, int unit, int frame, int part) {
    return reinterpret_cast<dmc4_hud_frame_part*>(cockpits::frame_part((uintptr_t)hud, unit, frame, part));
}
int __cdecl frame_part_count(void* hud, int unit, int frame) { return cockpits::frame_part_count((uintptr_t)hud, unit, frame); }
void __cdecl keep_shown(void* hud) { cockpits::keep_shown((uintptr_t)hud); }

// uCockpit::moveGoldOrb 0x502BA0: shown only in a game mode with them (sMediator gameMode +0x144), count +0x13C clamped
int __cdecl gold_orbs() {
    const sMediator* mediator = devil4_sdk::get_sMediator();
    if (!mediator || mediator->gameMode == GameMode::DEFAULT) return -1;
    const int count = (int)mediator->hellGoldOrbCount;
    return count < 0 ? 0 : count > 3 ? 3 : count;
}

// version 71
int __cdecl place_world(void* hud, dmc4_hud_sprite* placed, const float* point) {
    return coop_hud::place_world((uintptr_t)hud, (uintptr_t)placed, point) ? 1 : 0;
}

const dmc4_hud_api g_hud = {
    sizeof(dmc4_hud_api),
    set_tick,
    of_player,
    sprite,
    sprite_count,
    frame_part,
    frame_part_count,
    keep_shown,
    gold_orbs,
    place_world,
};

} // namespace

const dmc4_hud_api* hud_api() { return &g_hud; }

} // namespace plugins
