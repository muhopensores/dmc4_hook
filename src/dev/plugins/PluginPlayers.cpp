#include "PluginPlayers.hpp"
#include "PluginHost.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../../sdk/Devil4.hpp"
#include "../../sdk/EnemyClasses.hpp"
#include "../../sdk/Collision.hpp"
#include "../../sdk/Custom.hpp"
#include "../../sdk/MtMath.hpp"
#include "../../sdk/uCollisionMgr.hpp"
#include "../../sdk/MoveRegistry.hpp"
#include "../../sdk/OwnObject.hpp"
#include "../../sdk/Clones.hpp"
#include "../../sdk/Cam.hpp"
#include "../../sdk/Bindings.hpp"
#include "../../sdk/uPlayer.hpp"
#include "../../sdk/ModelCns.hpp"
#include "../../sdk/Players.hpp"
#include "../../sdk/PlayerClasses.hpp"
#include "../../sdk/PlayerTypes.hpp"
#include "../../sdk/HitSlots.hpp"
#include "../../sdk/FootIk.hpp"
#include "../../sdk/PlayerCalls.hpp"
#include "../../sdk/CommandOverrides.hpp"
#include "../../mods/EnemyTracker.hpp"
#include "../../mods/HealthSettings.hpp"
#include "../../sdk/PerfectDodge.hpp"
#include "../../sdk/CameraFocus.hpp"
#include "../../sdk/SlowTime.hpp"
#include "../../sdk/ShellOwner.hpp"
#include "../../sdk/PlayerShells.hpp"
#include "../../sdk/CharacterSelect.hpp"
#include "../../sdk/Rollback.hpp"
#include "../../sdk/MotionRegistry.hpp"
#include "../../mods/AfterImage.hpp"
#include "../../mods/EnemyAI.hpp"   // provoke::taunted
#include "../../mods/ThirdPersonAim.hpp"   // aim_view
#include "../../sdk/GripLockOn.hpp"
#include "../../sdk/MtDTI.hpp"
#include "../../sdk/NoPush.hpp"
#include "../../sdk/SpineAim.hpp"
#include "../coop/CoopContext.hpp"
#include "../coop/CoopPvp.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

// player_info (sdk/Players.hpp) answers with and without co-op: without it there is one player, the game's own.
// run_as uses CoopContext's swap of sMediator::mpPlayer (+0x24), its camera, pad and lock-on values: the same one Coop
// does around a player 2-4's unit updates. That swap doesn't nest (swap_to refuses while one is active), so run_as
// leaves only a swap it made itself.

