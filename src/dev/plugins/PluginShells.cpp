#include "PluginShells.hpp"
#include "PluginHost.hpp"
#include "PluginPlayers.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../../sdk/PlayerShells.hpp"
#include "../../sdk/PlayerTypes.hpp"
#include <cstring>
#include <deque>

namespace plugins {
namespace {

// a plugin's class: its callbacks (through call_plugin: skipped once the plugin stopped, a crash stops it), reached from
// sdk/PlayerShells' through `user`
struct Bridge {
    dmc4_plugin* self = nullptr;
    dmc4_shell_class cls{};
};
std::deque<Bridge> g_bridges;

void cb_update(uint32_t shell, void* fields, float delta, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->cls.update)
        call_plugin(bridge->self, "a shell's update", [&] { bridge->cls.update(shell, fields, delta); });
}
void cb_hit(uint32_t shell, void* fields, const player_shells::Hit* hit, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (!bridge->cls.hit) return;
    dmc4_shell_hit out{};
    out.victim = (void*)hit->victim;
    out.group = (void*)hit->group;
    out.own_group = (void*)hit->own_group;
    out.pos[0] = hit->pos[0]; out.pos[1] = hit->pos[1]; out.pos[2] = hit->pos[2];
    out.can_stick = hit->can_stick;
    call_plugin(bridge->self, "a shell's hit", [&] { bridge->cls.hit(shell, fields, &out); });
}
void cb_wall(uint32_t shell, void* fields, const float* point, const float* normal, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->cls.wall)
        call_plugin(bridge->self, "a shell's wall", [&] { bridge->cls.wall(shell, fields, point, normal); });
}
void cb_destroy(uint32_t shell, void* fields, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->cls.destroy)
        call_plugin(bridge->self, "a shell's destroy", [&] { bridge->cls.destroy(shell, fields); });
}

int __cdecl register_class(dmc4_plugin* self, const dmc4_shell_class* in) {
    if (!self || !in || in->size < sizeof(uint32_t) * 3) return -1;
    player_shells::install();
    g_bridges.emplace_back();
    Bridge& bridge = g_bridges.back();
    bridge.self = self;
    std::memcpy(&bridge.cls, in, in->size < sizeof(bridge.cls) ? in->size : sizeof(bridge.cls));
    player_shells::Class shell_class;
    shell_class.name = bridge.cls.name ? bridge.cls.name : "";
    shell_class.fields_size = bridge.cls.fields_size;
    shell_class.update = cb_update;
    shell_class.hit = cb_hit;
    shell_class.wall = cb_wall;
    shell_class.destroy = cb_destroy;
    shell_class.user = &bridge;
    const int class_index = player_shells::add_class(shell_class);
    if (class_index < 0) {
        g_bridges.pop_back();
        plugin_log(self, DMC4_LOG_ERROR, std::string("shell class ") + (in->name ? in->name : "(no name)") + " not registered");
    }
    return class_index;
}
dmc4_shell __cdecl spawn(int cls, void* owner, const float* pos3, float yaw) {
    if (!is_actor(owner)) return 0;
    return player_shells::spawn(cls, (uintptr_t)owner, pos3, yaw);
}
dmc4_shell __cdecl spawn_with(int cls, void* owner, const float* pos3, float yaw, const char* col, const char* atk) {
    if (!owner) return 0;
    return player_shells::spawn_with(cls, (uintptr_t)owner, pos3, yaw, col, atk);
}
void* __cdecl fields(dmc4_shell s) { return player_shells::fields(s); }
void* __cdecl unit(dmc4_shell s) { return (void*)player_shells::unit(s); }
void* __cdecl owner(dmc4_shell s) { return (void*)player_shells::owner(s); }
int __cdecl get_pos(dmc4_shell s, float* p) { return player_shells::get_pos(s, p) ? 1 : 0; }
void __cdecl set_pos(dmc4_shell s, const float* p) { player_shells::set_pos(s, p); }
void __cdecl set_rot(dmc4_shell s, const float* q) { player_shells::set_rot(s, q); }
void __cdecl look_along(dmc4_shell s, const float* d) { player_shells::look_along(s, d); }
void __cdecl set_velocity(dmc4_shell s, const float* v, int wall) { player_shells::set_velocity(s, v, wall != 0); }
int __cdecl set_model(dmc4_shell s, const char* path) { return player_shells::set_model(s, path) ? 1 : 0; }
void __cdecl show(dmc4_shell s, int visible) { player_shells::show(s, visible != 0); }
int __cdecl play_motion(dmc4_shell s, const char* lmt, int block, float speed) {
    return player_shells::play_motion(s, lmt, block, speed) ? 1 : 0;
}
int __cdecl set_collision(dmc4_shell s, int g, int e, float life, int through) {
    return player_shells::set_collision(s, g, e, life, through != 0) ? 1 : 0;
}
void __cdecl clear_collision(dmc4_shell s) { player_shells::clear_collision(s); }
int __cdecl hit_range(const dmc4_shell_hit* hit, int range_type) {
    return hit && player_shells::set_group_range((uintptr_t)hit->own_group, range_type) ? 1 : 0;
}
int __cdecl stick(dmc4_shell s, void* actor, const float* p) { return player_shells::stick(s, (uintptr_t)actor, p) ? 1 : 0; }
void __cdecl unstick(dmc4_shell s) { player_shells::unstick(s); }
void* __cdecl stuck_to(dmc4_shell s) { return (void*)player_shells::stuck_to(s); }
void __cdecl end(dmc4_shell s) { player_shells::end(s); }
int __cdecl list(int cls, void* own, dmc4_shell* out, int max) { return player_shells::list(cls, (uintptr_t)own, out, max); }
void* __cdecl effect(dmc4_shell s, const char* path, int follow, uint32_t group) {
    return (void*)player_shells::effect(s, path, follow != 0, group);
}

const dmc4_shells_api g_shells = {
    sizeof(dmc4_shells_api),
    register_class,
    spawn,
    fields,
    unit,
    owner,
    get_pos,
    set_pos,
    set_rot,
    look_along,
    set_velocity,
    set_model,
    show,
    set_collision,
    clear_collision,
    stick,
    unstick,
    stuck_to,
    end,
    list,
    effect,
    spawn_with,
    play_motion,
    hit_range,
};

} // namespace

const dmc4_shells_api* shells_api() { return &g_shells; }

} // namespace plugins
