#include "PluginEnemies.hpp"
#include "PluginHost.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../../sdk/EnemyClasses.hpp"
#include "../../sdk/NavGrid.hpp"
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
int cb_attacked(uintptr_t enemy, void* fields, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    int guard = 0;   // no callback: ignored
    if (bridge->cls.attacked)
        call_plugin(bridge->self, "an enemy's attacked", [&] { guard = bridge->cls.attacked((void*)enemy, fields); });
    return guard;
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
    if (in->size >= offsetof(dmc4_enemy_class, step_point_count) + sizeof(uint32_t)) {   // version 40
        for (uint32_t index = 0; bridge.cls.step_points && index < bridge.cls.step_point_count; ++index) {
            const dmc4_enemy_step_point& point = bridge.cls.step_points[index];
            enemy_classes::StepPoint step;
            step.joint = point.joint;
            step.radius = point.radius;
            for (int axis = 0; axis < 3; ++axis) step.offset[axis] = point.offset[axis];
            enemy_class.step_points.push_back(step);
        }
    }
    bridge.cls.step_points = nullptr;
    enemy_class.setup = cb_setup;
    enemy_class.update = cb_update;
    enemy_class.think = cb_think;
    enemy_class.destroy = cb_destroy;
    if (in->size >= offsetof(dmc4_enemy_class, attacked) + sizeof(void*)) enemy_class.attacked = cb_attacked;
    else bridge.cls.attacked = nullptr;   // an older plugin: no callback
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
// version 40
void __cdecl velocity(void* enemy, float* out3) { enemy_classes::velocity((uintptr_t)enemy, out3); }
void __cdecl set_velocity(void* enemy, const float* vel3) { enemy_classes::set_velocity((uintptr_t)enemy, vel3); }
void __cdecl set_acceleration(void* enemy, const float* acc3) { enemy_classes::set_acceleration((uintptr_t)enemy, acc3); }
int __cdecl last_hit(void* enemy, dmc4_enemy_hit* out) {
    if (!out) return 0;
    enemy_classes::Hit hit;
    const bool found = enemy_classes::last_hit((uintptr_t)enemy, hit);
    static_assert(sizeof out->name == sizeof hit.name, "name sizes");
    std::memcpy(out->name, hit.name, sizeof out->name);
    out->damage = hit.damage;
    out->attack_level = hit.attack_level;
    out->attack_level_interrupt = hit.attack_level_interrupt;
    out->attack_level_blown = hit.attack_level_blown;
    out->damage_type = hit.damage_type;
    out->damage_type_interrupt = hit.damage_type_interrupt;
    out->damage_type_blown = hit.damage_type_blown;
    out->blown_angle_type = hit.blown_angle_type;
    out->attacker = (void*)hit.attacker;
    out->kind = hit.kind;
    out->serial = hit.serial;
    for (int axis = 0; axis < 3; ++axis) out->knock_direction[axis] = hit.knock_direction[axis];
    return found ? 1 : 0;
}
int __cdecl action_status(void* enemy) { return enemy_classes::action_status((uintptr_t)enemy); }
void __cdecl set_action_status(void* enemy, int status) { enemy_classes::set_action_status((uintptr_t)enemy, status); }
float __cdecl motion_frame(void* enemy) { return enemy_classes::motion_frame((uintptr_t)enemy); }
// version 41
int __cdecl set_route(void* enemy, const char* path) { return enemy_classes::set_route((uintptr_t)enemy, path) ? 1 : 0; }
int __cdecl path_goal(void* enemy, float* out3) { return enemy_classes::path_goal((uintptr_t)enemy, out3) ? 1 : 0; }
// version 42
int __cdecl ground_check(void* enemy, int on) { return enemy_classes::ground_check((uintptr_t)enemy, on); }
// version 43
int __cdecl wall_check(void* enemy, int on) { return enemy_classes::wall_check((uintptr_t)enemy, on); }
// version 57
int __cdecl over_ledges(void* enemy, int on) { return enemy_classes::over_ledges((uintptr_t)enemy, on); }
// version 58
uint32_t __cdecl create_param(void* enemy, int index) { return enemy_classes::create_param((uintptr_t)enemy, index); }
// version 62
int __cdecl set_hit_points(void* enemy, float points) { return enemy_classes::set_hit_points((uintptr_t)enemy, points) ? 1 : 0; }
// version 65
int __cdecl attack_turn(void* enemy, float frames) { return enemy_classes::attack_turn((uintptr_t)enemy, frames); }
void __cdecl attack_turn_end(void* enemy) { enemy_classes::attack_turn_end((uintptr_t)enemy); }
// version 68
int __cdecl way_to(void* enemy, const float* target3, uint32_t abilities, float* out3) {
    return nav_grid::way_to((uintptr_t)enemy, target3, abilities, out3);
}
int __cdecl stage_body(void* enemy, float radius, float height) {
    return enemy_classes::stage_body((uintptr_t)enemy, radius, height) ? 1 : 0;
}
// version 69
int __cdecl last_hit_point(void* enemy, float* point3, float* swing3, int* joint) {
    return enemy_classes::last_hit_point((uintptr_t)enemy, point3, swing3, joint) ? 1 : 0;
}
int __cdecl body_spray(void* enemy, int on) { return enemy_classes::body_spray((uintptr_t)enemy, on != 0) ? 1 : 0; }

// version 70
int __cdecl kill(void* enemy) { return enemy_classes::kill((uintptr_t)enemy) ? 1 : 0; }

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
    velocity,
    set_velocity,
    set_acceleration,
    last_hit,
    action_status,
    set_action_status,
    motion_frame,
    set_route,
    path_goal,
    ground_check,
    wall_check,
    over_ledges,
    create_param,
    set_hit_points,
    attack_turn,
    attack_turn_end,
    way_to,
    stage_body,
    last_hit_point,
    body_spray,
    kill,
};

} // namespace

const dmc4_enemies_api* enemies_api() { return &g_enemies; }

} // namespace plugins