namespace plugins {
namespace {

constexpr uintptr_t kMediator = 0x00E558B8;   // sMediator::mpInstance
constexpr uintptr_t kMedPlayer = 0x24;        // sMediator::mpPlayer: the player most game code reads

int __cdecl count() { return player_info::count(); }
void* __cdecl get(int index) { return reinterpret_cast<void*>(player_info::player(index)); }
int __cdecl index_of(void* unit) { return player_info::index_of(reinterpret_cast<uintptr_t>(unit)); }
// a player, or a clone of one (sdk/Clones): what the players functions act on
bool actor(void* unit) { return index_of(unit) >= 0 || clones::owner_of(reinterpret_cast<uintptr_t>(unit)) != 0; }
int __cdecl has_keyboard(void* player) { return player && player_info::has_keyboard(reinterpret_cast<uintptr_t>(player)); }
void* __cdecl keyboard_player() { return reinterpret_cast<void*>(player_info::keyboard_player()); }
int __cdecl view_rect(int index, float* rect) { return rect && player_info::view_rect(index, rect); }

void* __cdecl current() {
    const uintptr_t med = *reinterpret_cast<const uintptr_t*>(kMediator);
    return med ? *reinterpret_cast<void* const*>(med + kMedPlayer) : nullptr;
}

int __cdecl run_as(dmc4_plugin* self, void* player, dmc4_callback fn, void* user) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(player);
    if (!self || !fn || player_info::index_of(p) < 0) return 0;
    if (current() == player) {   // already his context (player 1 outside any swap, or inside his own update)
        return run_guarded(self, fn, user, "a players->run_as callback") ? 1 : 0;
    }
    if (!coop_context::enter_player(p)) return 0;   // another player's context is active: fn isn't called
    const bool ok = run_guarded(self, fn, user, "a players->run_as callback");
    coop_context::leave();   // also after a crash: player 1 must get his place back
    return ok ? 1 : 0;
}

// ---- version 10: characters and player classes ----
// A registered class's create / destroy run through run_guarded (a crash stops the plugin; the class goes on without
// them). The slot functions are called by the game itself and can't be guarded.

struct PluginClass {
    dmc4_plugin* self = nullptr;
    int character = -1;   // its registry number once added
    void (*create)(void*, void*, void*) = nullptr;
    void (*destroy)(void*, void*, void*) = nullptr;
    uint32_t (*motion)(void*, uint32_t, void*) = nullptr;
    uint32_t (*checksum)(void*, const void*, void*) = nullptr;
    void* user = nullptr;
};
std::deque<PluginClass> g_classes;   // the SDK keeps pointers to them (ClassDesc::user)

struct ClassCall {
    PluginClass* c;
    uintptr_t player;
    void* fields;
    bool create;
};
void __cdecl call_class(void* u) {
    auto* k = static_cast<ClassCall*>(u);
    (k->create ? k->c->create : k->c->destroy)(reinterpret_cast<void*>(k->player), k->fields, k->c->user);
}
void t_create(uintptr_t player, void* fields, void* user) {
    auto* c = static_cast<PluginClass*>(user);
    ClassCall k{c, player, fields, true};
    if (c->create) run_guarded(c->self, call_class, &k, "a player class's create callback");
}
void t_destroy(uintptr_t player, void* fields, void* user) {
    auto* c = static_cast<PluginClass*>(user);
    ClassCall k{c, player, fields, false};
    if (c->destroy) run_guarded(c->self, call_class, &k, "a player class's destroy callback");
}
struct MotionCall {
    PluginClass* c;
    uintptr_t player;
    uint32_t motion, out;
};
void __cdecl call_motion(void* u) {
    auto* k = static_cast<MotionCall*>(u);
    k->out = k->c->motion(reinterpret_cast<void*>(k->player), k->motion, k->c->user);
}
// a crash (or a stopped plugin) leaves it to the character file's <remap>s
uint32_t t_motion(uintptr_t player, uint32_t motion, void* user) {
    auto* c = static_cast<PluginClass*>(user);
    MotionCall k{c, player, motion, DMC4_MOTION_FILE};
    run_guarded(c->self, call_motion, &k, "a player class's motion callback");
    return k.out;
}

struct ChecksumCall {
    PluginClass* c;
    uintptr_t player;
    const void* fields;
    uint32_t out;
};
void __cdecl call_checksum(void* u) {
    auto* k = static_cast<ChecksumCall*>(u);
    k->out = k->c->checksum(reinterpret_cast<void*>(k->player), k->fields, k->c->user);
}
// a crash (or a stopped plugin) gives 0: not compared
uint32_t t_checksum(uintptr_t player, const void* fields, void* user) {
    auto* c = static_cast<PluginClass*>(user);
    ChecksumCall k{c, player, fields, 0};
    run_guarded(c->self, call_checksum, &k, "a player class's checksum callback");
    return k.out;
}

int __cdecl character_count() { return player_types::count(); }
const char* __cdecl character_name(int character) { return player_types::name(character); }
int __cdecl find_character(const char* name) { return player_types::find(name); }
int __cdecl character_of(void* player) { return player_types::of(reinterpret_cast<uintptr_t>(player)); }
int __cdecl character_base(int character) { return player_types::base(character); }

int __cdecl register_class(dmc4_plugin* self, const dmc4_player_class* in) {
    if (!self || !in) return -1;
    if (in->size < offsetof(dmc4_player_class, flags)) {   // the first version's fields (to `user`) at least
        plugin_log(self, DMC4_LOG_ERROR, "players->register_class: the struct's size isn't set");
        return -1;
    }
    dmc4_player_class d = {};   // an older plugin's smaller struct: the rest stays zero
    std::memcpy(&d, in, std::min<size_t>(in->size, sizeof d));
    const std::string label = d.name ? d.name : "(no name)";
    int parent = -1;
    if (d.parent && *d.parent && (parent = player_types::find(d.parent)) < 0) {
        plugin_log(self, DMC4_LOG_ERROR, "player class " + label + " not registered: no character named " + d.parent);
        return -1;
    }
    std::vector<player_classes::Slot> slots;
    for (int i = 0; d.slots && i < d.slot_count; ++i) {
        slots.push_back({d.slots[i].index, reinterpret_cast<uintptr_t>(d.slots[i].fn)});
    }
    PluginClass& pc = g_classes.emplace_back();
    pc.self = self;
    pc.create = d.create;
    pc.destroy = d.destroy;
    pc.motion = d.motion;
    pc.checksum = d.checksum;
    pc.user = d.user;
    player_classes::ClassDesc cd = {};
    cd.name = d.name;
    cd.file = d.file;
    cd.base = d.base;
    cd.parent = parent;
    cd.extra_size = d.extra_size;
    cd.slots = slots.data();
    cd.slot_count = (int)slots.size();
    cd.extra_slots = d.extra_slots;
    cd.archive = d.archive;
    cd.create = t_create;
    cd.destroy = t_destroy;
    cd.motion = d.motion ? t_motion : nullptr;
    cd.checksum = d.checksum ? t_checksum : nullptr;
    cd.user = &pc;
    cd.flags = d.flags & (DMC4_CLASS_OWN_MOVES | DMC4_CLASS_OWN_OBJECT | DMC4_CLASS_LOCKON_NO_STANCE | DMC4_CLASS_NO_LOCKON_ROLL);
    cd.actions = d.actions;
    cd.action_count = d.action_count;
    std::string why;
    const int n = player_classes::add(cd, &why);
    if (n < 0) {
        g_classes.pop_back();
        plugin_log(self, DMC4_LOG_ERROR, "player class " + label + " not registered: " + why);
        return -1;
    }
    pc.character = n;
    plugin_log(self, DMC4_LOG_INFO, "player class " + label + " registered: character " + std::to_string(n) + " on " +
                                        (d.base == DMC4_CHAR_NERO ? "Nero" : "Dante") + ", " +
                                        std::to_string(slots.size()) + " slot(s) replaced, " +
                                        std::to_string(d.extra_size) + " bytes of its own");
    return n;
}

uintptr_t __cdecl base_slot(int character, int slot) { return player_classes::base_slot(character, slot); }
void* __cdecl class_fields(void* player) { return player_classes::fields(reinterpret_cast<uintptr_t>(player)); }
void __cdecl set_player1(int character) { player_types::set_player1(character); }

// ---- version 11 ----

// uPlayer::requestSetMotion_2 0x821450 (al = forcible, ecx = the player): the whole body, the coat following
void __cdecl set_motion(void* player, int motion, uint32_t attr, float interp, float start, float speed)
{
    if (!actor(player) || motion < 0 || motion > 0xFFFE) {
        return;
    }
    devil4_sdk::indexed_anim_call((uint32_t)motion, (uPlayer_old*)player, attr, speed, start, interp);
}

// uPlayer::setActionFootwork 0x7AA2C0 (__userpurge: this@esi, float interp, char set_motion; callee pops)
void __cdecl set_action_footwork(void* player, float interp, int set_motion)
{
    if (!actor(player)) {
        return;
    }
    const uintptr_t fn = 0x007AA2C0;
    const int flag = set_motion ? 1 : 0;
    __asm {
        pushad
        mov esi, player
        push flag
        push interp
        call fn
        popad
    }
}

uintptr_t __cdecl player_slot(int slot) { return player_classes::uplayer_slot(slot); }

// ---- version 12: the game's uPlayer helpers for coded moves (conventions read from DX9 callers; addresses DX9) ----

int __cdecl add_move_row(dmc4_plugin* self, int character, const uint32_t row[14]) {
    if (!row) {
        plugin_log(self, DMC4_LOG_ERROR, "add_move_row: no row");
        return 0;
    }
    const int owner = player_classes::table_owner(character);
    if (owner < 0) {
        plugin_log(self, DMC4_LOG_ERROR, "add_move_row: character " + std::to_string(character) + " has no attack table of its own");
        return 0;
    }
    const int marker = player_classes::add_row(owner, row);
    // the row's id through checkAtck's gate; an id add_move registered before keeps its tick (register_move replaces the
    // entry: Ryu's rows, added after his ticks, left ids 1-3 with none and the attack stood still, 2026-12-15)
    if (marker && !move_registry::registered(owner, row[1]) && !move_registry::register_move(owner, row[1], nullptr, nullptr)) {
        plugin_log(self, DMC4_LOG_ERROR, "add_move_row: the move registry is full");
        return 0;
    }
    return marker;
}

// uPlayer::setAction, vtable slot 101 (thiscall, retn 4)
void __cdecl set_action(void* player, int action) {
    if (!actor(player)) return;
    using Fn = void(__fastcall*)(void*, void*, int);
    reinterpret_cast<Fn>((*reinterpret_cast<uintptr_t**>(player))[101])(player, nullptr, action);
}

// uPlayer::getLockOnTarget, vtable slot 170 (thiscall (bool, bool, uActor*), retn 0Ch) as Dante's air trick asks it
// (1, 0, 0): a cLockOnTarget (+0x8 the unit, +0x10 the lock-on point)
void* __cdecl lockon_target(void* player, float* pos3) {
    if (!actor(player)) return nullptr;
    using Fn = uintptr_t(__fastcall*)(void*, void*, int, int, int);
    const uintptr_t t = reinterpret_cast<Fn>((*reinterpret_cast<uintptr_t**>(player))[170])(player, nullptr, 1, 0, 0);
    if (!t) return nullptr;
    if (pos3) std::memcpy(pos3, reinterpret_cast<const void*>(t + 0x10), 12);
    return *reinterpret_cast<void**>(t + 8);
}

// uPlayer::getTargetAngle 0x7AD570 (__usercall: eax = the player, ecx = the point; xmm0 = the yaw)
float __cdecl target_angle(void* player, const float* pos3) {
    if (!actor(player) || !pos3) return 0.0f;
    alignas(16) float p[4] = { pos3[0], pos3[1], pos3[2], 0.0f };
    float* pp = p;
    float r = 0.0f;
    const uintptr_t fn = 0x007AD570;
    __asm {
        pushad
        mov eax, player
        mov ecx, pp
        call fn
        movss r, xmm0
        popad
    }
    return r;
}

// uPlayer::calcSpeedXZ 0x7ACAB0 (__userpurge: esi = the player, float yaw; retn 4)
void __cdecl calc_speed_xz(void* player, float yaw) {
    if (!actor(player)) return;
    const uintptr_t fn = 0x007ACAB0;
    __asm {
        pushad
        mov esi, player
        push yaw
        call fn
        popad
    }
}

// uPlayer::setActionFall 0x7AA410 (__userpurge: eax = the player, edi = the jump type, xmm1 = gravity; stack: interp,
// speed y, a drag constant (0.98, as SE's callers pass), keep-facing; retn 10h), as Dante's air escapes call it
void __cdecl set_action_fall(void* player, int jump_type, float interp, float speed_y, float gravity) {
    if (!actor(player)) return;
    const uintptr_t fn = 0x007AA410;
    const float drag = 0.98f;
    __asm {
        pushad
        push 1
        push drag
        push speed_y
        push interp
        mov eax, player
        mov edi, jump_type
        movss xmm1, gravity
        call fn
        popad
    }
}

// uPlayer::isLand 0x7BF8E0 (__usercall: eax = the player; al)
int __cdecl is_land(void* player) {
    if (!actor(player)) return 0;
    const uintptr_t fn = 0x007BF8E0;
    uint8_t r = 0;
    __asm {
        pushad
        mov eax, player
        call fn
        mov r, al
        popad
    }
    return r;
}

// uPlayer::requestSetMotionAttribute 0x8213B0 (__usercall: ecx = the player, edi = the controller, si = the attribute)
void __cdecl request_motion_attr(void* player, int body, int attr) {
    if (!actor(player)) return;
    const uintptr_t fn = 0x008213B0;
    __asm {
        pushad
        mov ecx, player
        mov edi, body
        mov esi, attr
        call fn
        popad
    }
}

// sub_7AC930, the row command check of uPlayer::checkAtckSub (__usercall: ecx = the row, edi = a bool in / out,
// esi = the player; al = 1 when the row's command isn't entered)
int __cdecl row_command(void* player, const uint32_t row[14], int* reserved) {
    if (!actor(player) || !row) return 1;
    const uintptr_t fn = 0x007AC930;
    uint8_t flag = reserved && *reserved ? 1 : 0;
    uint8_t* pf = &flag;
    uint8_t r = 0;
    __asm {
        pushad
        mov ecx, row
        mov edi, pf
        mov esi, player
        call fn
        mov r, al
        popad
    }
    if (reserved) *reserved = flag;
    return r;
}

int __cdecl line_cast(const float* from3, const float* to3, uint32_t filter, float* hit3) {
    if (!from3 || !to3) return 0;
    collision::CollParam param = collision::line_param(filter ? filter : (collision::COLL_GROUND | collision::COLL_WALL));
    MtLineSegment seg{ { from3[0], from3[1], from3[2] }, { to3[0], to3[1], to3[2] } };
    collision::LineResult hit{};
    if (!collision::find_intersection(&param, &seg, true, &hit)) return 0;
    if (hit3) { hit3[0] = hit.hitPos.x; hit3[1] = hit.hitPos.y; hit3[2] = hit.hitPos.z; }
    return 1;
}

// version 29: the surface hit too (dmc4_hook's WallRun reads walls the same way)
int __cdecl line_cast_surface(const float* from3, const float* to3, uint32_t filter, float* hit3, float* normal3,
                              uint32_t* surface_attr) {
    if (!from3 || !to3) return 0;
    collision::CollParam param = collision::line_param(filter ? filter : (collision::COLL_GROUND | collision::COLL_WALL));
    MtLineSegment seg{ { from3[0], from3[1], from3[2] }, { to3[0], to3[1], to3[2] } };
    collision::LineResult hit{};
    if (!collision::find_intersection(&param, &seg, true, &hit)) return 0;
    if (hit3) { hit3[0] = hit.hitPos.x; hit3[1] = hit.hitPos.y; hit3[2] = hit.hitPos.z; }
    if (normal3) {
        const MtVector3 normal = collision::tri_normal(&hit);
        normal3[0] = normal.x; normal3[1] = normal.y; normal3[2] = normal.z;
    }
    if (surface_attr) *surface_attr = hit.pTriangle ? *(const uint32_t*)(hit.pTriangle + 0x14) : 0u;
    return 1;
}

// version 29: motion sets of the plugins' characters (the registry's handle + 1)
int __cdecl motion_set_add(dmc4_plugin* self, const char* character, const char* body_lmt, const char* coat_lmt) {
    if (!self || !character || !body_lmt || !*body_lmt) return 0;
    const int found = player_types::find(character);
    const int base = found >= 0 ? player_types::base(found) : -1;
    if (base < 0) { plugin_log(self, DMC4_LOG_ERROR, "motion_set_add: no character named so"); return 0; }
    const int slot = base == player_types::kNero ? motion_registry::NERO : motion_registry::DANTE;
    motion_registry::SetDesc desc;
    desc.owner = std::string("plugin ") + character;
    desc.body[slot] = body_lmt;
    if (coat_lmt && *coat_lmt) desc.coat[slot] = coat_lmt;
    const motion_registry::Handle handle = motion_registry::add(desc);
    return handle >= 0 ? handle + 1 : 0;
}
int __cdecl motion_set_word(int set, void* player, int block) {
    if (set <= 0 || !player) return -1;
    if (!motion_registry::ready(set - 1, (uintptr_t)player)) return -1;
    return motion_registry::word(set - 1, (uintptr_t)player, block);
}

int __cdecl afterimage(void* player) { return player && after_image::spawn((uintptr_t)player) ? 1 : 0; }
// body_tilt: per player, the axis / angle and the game frame it lasts to; SpineAim asks through the provider
struct BodyTilt { uintptr_t player; float axis[3]; float degrees; uint64_t until; };
BodyTilt g_tilts[8];
bool g_tilt_provider = false;
bool tilt_provider(uintptr_t player, spine_aim::Request& out) {
    const uint64_t now = frame_number();
    for (const BodyTilt& tilt : g_tilts) {
        if (tilt.player != player || tilt.until < now) continue;
        out.tilt_set = true;
        out.tilt_deg = tilt.degrees;
        out.tilt_axis = glm::vec3(tilt.axis[0], tilt.axis[1], tilt.axis[2]);
        return true;
    }
    return false;
}
int __cdecl body_tilt(void* player, const float* axis3, float degrees, int frames) {
    if (!player) return 0;
    if (!g_tilt_provider) {
        if (!spine_aim::add_provider(&tilt_provider)) return 0;
        g_tilt_provider = true;
    }
    const uint64_t now = frame_number();
    BodyTilt* slot = nullptr;
    for (BodyTilt& tilt : g_tilts)
        if (tilt.player == (uintptr_t)player) { slot = &tilt; break; }
    if (!slot)
        for (BodyTilt& tilt : g_tilts)
            if (!tilt.player || tilt.until < now) { slot = &tilt; break; }
    if (!slot) return 0;
    const float size = axis3 ? std::sqrt(axis3[0] * axis3[0] + axis3[1] * axis3[1] + axis3[2] * axis3[2]) : 0.0f;
    if (frames <= 0 || degrees == 0.0f || size < 1e-6f) {
        slot->player = 0;
        return 1;
    }
    slot->player = (uintptr_t)player;
    for (int axis = 0; axis < 3; ++axis) slot->axis[axis] = axis3[axis] / size;
    slot->degrees = degrees;
    slot->until = now + (uint64_t)frames;
    return 1;
}

// aim_pitch (version 44): per player, the pitch axis / angle and the game frame it lasts to; SpineAim asks through the
// provider (its own: a player may tilt and pitch at once)
struct AimPitch { uintptr_t player; float axis[3]; float degrees; uint64_t until; };
AimPitch g_pitches[8];
bool g_pitch_provider = false;
bool pitch_provider(uintptr_t player, spine_aim::Request& out) {
    const uint64_t now = frame_number();
    for (const AimPitch& pitch : g_pitches) {
        if (pitch.player != player || pitch.until < now) continue;
        out.pitch_set = true;
        out.pitch_deg = pitch.degrees;
        out.pitch_axis = glm::vec3(pitch.axis[0], pitch.axis[1], pitch.axis[2]);
        return true;
    }
    return false;
}
int __cdecl aim_pitch(void* player, const float* dir3, float degrees, int frames) {
    if (!player) return 0;
    if (!g_pitch_provider) {
        if (!spine_aim::add_provider(&pitch_provider)) return 0;
        g_pitch_provider = true;
    }
    const uint64_t now = frame_number();
    AimPitch* slot = nullptr;
    for (AimPitch& pitch : g_pitches)
        if (pitch.player == (uintptr_t)player) { slot = &pitch; break; }
    if (!slot)
        for (AimPitch& pitch : g_pitches)
            if (!pitch.player || pitch.until < now) { slot = &pitch; break; }
    if (!slot) return 0;
    // the axis: the horizontal aim direction x up, so a positive angle raises the aim
    const float across = dir3 ? std::sqrt(dir3[0] * dir3[0] + dir3[2] * dir3[2]) : 0.0f;
    if (frames <= 0 || across < 1e-6f) {
        slot->player = 0;
        return 1;
    }
    slot->player = (uintptr_t)player;
    slot->axis[0] = -dir3[2] / across;
    slot->axis[1] = 0.0f;
    slot->axis[2] = dir3[0] / across;
    slot->degrees = degrees;
    slot->until = now + (uint64_t)frames;
    return 1;
}

// aim_view (version 44): ThirdPersonAim's shoulder camera and crosshair for a move (mods/ThirdPersonAim, tps::request_view)
int __cdecl aim_view(void* player, float* point3) {
    if (!player) return 0;
    tps::request_view((uintptr_t)player);
    float point[3];
    if (!tps::view_point((uintptr_t)player, point)) return 0;
    if (point3) { point3[0] = point[0]; point3[1] = point[1]; point3[2] = point[2]; }
    return 1;
}

// aim_view_plain (version 53): the same without the crosshair drawn (NG3 Ryu's Ninpo aim)
int __cdecl aim_view_plain(void* player, float* point3) {
    if (!player) return 0;
    tps::request_view((uintptr_t)player, false);
    float point[3];
    if (!tps::view_point((uintptr_t)player, point)) return 0;
    if (point3) { point3[0] = point[0]; point3[1] = point[1]; point3[2] = point[2]; }
    return 1;
}

// afterimage_shaped (version 54): a tinted copy whose glow reach / brightness change over its life (NG3 Ryu's NG4 look)
int __cdecl afterimage_shaped(void* player, const float* rgb3, float alpha, const float* shape4) {
    return player && rgb3 && shape4 && after_image::spawn_shaped((uintptr_t)player, rgb3, alpha, shape4) ? 1 : 0;
}

int __cdecl camera_hold(void* player, int frames, float follow) {
    return camera_focus::hold((uintptr_t)player, frames, follow) ? 1 : 0;
}
// version 73
int __cdecl camera_hold_centre(void* player, const float* point3, float share) {
    return camera_focus::hold_centre((uintptr_t)player, point3, share) ? 1 : 0;
}

// version 40: uDevilCamera::vibReq_2 0x531A80 (this in edi; kind, strength, frames, axis, MtVector3* at; retn 14h), the
// call NeroGunslinger's shot shake makes: kind 3, the x axis (1), no position
constexpr uintptr_t kVibRequest2 = 0x00531A80;
constexpr uintptr_t kCameraOfMediator = 0xD0;   // sMediator -> uDevilCamera
int __cdecl camera_shake(void* player, int strength, int frames) {
    (void)player;
    if (strength <= 0 || frames <= 0) return 0;
    const uintptr_t mediator = *(const uintptr_t*)static_mediator_ptr;
    const uintptr_t camera = mediator ? *(const uintptr_t*)(mediator + kCameraOfMediator) : 0;
    if (!camera) return 0;
    uintptr_t function = kVibRequest2;
    __asm {
        pushad
        mov edi, camera
        push 0
        push 1
        push frames
        push strength
        push 3
        call function
        popad
    }
    return 1;
}

// uPlayer::setPadVibration 0x7AC130 (this in edx, kind in eax)
constexpr uintptr_t kSetPadVibration = 0x007AC130;
void __cdecl pad_vibration(void* player, int kind) {
    if (!player || kind < 0) return;
    uintptr_t function = kSetPadVibration;
    __asm {
        pushad
        mov edx, player
        mov eax, kind
        call function
        popad
    }
}

void __cdecl set_invincible(void* player, int on) {
    if (player) static_cast<uPlayer*>(player)->mIsInvincible = on != 0;
}

int __cdecl joint_world(void* model, int joint, float* out16) {
    if (!model || !out16 || joint < 0 || joint > 255) return 0;
    const float* matrix = model_cns::joint_matrix((uintptr_t)model, joint);
    if (!matrix) return 0;
    for (int index = 0; index < 16; ++index) out16[index] = matrix[index];
    return 1;
}

int __cdecl afterimage_tinted(void* player, const float* rgb3, float alpha) {
    return player && rgb3 && after_image::spawn_tinted((uintptr_t)player, rgb3, alpha) ? 1 : 0;
}
// version 30
int __cdecl allow_grips(dmc4_plugin* self, int character, int snatch_action) {
    if (!self || !grip_lockon::allow(character, snatch_action)) {
        if (self) plugin_log(self, DMC4_LOG_ERROR, "allow_grips: no such character, or the hooks failed");
        return 0;
    }
    return 1;
}

// version 31
void __cdecl no_push_for(void* player, int frames) { push_pass::set((uintptr_t)player, frames); }

// ---- version 33 ----
// the base's hitMessage flag (MoveDef's attack_hit): Dante +0x14D95, Nero +0xCD81, an own object sdk/OwnObject's
int __cdecl attack_hit(void* player) {
    const uintptr_t pl = (uintptr_t)player;
    if (!pl) return 0;
    if (!player_types::has_base_object(pl)) return own_object::attack_hit(pl) ? 1 : 0;
    const bool nero = player_types::is_nero_base(player_types::of(pl));
    return *reinterpret_cast<const uint8_t*>(pl + (nero ? 0xCD81 : 0x14D95)) != 0 ? 1 : 0;
}

// ---- version 13: coded attacks ----

// add_move: ids of a class's own table run through move_registry (its slot 156 dispatches them); the registry's state
// functions take no context, so one thunk finds the plugin's tick by (table owner, id).
struct PluginMove {
    int owner = -1;
    uint32_t id = 0;
    dmc4_plugin* self = nullptr;
    void (*tick)(void*, uint32_t) = nullptr;
};
std::deque<PluginMove> g_moves;

void __stdcall plugin_move_tick(uintptr_t player, uint32_t id) {
    const int owner = player_classes::table_owner(player_types::of(player));
    for (const PluginMove& move : g_moves) {
        if (move.owner == owner && move.id == id && move.tick) {
            call_plugin(move.self, "a move's tick (add_move)", [&] { move.tick(reinterpret_cast<void*>(player), id); });
            return;
        }
    }
}

int __cdecl add_move(dmc4_plugin* self, int character, uint32_t id, void (*tick)(void*, uint32_t)) {
    const int owner = player_classes::table_owner(character);
    if (owner < 0) {
        plugin_log(self, DMC4_LOG_ERROR, "add_move: character " + std::to_string(character) + " has no attack table of its own");
        return 0;
    }
    if (!move_registry::register_move(owner, id, nullptr, &plugin_move_tick)) {
        plugin_log(self, DMC4_LOG_ERROR, "add_move: the move registry is full");
        return 0;
    }
    for (PluginMove& m : g_moves) {
        if (m.owner == owner && m.id == id) { m.self = self; m.tick = tick; return 1; }
    }
    g_moves.push_back({owner, id, self, tick});
    return 1;
}

// uPlayer::setActionAtck 0x7AAC80 (__userpurge: eax = the player, ecx = the id; stack: the body, -1 = all; retn 4)
void __cdecl set_action_atck(void* player, uint32_t id) {
    if (!actor(player)) return;
    const uintptr_t fn = 0x007AAC80;
    __asm {
        pushad
        push 0xFFFFFFFF
        mov eax, player
        mov ecx, id
        call fn
        popad
    }
}

// attack_sphere: MoveDef's AttackShell recipe (dev/movedef/MoveDefShell.cpp, after uEm019_ice::setup 0x680B80) on a
// unit standing still: the .atk entry in a kind-1 (player shell) group of one sphere, removed after `life` ticks.
constexpr uintptr_t kCollMgrDtor = 0x0050B480;   // uCollisionMgr::~uCollisionMgr(this@ecx)

struct PointShell : CustomUnit<PointShell> {
    uCollisionMgr coll;
    kCollPrim prim;
    kAttackStatus atk;
    cCollisionGroup* group = nullptr;
    uintptr_t rsrc = 0;      // the .atk, held until startup's init_0 takes its own reference
    float radius = 0.0f, life = 0.0f, age = 0.0f;
    bool ended = false;

