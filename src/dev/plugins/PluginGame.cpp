#include "../../sdk/sMediator.hpp"
#include "PluginGame.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../../sdk/Devil4.hpp"
#include "../../mods/EnemySpawn.hpp"
#include "PluginThink.hpp"
#include "PluginPlayers.hpp"
#include "../../sdk/MtDTI.hpp"
#include "../../sdk/HitSlow.hpp"
#include "../../sdk/LastHit.hpp"
#include <cstring>

// Thin __cdecl wrappers: devil4_sdk's functions are mostly __stdcall and take C++ types; plugins get C types and NULL
// checks. Left out on purpose: unit creation and the raw allocators (spawn_or_something, easy_spawn, mt_allocate_heap,
// unit_deallocate: plugin units come with their own API), uactor_sdk's constructors / collision calls, and
// get_joint_from_index (broken: pushad then ret without popad, and it reads index * 9 as an address).

namespace plugins {
namespace {

constexpr int kLines = 32;
constexpr uintptr_t kStylishCount = 0x00E558CC;   // sStylishCount::mpInstance (not get_stylish_count(): it caches its first read)
constexpr uintptr_t kWorkRate = 0x00E558D0;       // sWorkRate::mpInstance (same: get_work_rate() caches)

void* __cdecl object(int which) {
    switch (which) {
    case DMC4_OBJ_AREA: return devil4_sdk::get_sArea();
    case DMC4_OBJ_UNIT: return devil4_sdk::get_sUnit();
    case DMC4_OBJ_RENDER: return devil4_sdk::get_sRender();
    case DMC4_OBJ_MEDIATOR: return devil4_sdk::get_sMediator();
    case DMC4_OBJ_LOCAL_PLAYER: return devil4_sdk::get_local_player();
    case DMC4_OBJ_LOCAL_CAMERA: return devil4_sdk::get_local_camera();
    case DMC4_OBJ_PLAYER_CAMERA: return devil4_sdk::get_player_camera();
    case DMC4_OBJ_STYLISH_COUNT: return *reinterpret_cast<void**>(kStylishCount);
    case DMC4_OBJ_WORK_RATE: return *reinterpret_cast<void**>(kWorkRate);
    default: return nullptr;
    }
}

int __cdecl is_paused() { return devil4_sdk::is_paused(); }
int __cdecl in_gameplay() { return !devil4_sdk::is_not_in_gameplay(); }
int __cdecl is_playing() { return devil4_sdk::is_playing(); }
int __cdecl in_bloody_palace() { return devil4_sdk::is_in_bp(); }
int __cdecl is_loading() { return devil4_sdk::is_loading_arc() || devil4_sdk::is_loading_enemy(); }
int __cdecl enemy_count() { return devil4_sdk::get_enemy_count(); }
float __cdecl style_rank() { return *reinterpret_cast<void**>(kStylishCount) ? devil4_sdk::get_current_style_rank() : 0.0f; }
int __cdecl key_down(uint32_t vk) { return vk < 256 && devil4_sdk::internal_kb_check(vk); }

void* __cdecl line_top(int line) { return line >= 0 && line < kLines ? devil4_sdk::get_moveline_top(line) : nullptr; }
void* __cdecl line_next(void* unit) { return unit ? static_cast<cUnit*>(unit)->mp_next_unit : nullptr; }
int __cdecl in_moveline(void* unit, int line) {
    return unit && line >= 0 && line < kLines && devil4_sdk::check_exists_in_moveline(unit, line);
}
void* __cdecl dti_of(void* obj) { return obj ? devil4_sdk::get_DTI(obj) : nullptr; }
// version 30: the class chain by name
int __cdecl is_kind_of(void* obj, const char* class_name) {
    if (!obj || !class_name) return 0;
    for (const MtDTI* dti = static_cast<const MtDTI*>(devil4_sdk::get_DTI(obj)); dti; dti = dti->mp_parent)
        if (dti->m_name && std::strcmp(dti->m_name, class_name) == 0) return 1;
    return 0;
}
void __cdecl center(void* unit, float* out) {
    if (!unit || !out) return;
    Vector3f v{};
    uactor_sdk::get_center_pos(unit, &v);
    out[0] = v.x;
    out[1] = v.y;
    out[2] = v.z;
}

void* __cdecl load_resource(void* dti, const char* path, uint32_t mode) {
    if (!dti || !path) return nullptr;
    return devil4_sdk::get_stuff_from_files(static_cast<MtDTI*>(dti), const_cast<char*>(path), mode);
}
void __cdecl release_resource(void* resource) {
    if (resource) devil4_sdk::release_resource(static_cast<cResource*>(resource));
}

void* __cdecl effect(const char* path, void* owner, int unit_line, uint32_t group, uint32_t material, int stationary,
                     const float* pos, const float* rot) {
    if (!path) return nullptr;
    return devil4_sdk::effect_generator(const_cast<char*>(path), owner, (uint8_t)unit_line, group, material, stationary != 0,
                                        const_cast<float*>(pos), const_cast<float*>(rot));
}
void __cdecl effect_end(void* effect) {
    if (effect) devil4_sdk::effect_cleanup(reinterpret_cast<uintptr_t>(effect));
}
void* __cdecl effect_stay(int list, int index, const float* quat, const float* pos, void* owner, int register_on_owner) {
    if (!quat || !pos) return nullptr;
    return devil4_sdk::effect_stay(list, index, quat, pos, owner, register_on_owner != 0);
}
void* __cdecl effect_const(int list, int index, void* parent, uint32_t group, uint32_t material, int unit_line, void* owner) {
    return devil4_sdk::effect_const(list, index, parent, group, material, unit_line, owner);
}
void __cdecl register_effect(void* effect, void* player, int type, int id) {
    if (effect && player) devil4_sdk::register_effect(effect, player, type, id);
}
void __cdecl kill_effect(void* player, int id) {
    if (player) devil4_sdk::kill_effect(player, id);
}
void __cdecl finish_effect(void* player, int id) {
    if (player) devil4_sdk::finish_effect(player, id);
}

void __cdecl player_se(void* player, int id) {
    if (player) devil4_sdk::play_player_se(player, id);
}

void __cdecl request_motion(void* player, int body, int motion, uint32_t attr, float interp, float start, float speed) {
    if (player && body >= DMC4_BODY_LOWER && body <= DMC4_BODY_THIRD)
        devil4_sdk::request_motion_body(player, body, motion, attr, interp, start, speed);
}
void __cdecl request_motion_all(void* player, uint32_t motion, uint32_t mode, float speed, float start, float interp) {
    if (player) devil4_sdk::indexed_anim_call(motion, static_cast<uPlayer_old*>(player), mode, speed, start, interp);
}
void __cdecl neutral_air(void* player) {
    if (player) devil4_sdk::neutral_air_transition(static_cast<uPlayer_old*>(player));
}
void* __cdecl held_weapon(void* player) { return player ? devil4_sdk::held_weapon(player) : nullptr; }
uint32_t __cdecl ground_material(void* player) { return player ? devil4_sdk::ground_material(player) : 0; }
int __cdecl load_motion_bank(void* model, const char* path, int bank) {
    return model && path && bank >= 0 && bank < 16 && devil4_sdk::load_motion_bank(model, path, bank);
}
void __cdecl unload_motion_bank(void* model, int bank) {
    if (model && bank >= 0 && bank < 16) devil4_sdk::unload_motion_bank(model, bank);
}
void* __cdecl motion_bank(void* model, int bank) {
    return model && bank >= 0 && bank < 16 ? reinterpret_cast<void*>(devil4_sdk::get_motion_bank(model, bank)) : nullptr;
}
void __cdecl borrow_ctn(void* player, uint32_t bank, uint32_t index) {
    if (player) devil4_sdk::borrow_ctn(player, bank, index);
}
void __cdecl install_ctn_script(void* player, const void* script) {
    if (player && script) devil4_sdk::install_ctn_script(player, script);
}

// version 5: EnemySpawn's list and factories (spawned near the local player, as its hotkeys do)
int __cdecl enemy_type_count() { return EnemySpawn::enemy_count(); }
const char* __cdecl enemy_type_name(int type) { return EnemySpawn::enemy_name(type); }
int __cdecl spawn_enemy(int type) {
    if (!EnemySpawn::enemy_name(type) || !devil4_sdk::get_local_player()) return 0;
    EnemySpawn::spawn_em00x(static_cast<SpawnableEnemyType>(type));
    return 1;
}

// version 7: enemy decisions (PluginThink.cpp) and the state readers
uint32_t __cdecl unit_state(void* unit) { return unit ? *reinterpret_cast<uint32_t*>((uintptr_t)unit + 0x14) : 0; }
uint32_t __cdecl actor_status(void* actor) { return actor ? *reinterpret_cast<uint32_t*>((uintptr_t)actor + 0xEA8) : 0; }

// version 15: an effect on a joint (SE uMotionEffect's following effects)
void* __cdecl effect_joint(const char* path, void* parent, int joint, const float* ofs3, const float* quat4, uint32_t group,
                           uint32_t material) {
    if (!path || !parent) return nullptr;
    return devil4_sdk::effect_joint(const_cast<char*>(path), parent, joint, ofs3, quat4, group, material);
}

// version 24: materials and collision groups
// uModel's material list (+0xA78, count +0xA7C), a material's u offset (+0xB0)
int __cdecl set_material_scroll(void* model, int index, float u) {
    constexpr uintptr_t kMaterials = 0xA78, kMaterialCount = 0xA7C, kUvOffsetU = 0xB0;
    constexpr uint32_t kSaneCount = 256;
    if (!model || index < 0) return 0;
    const uintptr_t materials = *reinterpret_cast<const uintptr_t*>((uintptr_t)model + kMaterials);
    const uint32_t count = *reinterpret_cast<const uint32_t*>((uintptr_t)model + kMaterialCount);
    if (!materials || count > kSaneCount || (uint32_t)index >= count) return 0;
    const uintptr_t material = reinterpret_cast<const uintptr_t*>(materials)[index];
    if (!material) return 0;
    *reinterpret_cast<float*>(material + kUvOffsetU) = u;
    return 1;
}
// cCollisionGroup +0x98 its uCollisionMgr; the manager's report actor +0xD8 (as uActor::damagePreMessage reads it)
constexpr uintptr_t kGroupManager = 0x98, kManagerActor = 0xD8;
void* __cdecl group_actor(void* group) {
    const uintptr_t manager = group ? *reinterpret_cast<const uintptr_t*>((uintptr_t)group + kGroupManager) : 0;
    return manager ? *reinterpret_cast<void* const*>(manager + kManagerActor) : nullptr;
}
// the manager's attack data (+0x28C: the .atk, entry count +0x60, entry table +0x64, an entry's status +0xC) into the
// group's mpAttackStatusSrc (+0xFC)
int __cdecl group_use_entry(void* group, int entry) {
    constexpr uintptr_t kManagerAttacks = 0x28C, kAttackCount = 0x60, kAttackEntries = 0x64, kEntryStatus = 0xC,
                        kGroupAttackSrc = 0xFC;
    const uintptr_t manager = group ? *reinterpret_cast<const uintptr_t*>((uintptr_t)group + kGroupManager) : 0;
    const uintptr_t attacks = manager ? *reinterpret_cast<const uintptr_t*>(manager + kManagerAttacks) : 0;
    if (!attacks || entry < 0 || entry >= *reinterpret_cast<const int*>(attacks + kAttackCount)) return 0;
    const uintptr_t* entries = *reinterpret_cast<const uintptr_t* const*>(attacks + kAttackEntries);
    const uintptr_t chosen = entries ? entries[entry] : 0;
    if (!chosen) return 0;
    *reinterpret_cast<uintptr_t*>((uintptr_t)group + kGroupAttackSrc) = *reinterpret_cast<const uintptr_t*>(chosen + kEntryStatus);
    return 1;
}

// version 25: an actor's velocity (uActor::mVel +0xEC0)
int __cdecl actor_velocity(void* actor, const float* set3, float* get3) {
    constexpr uintptr_t kActorVelocity = 0xEC0;
    constexpr int kEnemyLine = 15;
    if (!actor || !(in_moveline(actor, kEnemyLine) || is_actor(actor))) return 0;
    float* velocity = reinterpret_cast<float*>((uintptr_t)actor + kActorVelocity);
    if (get3) {
        for (int axis = 0; axis < 3; ++axis) get3[axis] = velocity[axis];
    }
    if (set3) {
        for (int axis = 0; axis < 3; ++axis) velocity[axis] = set3[axis];
    }
    return 1;
}

// version 32: holding an enemy (FreeRide's hold: the uEnemy hit-stop timer +0x1434 topped up, so uEnemy::move skips
// every routine and the enemy stands in its pose; mVel +0xEC0 zeroed; mPos +0x30 / mQuat +0x40 placed)
namespace held_enemy {
constexpr uintptr_t kUnitState = 0x4, kPos = 0x30, kQuat = 0x40, kActorStatus = 0xEA8, kVelocity = 0xEC0,
                    kHitStopTimer = 0x1434;
constexpr uint32_t kDead = 0x80;
constexpr int kEnemyLine = 15;
bool alive(void* enemy) {
    if (!enemy || !in_moveline(enemy, kEnemyLine)) return false;
    const uintptr_t unit = (uintptr_t)enemy;
    const uint32_t state = *reinterpret_cast<const uint32_t*>(unit + kUnitState) & 7;
    return (state == 1 || state == 2) && !(*reinterpret_cast<const uint32_t*>(unit + kActorStatus) & kDead);
}
} // namespace held_enemy

// version 60
int __cdecl enemy_slow(void* enemy, float rate, float frames, int through_hits) {
    return held_enemy::alive(enemy) && hit_slow::slow((uintptr_t)enemy, rate, frames, through_hits != 0) ? 1 : 0;
}

int __cdecl enemy_hold(void* enemy, const float* pos3, const float* quat4, float frames) {
    using namespace held_enemy;
    if (!alive(enemy)) return 0;
    const uintptr_t unit = (uintptr_t)enemy;
    float& timer = *reinterpret_cast<float*>(unit + kHitStopTimer);
    if (timer < frames) timer = frames;
    float* velocity = reinterpret_cast<float*>(unit + kVelocity);
    velocity[0] = velocity[1] = velocity[2] = 0.0f;
    if (pos3) {
        float* position = reinterpret_cast<float*>(unit + kPos);
        for (int axis = 0; axis < 3; ++axis) position[axis] = pos3[axis];
    }
    if (quat4) {
        float* rotation = reinterpret_cast<float*>(unit + kQuat);
        for (int part = 0; part < 4; ++part) rotation[part] = quat4[part];
    }
    return 1;
}

void __cdecl enemy_release(void* enemy) {
    if (held_enemy::alive(enemy)) *reinterpret_cast<float*>((uintptr_t)enemy + held_enemy::kHitStopTimer) = 0.0f;
}

int __cdecl difficulty() {
    const sMediator* mediator = devil4_sdk::get_sMediator();
    return mediator ? static_cast<int>(mediator->gameDifficulty) : 0;
}
float __cdecl enemy_hit_stop(void* enemy) {
    return held_enemy::alive(enemy) ? *reinterpret_cast<const float*>((uintptr_t)enemy + held_enemy::kHitStopTimer) : -1.0f;
}

// version 71
void* __cdecl last_attacker(void* actor) { return reinterpret_cast<void*>(last_hit::attacker_of((uintptr_t)actor)); }

float __cdecl model_transparency(void* model, const float* set) {
    constexpr uintptr_t kTransparency = 0xE20;   // uDevil4Model::mTransparency (draw 0x522DC0 skips it at <= 0)
    if (!model || !is_kind_of(model, "uDevil4Model")) return -1.0f;
    float& transparency = *reinterpret_cast<float*>((uintptr_t)model + kTransparency);
    if (set) transparency = *set;
    return transparency;
}

const dmc4_game_api g_game = {
    sizeof(dmc4_game_api),
    object,
    is_paused,
    in_gameplay,
    is_playing,
    in_bloody_palace,
    is_loading,
    enemy_count,
    style_rank,
    key_down,
    line_top,
    in_moveline,
    dti_of,
    center,
    load_resource,
    release_resource,
    effect,
    effect_end,
    effect_stay,
    effect_const,
    register_effect,
    kill_effect,
    finish_effect,
    player_se,
    request_motion,
    request_motion_all,
    neutral_air,
    held_weapon,
    ground_material,
    load_motion_bank,
    unload_motion_bank,
    motion_bank,
    borrow_ctn,
    install_ctn_script,
    enemy_type_count,
    enemy_type_name,
    spawn_enemy,
    think_add,
    think_remove,
    unit_state,
    actor_status,
    effect_joint,
    set_material_scroll,
    group_actor,
    group_use_entry,
    actor_velocity,
    is_kind_of,
    enemy_hold,
    enemy_release,
    model_transparency,
    line_next,
    enemy_slow,
    enemy_hit_stop,
    difficulty,
    last_attacker,
};

} // namespace

const dmc4_game_api* game_api() { return &g_game; }

} // namespace plugins
