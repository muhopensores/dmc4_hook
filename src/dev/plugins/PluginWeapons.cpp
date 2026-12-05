#include "PluginWeapons.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../../sdk/PlayerWeapons.hpp"
#include "../../sdk/PlayerTypes.hpp"
#include "../../sdk/ModelAttach.hpp"
#include <cstring>
#include <deque>

namespace plugins {
namespace {

// a plugin's class: its callbacks, reached from sdk/PlayerWeapons' through `user`
struct Bridge {
    dmc4_weapon_class cls{};
};
std::deque<Bridge> g_bridges;

void cb_setup(uintptr_t w, void* f, uintptr_t pl, void* user) {
    const Bridge* b = static_cast<const Bridge*>(user);
    if (b->cls.setup) b->cls.setup((void*)w, f, (void*)pl);
}
void cb_update(uintptr_t w, void* f, uintptr_t pl, void* user) {
    const Bridge* b = static_cast<const Bridge*>(user);
    if (b->cls.update) b->cls.update((void*)w, f, (void*)pl);
}
void cb_enable(uintptr_t w, void* f, uintptr_t pl, int on, void* user) {
    const Bridge* b = static_cast<const Bridge*>(user);
    if (b->cls.enable) b->cls.enable((void*)w, f, (void*)pl, on);
}
void cb_destroy(uintptr_t w, void* f, uintptr_t pl, void* user) {
    const Bridge* b = static_cast<const Bridge*>(user);
    if (b->cls.destroy) b->cls.destroy((void*)w, f, (void*)pl);
}

int __cdecl register_class(dmc4_plugin* self, const dmc4_weapon_class* c) {
    if (!self || !c || c->size < sizeof(uint32_t) * 3) return -1;
    g_bridges.emplace_back();
    Bridge& b = g_bridges.back();
    std::memcpy(&b.cls, c, c->size < sizeof(b.cls) ? c->size : sizeof(b.cls));
    player_weapons::Class pc;
    pc.name = b.cls.name ? b.cls.name : "";
    pc.fields_size = b.cls.fields_size;
    pc.setup = cb_setup;
    pc.update = cb_update;
    pc.enable = cb_enable;
    pc.destroy = cb_destroy;
    pc.user = &b;
    const int k = player_weapons::register_class(pc);
    if (k < 0) g_bridges.pop_back();
    return k;
}
bool is_player(void* p) { return p && player_types::of((uintptr_t)p) >= 0; }
void* __cdecl of(void* player, int id) { return is_player(player) ? (void*)player_weapons::of((uintptr_t)player, id) : nullptr; }
void* __cdecl fields(void* weapon) { return player_weapons::fields((uintptr_t)weapon); }
int __cdecl id_of(void* weapon) { return weapon ? player_weapons::id_of((uintptr_t)weapon) : -1; }
int __cdecl short_id(void* player) { return is_player(player) ? *(int32_t*)((char*)player + 0x1DB4) : -1; }
int __cdecl long_id(void* player) { return is_player(player) ? *(int32_t*)((char*)player + 0x1DB8) : -1; }
int __cdecl grip_id(void* player) { return is_player(player) ? *(int32_t*)((char*)player + 0x1DBC) : -1; }
int __cdecl change_short(void* player, int step) { return is_player(player) ? player_weapons::change_short((uintptr_t)player, step) : 0; }
void* __cdecl attach_model(void* player, const char* path, int joint) {
    if (!is_player(player) || !path || !*path) return nullptr;
    return (void*)model_attach::spawn((uintptr_t)player, path, model_attach::RIGID, joint);
}
void __cdecl model_parent(void* model, void* parent, int joint) {
    if (model && parent && model_attach::owner_of((uintptr_t)model)) model_attach::set_parent((uintptr_t)model, (uintptr_t)parent, joint);
}
void* __cdecl model_owner(void* model) { return model ? (void*)model_attach::owner_of((uintptr_t)model) : nullptr; }
uint32_t __cdecl model_parts(void* model) {
    return model && model_attach::owner_of((uintptr_t)model) ? *(uint32_t*)((char*)model + 0x13C) : 0;
}
void __cdecl set_model_parts(void* model, uint32_t parts) {
    if (model && model_attach::owner_of((uintptr_t)model)) *(uint32_t*)((char*)model + 0x13C) = parts;   // uModel::mPartsDisp[0]
}
void __cdecl remove_model(void* model) {
    if (model && model_attach::owner_of((uintptr_t)model)) model_attach::despawn((uintptr_t)model);
}

const dmc4_weapons_api g_weapons = {
    sizeof(dmc4_weapons_api),
    register_class,
    of,
    fields,
    id_of,
    short_id,
    long_id,
    grip_id,
    change_short,
    attach_model,
    model_parent,
    model_owner,
    model_parts,
    set_model_parts,
    remove_model,
};

} // namespace

const dmc4_weapons_api* weapons_api() { return &g_weapons; }

} // namespace plugins