    PointShell(const float* pos, float radius_, uintptr_t rsrc_, const kAttackStatus& atk_, float life_)
        : rsrc(rsrc_), radius(radius_), life(life_) {
        std::memset(&coll, 0, sizeof(coll));
        custom_utils::uCollisionMgrCons(&coll);
        std::memset(&prim, 0, sizeof(prim));
        std::memcpy(&atk, &atk_, sizeof(atk));
        this->mActorType = 5;   // a shell
        this->mWorkRate.mType = 9;
        this->mPos.x = pos[0]; this->mPos.y = pos[1]; this->mPos.z = pos[2];
        mt_yaw_quat(0.0f, this->mQuat);
    }
    void destructor(uint32_t flag) {
        player_shells::disown(reinterpret_cast<uintptr_t>(this));
        if (rsrc) devil4_sdk::release_resource((cResource*)rsrc);
        ((void(__fastcall*)(uCollisionMgr*, int))kCollMgrDtor)(&coll, 0);
        CustomActor::destructor(flag);
    }
    void startup() {
        custom_utils::updateLmat(this);
        custom_utils::updateWmat(this);
        custom_utils::load_atk_col((void*)rsrc, nullptr, &coll, this);
        devil4_sdk::release_resource((cResource*)rsrc);
        rsrc = 0;
        prim.mType = PRIM_TYPE_SPHERE;
        prim.mBone0 = prim.mBone1 = -1;
        prim.mRadius = radius;
        prim.mDummy = -1;
        group = custom_utils::add_prim_attack_group(&coll, &prim, &atk, 1, life, &this->mWmat);
        if (!group) end();
    }
    void tick() {
        if (ended) return;
        custom_utils::updateLmat(this);
        custom_utils::updateWmat(this);
        custom_utils::collide(&coll);
        age += this->m_delta_time;
        if (age >= life) end();
    }
    void end() {
        if (ended) return;
        ended = true;
        die();
    }
};

int __cdecl attack_sphere(void* player, const float* pos3, float radius, const char* atk, int entry, float life) {
    if (!actor(player) || !pos3 || !atk || !*atk || radius <= 0.0f || life <= 0.0f) return 0;
    char path[128];
    strncpy_s(path, atk, sizeof path - 1);
    const uintptr_t rsrc = (uintptr_t)devil4_sdk::get_stuff_from_files((MtDTI*)rAtckStatDTI, path, 1);
    if (!rsrc) return 0;
    kAttackStatus a;
    if (!custom_utils::read_attack_entry((const void*)rsrc, entry, a)) {
        devil4_sdk::release_resource((cResource*)rsrc);
        return 0;
    }
    const PointShell* made = PointShell::spawn(0x12, pos3, radius, rsrc, a, life);   // unit line 18: shells
    if (!made) {
        devil4_sdk::release_resource((cResource*)rsrc);   // the shell holds the reference only once it exists
        return 0;
    }
    player_shells::adopt(reinterpret_cast<uintptr_t>(made), reinterpret_cast<uintptr_t>(player));
    return 1;
}

// the base's setInertiaMove (__usercall: eax = the player; Dante 0x7BA210, Nero 0x7E8E60)
void __cdecl set_inertia_move(void* player) {
    if (!actor(player)) return;
    const uintptr_t fn = player_types::base(player_types::of(reinterpret_cast<uintptr_t>(player))) == player_types::kNero
        ? 0x007E8E60 : 0x007BA210;
    __asm {
        pushad
        mov eax, player
        call fn
        popad
    }
}

// uPlayer::moveGround 0x7AEA60 (__userpurge: edi = the player, push yaw; retn 4)
void __cdecl move_ground(void* player, float yaw) {
    if (!actor(player)) return;
    float& speed = *reinterpret_cast<float*>(static_cast<char*>(player) + 0x1E1C);
    if (speed < 0.001f) speed = 0.0f;   // SE's moveGround cutoff (DX9's has none)
    const uintptr_t fn = 0x007AEA60;
    __asm {
        pushad
        mov edi, player
        push yaw
        call fn
        popad
    }
}

// uPlayer::setActionLand 0x7AA6A0 (thiscall: ecx = the player, no arguments)
void __cdecl set_action_land(void* player) {
    if (!actor(player)) return;
    reinterpret_cast<void(__fastcall*)(void*, void*)>(0x007AA6A0)(player, nullptr);
}

// the lower motion's speed (uModel layer 0 +0x354, MoveDef's drive_speed) and the coat's (uPlayer::mpCoatMdl +0x20C4)
void __cdecl set_motion_speed(void* player, float speed) {
    if (!actor(player)) return;
    char* p = static_cast<char*>(player);
    *reinterpret_cast<float*>(p + 0x354) = speed;
    if (char* coat = *reinterpret_cast<char**>(p + 0x20C4)) *reinterpret_cast<float*>(coat + 0x354) = speed;
}

// uActor::getNumberFromMotSeq 0x4AAE70: ecx = the motion controller (the body's, +0x28A4), xmm0 / xmm2 = its frame (as
// an int, as the game's callers pass it), stack = {page, bit, count}; returns eax, retn 4
uint32_t __cdecl motion_seq(void* player, int page, int bit, int count) {
    if (!actor(player) || page < 0 || page > 3 || bit < 0 || bit > 31 || count < 1 || count > 32) return 0;
    const uintptr_t ctrl = *reinterpret_cast<const uintptr_t*>(static_cast<char*>(player) + 0x28A4);
    if (!ctrl) return 0;
    const int32_t param[3] = {page, bit, count};
    const int32_t* pp = param;
    const float frame = (float)(int)*reinterpret_cast<const float*>(ctrl + 0x18);
    const uintptr_t fn = 0x004AAE70;
    uint32_t r = 0;
    __asm {
        pushad
        mov ebx, esp
        movss xmm0, frame
        movss xmm2, frame
        mov ecx, ctrl
        push pp
        call fn
        mov esp, ebx
        mov r, eax
        popad
    }
    return r;
}

int __cdecl own_weapon(void* player, int blade_joint, int sheath_joint) {
    if (!actor(player)) return 0;
    return own_object::place_weapon((uintptr_t)player, blade_joint, sheath_joint) ? 1 : 0;
}

void* __cdecl own_weapon_model(void* player, int which) {
    if (!actor(player)) return nullptr;
    return (void*)own_object::weapon_model((uintptr_t)player, which);
}

// ---- version 17 ----
// The form calls take any own object (own_object checks the class and its tag), not only a player with an index: a
// character CharSwitcher has switched out has none (offline only sMediator's player does), and set_form refused him, so
// a Devil Trigger started as he was switched out came back on the human body with the DT body's part mask: his arms
// missing (2026-12-13)
int __cdecl set_form(void* player, int form) {
    return player && own_object::set_form((uintptr_t)player, form) ? 1 : 0;
}
int __cdecl form(void* player) { return player ? own_object::form((uintptr_t)player) : -1; }
int __cdecl has_form(void* player, int form) {
    return player && own_object::has_form((uintptr_t)player, form) ? 1 : 0;
}
void __cdecl set_coat_hidden(void* player, int hidden) {
    if (player) own_object::set_coat_hidden((uintptr_t)player, hidden != 0);
}
void __cdecl set_tint(void* player, const float* rgb) {
    if (player && rgb) own_object::set_tint((uintptr_t)player, rgb);
}
void* __cdecl clone_spawn(void* player, const float* pos3, float yaw) {
    if (index_of(player) < 0) return nullptr;   // a clone of a clone: no
    return (void*)clones::spawn((uintptr_t)player, pos3, yaw);
}
void __cdecl clone_despawn(void* clone) { clones::despawn((uintptr_t)clone); }
void* __cdecl clone_owner(void* unit) { return (void*)clones::owner_of((uintptr_t)unit); }
int __cdecl clone_alive(void* clone) { return clones::alive((uintptr_t)clone) ? 1 : 0; }

struct InputTickCb {
    dmc4_plugin* self;
    void (*fn)(void*, void*);
    void* user;
};
std::deque<InputTickCb> g_input_ticks;
void input_tick_thunk(uintptr_t player, void* user) {
    const auto* callback = static_cast<const InputTickCb*>(user);
    call_plugin(callback->self, "an input tick", [&] { callback->fn((void*)player, callback->user); });
}
int __cdecl add_input_tick(dmc4_plugin* self, void (*fn)(void*, void*), void* user) {
    if (!self || !fn) return 0;
    g_input_ticks.push_back({self, fn, user});
    return clones::add_input_tick(&input_tick_thunk, &g_input_ticks.back()) ? 1 : 0;
}

int __cdecl action_index(void* player, const char* id) {
    return player ? bindings::action_index(player_types::of((uintptr_t)player), id) : -1;
}
int __cdecl action_on(void* player, int index) { return bindings::action_on((uintptr_t)player, index) ? 1 : 0; }
int __cdecl action_trg(void* player, int index) { return bindings::action_trg((uintptr_t)player, index) ? 1 : 0; }

void* __cdecl lockon_current(void* player, float* pos3) {
    if (!actor(player)) return nullptr;
    const uPlayer* typed_player = static_cast<const uPlayer*>(player);
    // cLockonTarget (sdk/uActor.hpp): mpModel +8, mPos +0x10
    const uintptr_t lock_target = reinterpret_cast<uintptr_t>(typed_player->mLockOn.pTarget);
    if (!lock_target) return nullptr;
    if (pos3) std::memcpy(pos3, reinterpret_cast<const void*>(lock_target + 0x10), 12);
    return *reinterpret_cast<void**>(lock_target + 8);
}

float __cdecl hit_points(void* player, float* max) {
    if (!actor(player)) return 0.0f;
    const uPlayer* typed_player = static_cast<const uPlayer*>(player);
    if (max) *max = typed_player->mDamage.mgr.mMaxHitPoint;
    return typed_player->mDamage.mgr.mHitPoint;
}

// an enemy's hit points in its uDamage (the maximum after them), at its kind's offset (EnemyTracker's table); nullptr = not
// an enemy on its line, or a kind without an entry
float* enemy_hit_points(void* unit) {
    constexpr int kEnemyLine = 15;
    constexpr uintptr_t kEnemyId = 0x1410, kHitPoint = 0x18;
    if (!unit || !devil4_sdk::check_exists_in_moveline(unit, kEnemyLine)) return nullptr;
    const uintptr_t enemy = reinterpret_cast<uintptr_t>(unit);
    // a plugin's enemy class carries em000's id but uEmSample's layout: read by the id, the NG ninjas had 0 / 0
    const int offset = enemy_classes::class_of(enemy) >= 0
                           ? static_cast<int>(enemy_classes::kDamageOffset)
                           : EnemyTracker::get_enemy_specific_damage_offset(*reinterpret_cast<const int*>(enemy + kEnemyId));
    return offset ? reinterpret_cast<float*>(enemy + offset + kHitPoint) : nullptr;
}

// version 49: any unit's life: a player's, or an enemy's
float __cdecl unit_hit_points(void* unit, float* max) {
    if (max) *max = 0.0f;
    if (!unit) return -1.0f;
    if (actor(unit)) return hit_points(unit, max);
    const float* points = enemy_hit_points(unit);
    if (!points) return -1.0f;
    if (max) *max = points[1];
    return points[0];
}

// version 64
float __cdecl enemy_drain(void* enemy, float points, float least) {
    float* left = enemy && !actor(enemy) ? enemy_hit_points(enemy) : nullptr;
    if (!left) return -1.0f;
    const bool infinite = HealthSettings::all_invincible || HealthSettings::enemy_invincible;
    if (!infinite && points > 0.0f && *left > least) *left = std::max(*left - points, least);
    return *left;
}

float __cdecl dt_gauge(void* player, float* max) {
    if (!actor(player)) return 0.0f;
    const uPlayer* typed_player = static_cast<const uPlayer*>(player);
    if (max) *max = typed_player->mDevilTrg.max;
    return typed_player->mDevilTrg.now;
}

// sounds: sDevil4Sound::requestSe 0xA47AA0 (stdcall: sSoundN, bank resource, id, owner, position[16 bytes], mode, flag,
// callback) only queues: mode 1 play / 2 stop; flag 1 = follow the owner's position, 2 = follow a model's joint: the
// position slot = {uModel*, joint NUMBER}, and the play (sub_A47E20, 0xA483F0) calls that model's vtable +0x3C
// (uModel::getWorldMatrix 0x9EA870: the joint's matrix by mJointTable, -1 = the model's own) each update. The first
// version put {joint, -1} there and the game read address 0x97 (joint 151) on the first such sound (2026-12-13).
// Callback sSoundN::soundPositionUpdateCb 0x486640 (cSECtrl::request 0x4A6E20 / 0x488FF0); a stop with owner -1 matches
// every owner (0x7B1970)
constexpr uintptr_t kRequestSe = 0x00A47AA0, kSoundPositionCallback = 0x00486640, kSoundInstance = 0x00E559D8;
constexpr uintptr_t kSeSetResource = 0x007B1880;   // cSECtrl::setResource (esi = cSECtrl; push state; retn 4)

void request_se(void* bank, int id, uintptr_t owner, const void* position16, int mode, int flag, uintptr_t callback) {
    const uintptr_t sound_instance = *reinterpret_cast<const uintptr_t*>(kSoundInstance);
    if (!sound_instance || !bank) return;
    using RequestFn = void(__stdcall*)(uintptr_t, void*, int, uintptr_t, const void*, int, int, uintptr_t);
    reinterpret_cast<RequestFn>(kRequestSe)(sound_instance, bank, id, owner, position16, mode, flag, callback);
}

void* player_bank(void* player, int bank) {
    if (!actor(player) || bank < 0 || bank > 2) return nullptr;
    return static_cast<uPlayer*>(player)->mSeCtrl.mpSndReqRsrc[bank];
}

void __cdecl sound(void* player, int bank, int id, void* owner, int joint, const float* pos3) {
    void* bank_resource = player_bank(player, bank);
    if (!bank_resource) return;
    const uintptr_t follow = reinterpret_cast<uintptr_t>(owner ? owner : player);
    if (pos3) {
        const float position[4] = {pos3[0], pos3[1], pos3[2], 0.0f};
        request_se(bank_resource, id, reinterpret_cast<uintptr_t>(player), position, 1, 0, 0);
    } else if (joint >= 0) {   // the owner must be a model (a player, a weapon or effect model): getWorldMatrix on it
        const uint32_t position[4] = {static_cast<uint32_t>(follow), static_cast<uint32_t>(joint), 0, 0};
        request_se(bank_resource, id, follow, position, 1, 2, kSoundPositionCallback);
    } else {
        float position[4] = {};
        std::memcpy(position, reinterpret_cast<const float*>(follow + 0x30), 12);   // uCoord::mPos
        request_se(bank_resource, id, follow, position, 1, 1, kSoundPositionCallback);
    }
}

// version 46: a request of a sound-request file loaded by its path (rSoundRequest::setup 0x9129A0 loads its packages
// with it), kept for the session: a character's sound played where its own bank isn't loaded (boss Dante's Buster slam
// for Nero's Izuna Drop on the NG3 enemies, from a small bank of its own)
constexpr uintptr_t kSoundRequestDti = 0x00EAD7E0;   // rSoundRequest::DTI
struct LoadedSoundFile { char path[128]; void* resource; };
LoadedSoundFile g_sound_files[16] = {};

void* sound_file_bank(const char* path) {
    for (const LoadedSoundFile& file : g_sound_files)
        if (file.resource && _stricmp(file.path, path) == 0) return file.resource;
    char buffer[128];
    strncpy_s(buffer, path, _TRUNCATE);
    void* resource = devil4_sdk::get_stuff_from_files(reinterpret_cast<MtDTI*>(kSoundRequestDti), buffer, 1);
    if (!resource) return nullptr;
    for (LoadedSoundFile& file : g_sound_files) {
        if (file.resource) continue;
        strncpy_s(file.path, path, _TRUNCATE);
        file.resource = resource;   // its reference kept: never unloaded under a queued request
        break;
    }
    return resource;
}

int __cdecl sound_file(const char* path, int id, void* owner, const float* pos3) {
    if (!path || !*path || std::strlen(path) >= sizeof(LoadedSoundFile::path) || id < 0 || !owner) return 0;
    void* bank = sound_file_bank(path);
    if (!bank) return 0;
    if (pos3) {
        const float position[4] = {pos3[0], pos3[1], pos3[2], 0.0f};
        request_se(bank, id, reinterpret_cast<uintptr_t>(owner), position, 1, 0, 0);
    } else {
        float position[4] = {};
        std::memcpy(position, reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(owner) + 0x30), 12);   // uCoord::mPos
        request_se(bank, id, reinterpret_cast<uintptr_t>(owner), position, 1, 1, kSoundPositionCallback);
    }
    return 1;
}

