#include "PluginShells.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../../sdk/PlayerShells.hpp"
#include "../../sdk/PlayerTypes.hpp"
#include <cstring>
#include <deque>

namespace plugins {
namespace {

// a plugin's class: its callbacks, reached from sdk/PlayerShells' through `user`
struct Bridge {
    dmc4_shell_class cls{};
};
std::deque<Bridge> g_bridges;

void cb_update(uint32_t s, void* f, float dt, void* user) {
    const Bridge* b = static_cast<const Bridge*>(user);
    if (b->cls.update) b->cls.update(s, f, dt);
}
void cb_hit(uint32_t s, void* f, const player_shells::Hit* h, void* user) {
    const Bridge* b = static_cast<const Bridge*>(user);
    if (!b->cls.hit) return;
    dmc4_shell_hit out{};
    out.victim = (void*)h->victim;
    out.group = (void*)h->group;
    out.own_group = (void*)h->own_group;
    out.pos[0] = h->pos[0]; out.pos[1] = h->pos[1]; out.pos[2] = h->pos[2];
    out.can_stick = h->can_stick;
    b->cls.hit(s, f, &out);
}
void cb_wall(uint32_t s, void* f, const float* p, const float* n, void* user) {
    const Bridge* b = static_cast<const Bridge*>(user);
    if (b->cls.wall) b->cls.wall(s, f, p, n);
}
void cb_destroy(uint32_t s, void* f, void* user) {
    const Bridge* b = static_cast<const Bridge*>(user);
    if (b->cls.destroy) b->cls.destroy(s, f);
}

int __cdecl register_class(dmc4_plugin* self, const dmc4_shell_class* c) {
    if (!self || !c || c->size < sizeof(uint32_t) * 3) return -1;
    player_shells::install();
    g_bridges.emplace_back();
    Bridge& b = g_bridges.back();
    std::memcpy(&b.cls, c, c->size < sizeof(b.cls) ? c->size : sizeof(b.cls));
    player_shells::Class pc;
    pc.name = b.cls.name ? b.cls.name : "";
    pc.fields_size = b.cls.fields_size;
    pc.update = cb_update;
    pc.hit = cb_hit;
    pc.wall = cb_wall;
    pc.destroy = cb_destroy;
    pc.user = &b;
    return player_shells::add_class(pc);
}
dmc4_shell __cdecl spawn(int cls, void* owner, const float* pos3, float yaw) {
    if (player_types::of((uintptr_t)owner) < 0) return 0;
    return player_shells::spawn(cls, (uintptr_t)owner, pos3, yaw);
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
int __cdecl set_collision(dmc4_shell s, int g, int e, float life, int through) {
    return player_shells::set_collision(s, g, e, life, through != 0) ? 1 : 0;
}
void __cdecl clear_collision(dmc4_shell s) { player_shells::clear_collision(s); }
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
};

} // namespace

const dmc4_shells_api* shells_api() { return &g_shells; }

} // namespace plugins
