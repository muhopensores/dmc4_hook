#include "PluginWeapons.hpp"
#include "PluginHost.hpp"
#include "PluginPlayers.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../../sdk/PlayerWeapons.hpp"
#include "../../sdk/PlayerTypes.hpp"
#include "../../sdk/ModelAttach.hpp"
#include "../../sdk/EnemyClasses.hpp"
#include <cstring>
#include <deque>

namespace plugins {
namespace {

// a plugin's class: its callbacks (through call_plugin: skipped once the plugin stopped, a crash stops it), reached from
// sdk/PlayerWeapons' through `user`
struct Bridge {
    dmc4_plugin* self = nullptr;
    dmc4_weapon_class cls{};
};
std::deque<Bridge> g_bridges;

void cb_setup(uintptr_t weapon, void* fields, uintptr_t player, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->cls.setup)
        call_plugin(bridge->self, "a weapon's setup", [&] { bridge->cls.setup((void*)weapon, fields, (void*)player); });
}
void cb_update(uintptr_t weapon, void* fields, uintptr_t player, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->cls.update)
        call_plugin(bridge->self, "a weapon's update", [&] { bridge->cls.update((void*)weapon, fields, (void*)player); });
}
void cb_enable(uintptr_t weapon, void* fields, uintptr_t player, int on, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->cls.enable)
        call_plugin(bridge->self, "a weapon's enable", [&] { bridge->cls.enable((void*)weapon, fields, (void*)player, on); });
}
void cb_destroy(uintptr_t weapon, void* fields, uintptr_t player, void* user) {
    const Bridge* bridge = static_cast<const Bridge*>(user);
    if (bridge->cls.destroy)
        call_plugin(bridge->self, "a weapon's destroy", [&] { bridge->cls.destroy((void*)weapon, fields, (void*)player); });
}

int __cdecl register_class(dmc4_plugin* self, const dmc4_weapon_class* in) {
    if (!self || !in || in->size < sizeof(uint32_t) * 3) return -1;
    g_bridges.emplace_back();
    Bridge& bridge = g_bridges.back();
    bridge.self = self;
    std::memcpy(&bridge.cls, in, in->size < sizeof(bridge.cls) ? in->size : sizeof(bridge.cls));
    player_weapons::Class weapon_class;
    weapon_class.name = bridge.cls.name ? bridge.cls.name : "";
    weapon_class.fields_size = bridge.cls.fields_size;
    weapon_class.setup = cb_setup;
    weapon_class.update = cb_update;
    weapon_class.enable = cb_enable;
    weapon_class.destroy = cb_destroy;
    weapon_class.user = &bridge;
    const int class_index = player_weapons::register_class(weapon_class);
    if (class_index < 0) {
        g_bridges.pop_back();
        plugin_log(self, DMC4_LOG_ERROR, std::string("weapon class ") + (in->name ? in->name : "(no name)") + " not registered");
    }
    return class_index;
}
// a player or a clone (not any unit: the functions below read the player's weapon controller)
bool is_player(void* unit) { return is_actor(unit); }
// what a model may hang on: a player, or an enemy of a plugin's class (version 57: the tactical ninja's blades and guns)
bool can_hold(void* unit) { return is_player(unit) || enemy_classes::class_of((uintptr_t)unit) >= 0; }
void* __cdecl of(void* player, int id) { return is_player(player) ? (void*)player_weapons::of((uintptr_t)player, id) : nullptr; }
void* __cdecl fields(void* weapon) { return player_weapons::fields((uintptr_t)weapon); }
int __cdecl id_of(void* weapon) { return weapon ? player_weapons::id_of((uintptr_t)weapon) : -1; }
int __cdecl short_id(void* player) { return is_player(player) ? *(int32_t*)((char*)player + 0x1DB4) : -1; }
int __cdecl long_id(void* player) { return is_player(player) ? *(int32_t*)((char*)player + 0x1DB8) : -1; }
int __cdecl grip_id(void* player) { return is_player(player) ? *(int32_t*)((char*)player + 0x1DBC) : -1; }
int __cdecl change_short(void* player, int step) { return is_player(player) ? player_weapons::change_short((uintptr_t)player, step) : 0; }
void* __cdecl attach_model(void* player, const char* path, int joint) {
    if (!can_hold(player) || !path || !*path) return nullptr;
    return (void*)model_attach::spawn((uintptr_t)player, path, model_attach::RIGID, joint);
}
// version 44: with an offset in the joint's frame (ModelExtension's rigid <attach pos= rot=>, sdk/ModelAttach Offset)
void* __cdecl attach_model_at(void* player, const char* path, int joint, const float* pos3, const float* quat4) {
    if (!can_hold(player) || !path || !*path) return nullptr;
    model_attach::Offset offset;
    if (pos3) for (int axis = 0; axis < 3; ++axis) offset.pos[axis] = pos3[axis];
    if (quat4) for (int part = 0; part < 4; ++part) offset.quat[part] = quat4[part];
    return (void*)model_attach::spawn((uintptr_t)player, path, model_attach::RIGID, joint, &offset);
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

// version 45: a joint of an attachment at a point on its owner's joint, its own rotation kept (sdk/ModelAttach follow_joint)
int __cdecl model_joint_follow(void* model, int joint, int owner_joint, const float* pos3, float blend) {
    if (!model || !model_attach::owner_of((uintptr_t)model)) return 0;
    return model_attach::follow_joint((uintptr_t)model, joint, owner_joint, pos3, blend) ? 1 : 0;
}

// version 56: a rope from the owner's joint to a world point (sdk/ModelAttach set_rope)
int __cdecl model_rope(void* model, int first_joint, int joint_count, int owner_joint, const float* offset3, const float* end3,
                       const float* shape3) {
    if (!model || !model_attach::owner_of((uintptr_t)model)) return 0;
    const float straight[3] = {};
    const float* shape = shape3 ? shape3 : straight;
    return model_attach::set_rope((uintptr_t)model, first_joint, joint_count, owner_joint, offset3, end3, shape[0], shape[1],
                                  shape[2]) ? 1 : 0;
}

int __cdecl sword_blur(void* model, const char* efl_path, const dmc4_sword_blur* levels, int level_count) {
    static_assert(sizeof(dmc4_sword_blur) == sizeof(sword_blur::Level));
    if (!model || !model_attach::owner_of((uintptr_t)model) || !efl_path || !levels) return 0;
    return model_attach::add_sword_blur((uintptr_t)model, efl_path, reinterpret_cast<const sword_blur::Level*>(levels),
                                        level_count) ? 1 : 0;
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
    sword_blur,
    attach_model_at,
    model_joint_follow,
    model_rope,
};

} // namespace

const dmc4_weapons_api* weapons_api() { return &g_weapons; }

} // namespace plugins