// version 47: the hit coming at a player (a class's slot 83, procBeforeDamageCalc, gets the attacker's collision group)
static_assert(offsetof(cCollisionGroup, mAttackStatus) == 0xA4);   // damageMessage 0x7AD9C7 reads mAttackID at +0xB4
constexpr uintptr_t kGroupManager = 0x98;    // cCollisionGroup::mpCollisionMgr
constexpr uintptr_t kReportActor = 0xD8;     // uCollisionMgr::mpReportActor (sdk/PerfectDodge reads it the same way)

int __cdecl incoming_hit(void* player, void* attacker_group, dmc4_enemy_hit* out) {
    if (!attacker_group || !out) return 0;
    std::memset(out, 0, sizeof *out);
    const auto* group = static_cast<const cCollisionGroup*>(attacker_group);
    const kAttackStatus& status = group->mAttackStatus;
    std::memcpy(out->name, status.mAsName, sizeof out->name);
    out->name[sizeof out->name - 1] = 0;
    out->damage = status.mDamageValue;
    out->attack_level = status.mAttackLv;
    out->attack_level_interrupt = status.mAttackLvI;
    out->attack_level_blown = status.mAttackLvB;
    out->damage_type = status.mDamageType;
    out->damage_type_interrupt = status.mDamageTypeI;
    out->damage_type_blown = status.mDamageTypeB;
    out->blown_angle_type = status.mBlownAngleType;
    const uintptr_t manager = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(attacker_group) + kGroupManager);
    const uintptr_t attacker = manager ? *reinterpret_cast<const uintptr_t*>(manager + kReportActor) : 0;
    out->attacker = reinterpret_cast<void*>(attacker);
    if (attacker && player) {
        const float* from = reinterpret_cast<const float*>(attacker + 0x30);   // uCoord::mPos
        const float* to = reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(player) + 0x30);
        const float across_x = to[0] - from[0], across_z = to[2] - from[2];
        const float length = std::sqrt(across_x * across_x + across_z * across_z);
        if (length > 1e-3f) {
            out->knock_direction[0] = across_x / length;
            out->knock_direction[2] = across_z / length;
        }
    }
    return 1;
}
// version 55: the actor behind it (a shell's owner)
void* __cdecl attack_owner(void* attacker, const float* near_pos3) {
    return reinterpret_cast<void*>(shell_owner::of(reinterpret_cast<uintptr_t>(attacker), near_pos3));
}

