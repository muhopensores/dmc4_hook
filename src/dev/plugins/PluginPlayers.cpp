#include "PluginPlayers.hpp"
#include "PluginHost.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../../sdk/Devil4.hpp"
#include "../../sdk/Players.hpp"
#include "../../sdk/PlayerClasses.hpp"
#include "../../sdk/PlayerTypes.hpp"
#include "../coop/CoopContext.hpp"
#include <algorithm>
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
    void (*create)(void*, void*, void*) = nullptr;
    void (*destroy)(void*, void*, void*) = nullptr;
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

int __cdecl character_count() { return player_types::count(); }
const char* __cdecl character_name(int character) { return player_types::name(character); }
int __cdecl find_character(const char* name) { return player_types::find(name); }
int __cdecl character_of(void* player) { return player_types::of(reinterpret_cast<uintptr_t>(player)); }
int __cdecl character_base(int character) { return player_types::base(character); }

int __cdecl register_class(dmc4_plugin* self, const dmc4_player_class* in) {
    if (!self || !in) return -1;
    dmc4_player_class d = {};   // an older plugin's smaller struct: the rest stays zero
    std::memcpy(&d, in, std::min<size_t>(in->size ? in->size : sizeof d, sizeof d));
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
    cd.user = &pc;
    cd.flags = d.flags & DMC4_CLASS_OWN_MOVES;
    std::string why;
    const int n = player_classes::add(cd, &why);
    if (n < 0) {
        g_classes.pop_back();
        plugin_log(self, DMC4_LOG_ERROR, "player class " + label + " not registered: " + why);
        return -1;
    }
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
    if (index_of(player) < 0 || motion < 0 || motion > 0xFFFE) {
        return;
    }
    devil4_sdk::indexed_anim_call((uint32_t)motion, (uPlayer_old*)player, attr, speed, start, interp);
}

// uPlayer::setActionFootwork 0x7AA2C0 (__userpurge: this@esi, float interp, char set_motion; callee pops)
void __cdecl set_action_footwork(void* player, float interp, int set_motion)
{
    if (index_of(player) < 0) {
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
};

} // namespace

const dmc4_players_api* players_api() { return &g_players; }

} // namespace plugins
