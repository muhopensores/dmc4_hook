#include "PluginEnemies.hpp"
#include "PluginHost.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../../sdk/EnemyClasses.hpp"
#include <cstring>
#include <deque>
#include <string>

namespace plugins {
namespace {

// a plugin's class: its callbacks through call_plugin (skipped once the plugin stopped, a crash stops it), reached from
// sdk/EnemyClasses through `user`
struct Bridge {
    dmc4_plugin* self = nullptr;
    dmc4_enemy_class cls{};
    std::string name;
};
std::deque<Bridge> g_bridges;

void cb_setup(uintptr_t enemy, void* fields, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->cls.setup)
        call_plugin(bridge->self, "an enemy's setup", [&] { bridge->cls.setup((void*)enemy, fields); });
}
void cb_update(uintptr_t enemy, void* fields, float delta, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->cls.update)
        call_plugin(bridge->self, "an enemy's update", [&] { bridge->cls.update((void*)enemy, fields, delta); });
}
int cb_think(uintptr_t enemy, void* fields, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    int next = 0;
    if (bridge->cls.think)
        call_plugin(bridge->self, "an enemy's think", [&] { next = bridge->cls.think((void*)enemy, fields); });
    return next;
}
void cb_destroy(uintptr_t enemy, void* fields, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->cls.destroy)
        call_plugin(bridge->self, "an enemy's destroy", [&] { bridge->cls.destroy((void*)enemy, fields); });
}

int __cdecl register_class(dmc4_plugin* self, const dmc4_enemy_class* in) {
    if (!self || !in || in->size < sizeof(uint32_t) * 3) return -1;
    g_bridges.emplace_back();
    Bridge& bridge = g_bridges.back();
    bridge.self = self;
    std::memcpy(&bridge.cls, in, in->size < sizeof(bridge.cls) ? in->size : sizeof(bridge.cls));
    bridge.name = bridge.cls.name ? bridge.cls.name : "";
    enemy_classes::Class enemy_class;
    enemy_class.name = bridge.name;
    enemy_class.fields_size = bridge.cls.fields_size;
    for (uint32_t index = 0; bridge.cls.redirects && index < bridge.cls.redirect_count; ++index) {
        const dmc4_enemy_redirect& redirect = bridge.cls.redirects[index];
        if (redirect.from && redirect.to) enemy_class.redirects.push_back({redirect.from, redirect.to});
    }
    bridge.cls.redirects = nullptr;   // copied above: the plugin's array isn't kept
    enemy_class.setup = cb_setup;
    enemy_class.update = cb_update;
    enemy_class.think = cb_think;
    enemy_class.destroy = cb_destroy;
    enemy_class.user = &bridge;
    const int class_index = enemy_classes::add(enemy_class);
    if (class_index < 0) {
        g_bridges.pop_back();
        plugin_log(self, DMC4_LOG_ERROR, "enemy class " + std::string(in->name ? in->name : "(no name)") + " not registered");
    }
    return class_index;
}
void* __cdecl spawn(int cls, const float* pos3) { return (void*)enemy_classes::spawn(cls, pos3); }
int __cdecl class_of(void* enemy) { return enemy_classes::class_of((uintptr_t)enemy); }
void* __cdecl fields(void* enemy) { return enemy_classes::fields((uintptr_t)enemy); }
int __cdecl state(void* enemy, int* phase) { return enemy_classes::state((uintptr_t)enemy, phase); }
void __cdecl request_state(void* enemy, int next) { enemy_classes::request_state((uintptr_t)enemy, next); }
void __cdecl set_phase(void* enemy, int phase) { enemy_classes::set_phase((uintptr_t)enemy, phase); }
int __cdecl play(void* enemy, int motion, float interp, float start, float speed) {
    return enemy_classes::play((uintptr_t)enemy, motion, interp, start, speed) ? 1 : 0;
}
int __cdecl motion_end(void* enemy) { return enemy_classes::motion_end((uintptr_t)enemy) ? 1 : 0; }
float __cdecl yaw(void* enemy) { return enemy_classes::yaw((uintptr_t)enemy); }
void __cdecl set_yaw(void* enemy, float angle) { enemy_classes::set_yaw((uintptr_t)enemy, angle); }

const dmc4_enemies_api g_enemies = {
    sizeof(dmc4_enemies_api),
    register_class,
    spawn,
    class_of,
    fields,
    state,
    request_state,
    set_phase,
    play,
    motion_end,
    yaw,
    set_yaw,
};

} // namespace

const dmc4_enemies_api* enemies_api() { return &g_enemies; }

} // namespace plugins