// version 56: a coded move catches a Grim Grip
int __cdecl grip_snatch(void* player, void* grip) {
    if (!actor(player)) return 0;
    if (grip) {
        const MtDTI* grip_class = static_cast<const MtDTI*>(devil4_sdk::get_DTI(grip));
        while (grip_class && !(grip_class->m_name && std::strcmp(grip_class->m_name, "uStageSetSnatch") == 0))
            grip_class = grip_class->mp_parent;
        if (!grip_class) return 0;
    }
    return grip_lockon::snatch(reinterpret_cast<uintptr_t>(player), reinterpret_cast<uintptr_t>(grip)) ? 1 : 0;
}

// version 61: a class's own taunt, as uPlayer::setProvoke 0x7AE9F0 and moveActProvoke (0x82700D-0x8270D0) treat theirs.
// +0x1F34 = the taunt's frames, +0x1F38 = it counts for style: an enemy within 7 m (0x8042C0) and no taunt of the last
// 10 s still in sStylishCount's list of 30 (state, kind, time from +0x24; state 2 kind 1). A tick pays addComboGauge
// (0x7AF560: esi the player, edi the kind; floats list time, style, DT; int 1) with pl_param's +0x138 / +0xA0; the taunt
// complete (its script's free0 = the size 1-8) pays +0xA0 / +0x1CC + 4 x size
namespace own_taunt {
constexpr uintptr_t kParams = 0x1E9C, kTimer = 0x1F34, kCounts = 0x1F38;
constexpr uintptr_t kStylishInstance = 0xE558CC;
constexpr uint32_t kKindTaunt = 1;

bool enemy_near() {
    using Fn = uintptr_t(__stdcall*)(int);
    return reinterpret_cast<Fn>(0x8042C0)(0) != 0;
}
bool repeated() {
    const uintptr_t stylish = *reinterpret_cast<const uintptr_t*>(kStylishInstance);
    if (!stylish) return false;
    for (int entry = 0; entry < 30; ++entry) {
        const uint32_t* recent = reinterpret_cast<const uint32_t*>(stylish + 0x24 + 0xC * entry);
        if (recent[0] == 2 && recent[1] == kKindTaunt) return true;
    }
    return false;
}
void pay(uintptr_t player, float list_time, float style, float devil_trigger) {
    uintptr_t add_combo_gauge = 0x7AF560;
    __asm {
        pushad
        push 1
        push devil_trigger
        push style
        push list_time
        mov edi, 1
        mov esi, player
        mov eax, add_combo_gauge
        call eax
        popad
    }
}
} // namespace own_taunt

int __cdecl taunt(void* unit, int part) {
    using namespace own_taunt;
    if (!actor(unit) || part < DMC4_TAUNT_TICK || part > 8) return 0;
    const uintptr_t player = reinterpret_cast<uintptr_t>(unit);
    uint8_t& counts = *reinterpret_cast<uint8_t*>(player + kCounts);
    if (part == DMC4_TAUNT_START) {
        *reinterpret_cast<float*>(player + kTimer) = 0.0f;
        counts = enemy_near() && !repeated() ? 1 : 0;
        provoke::taunted(player);
        return counts;
    }
    if (counts != 1) return 0;
    if (!enemy_near()) {
        counts = 0;
        return 0;
    }
    const uintptr_t params = *reinterpret_cast<const uintptr_t*>(player + kParams);
    if (!params) return 0;
    const auto param = [params](uintptr_t offset) { return *reinterpret_cast<const float*>(params + offset); };
    if (part == DMC4_TAUNT_TICK) {
        float& timer = *reinterpret_cast<float*>(player + kTimer);
        const int before = static_cast<int>(timer);
        timer += *reinterpret_cast<const float*>(player + 0x10);
        if (static_cast<int>(timer) > before) pay(player, param(0x138), param(0xA0), 0.0f);
    } else {
        pay(player, param(0x138), param(0xA0 + 4 * part), param(0x1CC + 4 * part));
    }
    return 1;
}

void __cdecl sound_stop(void* player, int bank, int id) {
    const float position[4] = {};
    request_se(player_bank(player, bank), id, static_cast<uintptr_t>(-1), position, 2, 0, 0);
}

void __cdecl sound_work(void* player, int work, int value) {
    if (!actor(player) || work < 0 || work >= 64) return;
    static_cast<uPlayer*>(player)->mSeCtrl.mSndIfWork[work] = value;
}

void __cdecl sound_set(void* player, int state) {
    if (!actor(player) || state < 0 || state > 1) return;
    void* sound_control = &static_cast<uPlayer*>(player)->mSeCtrl;
    __asm {
        push esi
        mov esi, sound_control
        push state
        mov eax, kSeSetResource
        call eax
        pop esi
    }
}

// a character's hit slot filter and the plugin that set it (only that plugin may replace or remove it)
struct HitFilter {
    dmc4_plugin* self = nullptr;
    int (*filter)(void*, int) = nullptr;
};
std::deque<HitFilter> g_hit_filters;
int hit_filter_thunk(void* player, int slot, void* user) {
    const auto* entry = static_cast<const HitFilter*>(user);
    int allowed = 1;   // a stopped plugin's filter allows every slot (the game's own rule)
    call_plugin(entry->self, "a hit slot filter", [&] { allowed = entry->filter(player, slot); });
    return allowed;
}
std::vector<std::pair<int, HitFilter*>> g_hit_filter_of;   // character -> its entry

int __cdecl hit_slot_filter(dmc4_plugin* self, int character, int (*filter)(void*, int)) {
    if (!self || character < 0 || !player_classes::base_slot(character, 0)) {
        plugin_log(self, DMC4_LOG_ERROR, "hit_slot_filter: character " + std::to_string(character) + " isn't a registered class");
        return 0;
    }
    for (auto& [owner_character, entry] : g_hit_filter_of) {
        if (owner_character != character) continue;
        if (entry->self != self) {
            plugin_log(self, DMC4_LOG_ERROR, "hit_slot_filter: another plugin set character " + std::to_string(character) + "'s filter");
            return 0;
        }
        entry->filter = filter;
        hit_slots::set_filter(character, filter ? &hit_filter_thunk : nullptr, entry);
        return 1;
    }
    if (!hit_slots::install()) {
        plugin_log(self, DMC4_LOG_ERROR, "hit_slot_filter: the hook isn't in");
        return 0;
    }
    g_hit_filters.push_back({self, filter});
    g_hit_filter_of.push_back({character, &g_hit_filters.back()});
    hit_slots::set_filter(character, filter ? &hit_filter_thunk : nullptr, &g_hit_filters.back());
    return 1;
}

int __cdecl foot_ik_sole(dmc4_plugin* self, int character, float sole) {
    if (!self || character < 0 || !player_classes::base_slot(character, 0)) {
        plugin_log(self, DMC4_LOG_ERROR, "foot_ik: character " + std::to_string(character) + " isn't a registered class");
        return 0;
    }
    if (!foot_ik::install()) {
        plugin_log(self, DMC4_LOG_ERROR, "foot_ik: the hook isn't in");
        return 0;
    }
    foot_ik::set_sole(character, sole);
    return 1;
}

// ---- version 24: sdk/PlayerCalls ----
void __cdecl renda_set(void* player, int level, float min_time, float max_low, float max_mid, float max_high) {
    if (actor(player)) player_calls::renda_set((uintptr_t)player, level, min_time, max_low, max_mid, max_high);
}
int __cdecl renda_check(void* player) { return actor(player) && player_calls::renda_check((uintptr_t)player) ? 1 : 0; }
void __cdecl clear_motion_attr(void* player, uint32_t bits) {
    if (actor(player)) player_calls::clear_motion_attr((uintptr_t)player, bits);
}
int __cdecl stinger_wall(void* player) { return actor(player) && player_calls::stinger_wall((uintptr_t)player) ? 1 : 0; }
int __cdecl stinger_jump(void* player, float speed_xz, float speed_y, float add_y) {
    return actor(player) && player_calls::stinger_jump((uintptr_t)player, speed_xz, speed_y, add_y) ? 1 : 0;
}
void __cdecl devil_stats(void* player, int devil) {
    if (actor(player) && player_types::dante_role((uintptr_t)player)) player_calls::devil_stats((uintptr_t)player, devil != 0);
}
void __cdecl set_damage_scale(void* player, float scale) {
    if (actor(player)) player_calls::set_damage_scale((uintptr_t)player, scale);
}
int __cdecl defend_entry(void* player, int index) {
    return actor(player) && player_calls::defend_entry((uintptr_t)player, index) ? 1 : 0;
}
// getLockOnTarget (vtable slot 170, thiscall (bool, bool, uActor*), retn 0Ch): a cLockOnTarget, +0x8 the unit, +0x10 the
// lock-on point, +0x24 mPlLength (its distance to the player)
void* __cdecl lockon_pick(void* player, int lock, int soft, float* pos3, float* distance) {
    if (!actor(player)) return nullptr;
    constexpr uintptr_t kLockUnit = 0x8, kLockPoint = 0x10, kLockLength = 0x24;
    using Fn = uintptr_t(__fastcall*)(void*, void*, int, int, int);
    const uintptr_t target = reinterpret_cast<Fn>((*reinterpret_cast<uintptr_t**>(player))[170])(player, nullptr, lock ? 1 : 0,
                                                                                                 soft ? 1 : 0, 0);
    void* unit = target ? *reinterpret_cast<void**>(target + kLockUnit) : nullptr;
    if (!unit) return nullptr;
    if (pos3) std::memcpy(pos3, reinterpret_cast<const void*>(target + kLockPoint), 12);
    if (distance) *distance = *reinterpret_cast<const float*>(target + kLockLength);
    return unit;
}

int __cdecl set_command_hold(dmc4_plugin* self, int character, int command, int frames) {
    if (!self || character < 0 || character >= player_types::count()) return 0;
    if (!command_overrides::set_hold(character, command, frames)) {
        plugin_log(self, DMC4_LOG_ERROR, "set_command_hold: command " + std::to_string(command) + " has no charge step");
        return 0;
    }
    return 1;
}

void __cdecl sound_floor_weapon(void* player) {
    if (!actor(player) || !static_cast<uPlayer*>(player)->mSeCtrl.mpAttrWpRsrc) return;
    constexpr uintptr_t kGetMaterialFlag = 0x007BEB20;   // uPlayerDante::getMtrlFlg (stdcall player; retn 4)
    reinterpret_cast<int(__stdcall*)(void*)>(kGetMaterialFlag)(player);
}

// version 26: perfect dodges, the dodge sensor, slow time
struct DodgeCb {
    dmc4_plugin* self;
    void (*fn)(void*, void*, void*);
    void* user;
};
std::deque<DodgeCb> g_dodge_callbacks;
void dodge_thunk(uintptr_t player, uintptr_t attacker, void* user) {
    const auto* callback = static_cast<const DodgeCb*>(user);
    call_plugin(callback->self, "a perfect dodge", [&] { callback->fn((void*)player, (void*)attacker, callback->user); });
}
int __cdecl on_perfect_dodge(dmc4_plugin* self, void (*fn)(void*, void*, void*), void* user) {
    if (!self || !fn) return 0;
    g_dodge_callbacks.push_back({self, fn, user});
    if (!perfect_dodge::add_listener(&dodge_thunk, &g_dodge_callbacks.back())) {
        g_dodge_callbacks.pop_back();
        plugin_log(self, DMC4_LOG_ERROR, "on_perfect_dodge: the hook isn't in");
        return 0;
    }
    return (int)g_dodge_callbacks.size();
}
int __cdecl dodge_sensor(void* player) {
    return actor(player) && perfect_dodge::spawn_sensor((uintptr_t)player) ? 1 : 0;
}
int __cdecl start_slow_time(void* player) { return actor(player) && slow_time::start((uintptr_t)player) ? 1 : 0; }
// version 48: the freeze alone
int __cdecl start_slow_freeze(void* player) { return actor(player) && slow_time::start_freeze((uintptr_t)player) ? 1 : 0; }

// version 27: player 1's pick, rollback ranges
const char* __cdecl player1_pick() { return character_select::player1(); }
int __cdecl rollback_range(dmc4_plugin* self, const char* name, void* data, uint32_t bytes) {
    if (!self || !data || !bytes) return 0;
    const int id = rollback::add_range(name ? name : "plugin", data, bytes);
    if (id <= 0) plugin_log(self, DMC4_LOG_ERROR, "rollback_range: not registered");
    return id;
}

// version 28: the follow camera
struct CameraFocusCb {
    dmc4_plugin* self;
    int (*fn)(void*, float*, int, void*);
    void* user;
};
std::deque<CameraFocusCb> g_camera_focus_callbacks;
int camera_focus_thunk(uintptr_t player, camera_focus::Point* out, int max, void* user) {
    const auto* callback = static_cast<const CameraFocusCb*>(user);
    static_assert(sizeof(camera_focus::Point) == 4 * sizeof(float), "points as 4 floats");
    int written = 0;
    call_plugin(callback->self, "the camera focus", [&] {
        written = callback->fn((void*)player, reinterpret_cast<float*>(out), max, callback->user);
    });
    return written < 0 ? 0 : (written > max ? max : written);
}
int __cdecl camera_focus_add(dmc4_plugin* self, int (*fn)(void*, float*, int, void*), void* user) {
    if (!self || !fn) return 0;
    g_camera_focus_callbacks.push_back({self, fn, user});
    if (!camera_focus::add_provider(&camera_focus_thunk, &g_camera_focus_callbacks.back())) {
        g_camera_focus_callbacks.pop_back();
        plugin_log(self, DMC4_LOG_ERROR, "camera_focus: the hook isn't in");
        return 0;
    }
    return (int)g_camera_focus_callbacks.size();
}

// version 71
int __cdecl is_opponent(void* player, void* unit) { return player_info::is_opponent((uintptr_t)player, (uintptr_t)unit) ? 1 : 0; }
// version 72
int __cdecl hold_opponent(void* victim, void* holder, int within, const float* pos3, float yaw) {
    return actor(victim) && actor(holder) && coop_pvp::hold((uintptr_t)victim, (uintptr_t)holder, within, pos3, yaw) ? 1 : 0;
}
void __cdecl held_motion(void* victim, int motion, float interp, float start, float speed) {
    if (actor(victim)) coop_pvp::held_motion((uintptr_t)victim, motion, interp, start, speed);
}
void __cdecl hold_release(void* victim, int thrown, float yaw) {
    if (actor(victim)) coop_pvp::hold_release((uintptr_t)victim, thrown != 0, yaw);
}
int __cdecl view_camera(void* player, float view[16], float proj[16]) {
    const uintptr_t owner = clones::owner_of((uintptr_t)player);
    const int index = player_info::index_of(owner ? owner : (uintptr_t)player);
    const sCamera* cameras = *reinterpret_cast<const sCamera* const*>(0x00E552D4);   // sCamera::mpInstance
    if (index < 0 || !cameras || !cameras->viewports[index].mpCamera) return 0;      // (player i's view is viewport i)
    if (view) std::memcpy(view, &cameras->viewports[index].mViewMat, 16 * sizeof(float));
    if (proj) std::memcpy(proj, &cameras->viewports[index].mProjMat, 16 * sizeof(float));
    return 1;
}

const dmc4_players_api g_players = {
    sizeof(dmc4_players_api),
    count,
    get,
    index_of,
    has_keyboard,
    keyboard_player,
    view_rect,
    current,
    run_as,
    character_count,
    character_name,
    find_character,
    character_of,
    character_base,
    register_class,
    base_slot,
    class_fields,
    set_player1,
    set_motion,
    set_action_footwork,
    player_slot,
    add_move_row,
    set_action,
    lockon_target,
    target_angle,
    calc_speed_xz,
    set_action_fall,
    is_land,
    request_motion_attr,
    row_command,
    line_cast,
    add_move,
    set_action_atck,
    attack_sphere,
    set_inertia_move,
    move_ground,
    set_action_land,
    set_motion_speed,
    motion_seq,
    own_weapon,
    own_weapon_model,
    set_form,
    form,
    has_form,
    set_coat_hidden,
    set_tint,
    clone_spawn,
    clone_despawn,
    clone_owner,
    clone_alive,
    add_input_tick,
    action_index,
    action_on,
    action_trg,
    lockon_current,
    hit_points,
    dt_gauge,
    sound,
    sound_stop,
    sound_work,
    sound_set,
    sound_floor_weapon,
    hit_slot_filter,
    renda_set,
    renda_check,
    clear_motion_attr,
    stinger_wall,
    stinger_jump,
    devil_stats,
    set_damage_scale,
    lockon_pick,
    set_command_hold,
    on_perfect_dodge,
    dodge_sensor,
    start_slow_time,
    player1_pick,
    rollback_range,
    camera_focus_add,
    line_cast_surface,
    motion_set_add,
    motion_set_word,
    afterimage,
    allow_grips,
    no_push_for,
    attack_hit,
    afterimage_tinted,
    joint_world,
    set_invincible,
    body_tilt,
    camera_hold,
    camera_shake,
    pad_vibration,
    aim_pitch,
    aim_view,
    sound_file,
    incoming_hit,
    start_slow_freeze,
    unit_hit_points,
    defend_entry,
    aim_view_plain,
    afterimage_shaped,
    attack_owner,
    grip_snatch,
    taunt,
    foot_ik_sole,
    enemy_drain,
    is_opponent,
    view_camera,
    hold_opponent,
    held_motion,
    hold_release,
    camera_hold_centre,
};

} // namespace

const dmc4_players_api* players_api() { return &g_players; }

std::string character_file(int character) {
    for (const PluginClass& pc : g_classes)
        if (pc.character == character && character >= 0) return plugin_file(pc.self);
    return "";
}
bool is_actor(void* unit) { return actor(unit); }

} // namespace plugins
