#include "PlayerWeapons.hpp"
#include "PlayerTypes.hpp"
#include "Players.hpp"
#include "OwnObject.hpp"
#include <spdlog/spdlog.h>
#include <cstring>
#include <deque>
#include <string>

namespace player_weapons {
namespace {

constexpr uintptr_t kWeaponCtor = 0x831B50;     // uPlWeapon::uPlWeapon (usercall: this in eax)
constexpr uintptr_t kWeaponVtbl = 0xBE97B0;     // 87 slots
constexpr int kSlots = 87;
constexpr uintptr_t kWeaponDti = 0xE5ABB0;      // uPlWeapon::DTI
constexpr uintptr_t kDtiCtor = 0x8B69B0;        // usercall eax = name, edi = parent, esi = node; push size, flags; retn 8
constexpr uintptr_t kDtiRoot = 0xE13FF4;
// UnitAllocator (MtAllocator*: vfunc +0x14 alloc(size, align)), as the game's cWeaponCtrl::setup<T> 0x7EA8A5; the
// weapons' deleting destructor frees there. 0xE14344 (AreaAllocator, a 1 MB heap) was used until 2026-12-13: every
// weapon leaked from it, and after two Bloody Palace stages the area heap was full (no weapons, no enemies).
constexpr uintptr_t kUnitAllocator = 0xE1434C;
constexpr uintptr_t kSetEnable = 0x831D00;      // uPlWeapon::setEnable (thiscall, bool; retn 4)
constexpr uint32_t kWeaponSize = 0x13A0;
constexpr uint32_t kTail = 0x13A0, kFields = 0x13B0;
constexpr uint32_t kTag = 'PWPN';
constexpr uintptr_t kCtrl = 0x1D88;             // uPlayer::cWeaponCtrl
constexpr uintptr_t kSlotsOff = kCtrl + 0x08;   // mpWeapon[7]
constexpr uintptr_t kShortList = 0x1DAC, kLongList = 0x1DB0, kShortId = 0x1DB4, kLongId = 0x1DB8, kChangeEnable = 0x1DC8;
constexpr uintptr_t kId = 0x1370, kParent = 0x1378, kPose = 0x137D;

enum : int { SLOT_DTOR = 0, SLOT_GET_DTI = 4, SLOT_SETUP = 5, SLOT_DRAW = 9, SLOT_UPDATE_MATERIAL = 29, SLOT_UPDATE = 77,
             SLOT_UPDATE_MATRIX = 79, SLOT_SET_ENABLE = 83 };

struct DtiNode {                                // MtDTI as plain data (sdk/RoomClasses)
    void* vtable;
    const char* name;
    DtiNode* next;
    DtiNode* child;
    DtiNode* parent;
    DtiNode* link;
    uint32_t size_flags;
    uint32_t id;
};
static_assert(sizeof(DtiNode) == 0x20);

struct Entry {
    Class c;
    std::string name;
    void* vtable[kSlots] = {};
    DtiNode node = {};
    DtiNode* dti = nullptr;   // what getDTI answers: `node`, or uPlWeapon's own when the name was taken
    bool dti_made = false;
};
std::deque<Entry> g_classes;                    // a deque: vtables, nodes and names stay put

template <typename T> T& at(uintptr_t p, uintptr_t off) { return *reinterpret_cast<T*>(p + off); }

int class_of(uintptr_t w) {
    if (!w || at<uint32_t>(w, kTail) != kTag) return -1;
    const void* vt = at<void*>(w, 0);
    for (size_t i = 0; i < g_classes.size(); ++i)
        if (vt == g_classes[i].vtable) return (int)i;
    return -1;
}

void* base_slot(int slot) { return reinterpret_cast<void* const*>(kWeaponVtbl)[slot]; }

// ---- the held weapons across rooms ----
// SE keeps them in the save (uPlayerVergil::setupShortWeaponChange -> setSaveDataShortWeapon); the game's save slots are
// the role's (Dante's ids 0-9: player slots 81 / 82 are stubbed for own objects), so the hook keeps them for the session,
// per player index (co-op's 1-4) and character. Recorded while the weapons update; a player set up again (a room change,
// a retry) is pending until its first weapon update with a known index, which asks for them through the game's own
// switch (mShortId / mLongId + mIsChangeEnable, as change_short). Not kept past a game restart.
struct Held {
    int character = -1;
    int32_t short_id = -1, long_id = -1;
};
Held g_held[4];
uintptr_t g_pending[8] = {};   // players set up since, whose weapons are still to be asked for
int g_pending_next = 0;

bool listed(const int32_t* list, int32_t id) {
    for (int i = 0; list && i < 16 && list[i] != -1; ++i)
        if (list[i] == id) return true;
    return false;
}

void keep_held(uintptr_t pl) {
    const int i = player_info::index_of(pl);
    if (i < 0 || i >= 4) return;   // not registered yet (still setting up): wait
    const int ch = player_types::of(pl);
    Held& h = g_held[i];
    for (uintptr_t& p : g_pending) {
        if (p != pl) continue;
        p = 0;
        if (h.character != ch) break;
        bool change = false;
        if (h.short_id >= 0 && h.short_id != at<int32_t>(pl, kShortId) && listed(at<const int32_t*>(pl, kShortList), h.short_id)) {
            at<int32_t>(pl, kShortId) = h.short_id;
            change = true;
        }
        if (h.long_id >= 0 && h.long_id != at<int32_t>(pl, kLongId) && listed(at<const int32_t*>(pl, kLongList), h.long_id)) {
            at<int32_t>(pl, kLongId) = h.long_id;
            change = true;
        }
        if (change) {
            at<uint8_t>(pl, kChangeEnable) = 1;   // cWeaponCtrl::update switches on its next run
            spdlog::info("PlayerWeapons: player {} holds {} / {} again", i + 1, h.short_id, h.long_id);
        }
        break;
    }
    h.character = ch;
    h.short_id = at<int32_t>(pl, kShortId);
    h.long_id = at<int32_t>(pl, kLongId);
}

DtiNode* find_dti(DtiNode* n, const char* name) {   // as MtDTI::getType 0x8B6AE0: depth first, names only
    for (DtiNode* c = n ? n->child : nullptr; c; c = c->next) {
        if (c->name && std::strcmp(c->name, name) == 0) return c;
        if (DtiNode* r = find_dti(c, name)) return r;
    }
    return nullptr;
}

void construct_dti(DtiNode* node, const char* name, DtiNode* parent, uint32_t class_size) {
    const uintptr_t fn = kDtiCtor;
    __asm {
        push esi
        push edi
        push 0              // flags (+0x1B): not abstract
        push class_size
        mov eax, name
        mov edi, parent
        mov esi, node
        call fn             // retn 8
        pop edi
        pop esi
    }
}

void ensure_dti(Entry& e) {
    if (e.dti_made) return;
    e.dti_made = true;
    if (find_dti(reinterpret_cast<DtiNode*>(kDtiRoot), e.name.c_str())) {
        spdlog::warn("PlayerWeapons: the game already has a class {}; {}'s weapons report uPlWeapon's DTI", e.name, e.name);
        e.dti = reinterpret_cast<DtiNode*>(kWeaponDti);   // the node itself: identity and isKindOf checks hold
        return;
    }
    construct_dti(&e.node, e.name.c_str(), reinterpret_cast<DtiNode*>(kWeaponDti),
                  kFields + ((e.c.fields_size + 15u) & ~15u));
    e.dti = &e.node;
}

// ---- the slots (thiscall as __fastcall: ecx = the weapon, edx unused) ----
using FnDtor = void*(__thiscall*)(void*, unsigned);
using FnEnable = char(__thiscall*)(void*, char);

void* __fastcall s_dtor(uintptr_t self, void*, unsigned flags) {
    const int k = class_of(self);
    if (k >= 0) {
        const Entry& e = g_classes[k];
        if (e.c.destroy) e.c.destroy(self, reinterpret_cast<void*>(self + kFields), at<uintptr_t>(self, kParent), e.c.user);
        at<uint32_t>(self, kTail) = 0;
    }
    return reinterpret_cast<FnDtor>(base_slot(SLOT_DTOR))(reinterpret_cast<void*>(self), flags);
}
void* __fastcall s_get_dti(uintptr_t self, void*) {
    const int k = class_of(self);
    return k >= 0 && g_classes[k].dti ? static_cast<void*>(g_classes[k].dti) : reinterpret_cast<void*>(kWeaponDti);
}
void __fastcall s_setup(uintptr_t self, void*) {
    const int k = class_of(self);
    if (k < 0) return;
    const Entry& e = g_classes[k];
    if (e.c.setup) e.c.setup(self, reinterpret_cast<void*>(self + kFields), at<uintptr_t>(self, kParent), e.c.user);
}
void __fastcall s_draw(uintptr_t, void*, void*) {}             // no model of its own (cWeaponCtrl::draw)
void __fastcall s_nothing(uintptr_t, void*) {}                 // updateMaterial / updateMatrix: no model
void __fastcall s_update(uintptr_t self, void*) {
    const int k = class_of(self);
    if (k < 0) return;
    keep_held(at<uintptr_t>(self, kParent));
    const Entry& e = g_classes[k];
    if (e.c.update) e.c.update(self, reinterpret_cast<void*>(self + kFields), at<uintptr_t>(self, kParent), e.c.user);
}
char __fastcall s_set_enable(uintptr_t self, void*, char on) {
    const char r = reinterpret_cast<FnEnable>(base_slot(SLOT_SET_ENABLE))(reinterpret_cast<void*>(self), on);
    const int k = class_of(self);
    if (k >= 0) {
        const Entry& e = g_classes[k];
        if (e.c.enable) e.c.enable(self, reinterpret_cast<void*>(self + kFields), at<uintptr_t>(self, kParent), on ? 1 : 0, e.c.user);
    }
    return r;
}

void* alloc_unit(uint32_t size) {
    const uintptr_t a = *reinterpret_cast<const uintptr_t*>(kUnitAllocator);
    if (!a) return nullptr;
    using FnAlloc = void*(__thiscall*)(uintptr_t, uint32_t, uint32_t);
    return reinterpret_cast<FnAlloc>((*reinterpret_cast<void***>(a))[5])(a, size, 16);
}

void construct_weapon(void* mem) {
    const uintptr_t fn = kWeaponCtor;
    __asm {
        mov eax, mem
        call fn
    }
}

} // namespace

int register_class(const Class& c) {
    const std::string name = c.name ? c.name : "";
    if (name.empty() || find_class(name.c_str()) >= 0) {
        spdlog::warn("PlayerWeapons: weapon class '{}' refused (no name, or taken)", name);
        return -1;
    }
    g_classes.emplace_back();
    Entry& e = g_classes.back();
    e.c = c;
    e.name = name;
    e.c.name = e.name.c_str();
    std::memcpy(e.vtable, reinterpret_cast<const void*>(kWeaponVtbl), sizeof e.vtable);
    e.vtable[SLOT_DTOR] = reinterpret_cast<void*>(&s_dtor);
    e.vtable[SLOT_GET_DTI] = reinterpret_cast<void*>(&s_get_dti);
    e.vtable[SLOT_SETUP] = reinterpret_cast<void*>(&s_setup);
    e.vtable[SLOT_DRAW] = reinterpret_cast<void*>(&s_draw);
    e.vtable[SLOT_UPDATE_MATERIAL] = reinterpret_cast<void*>(&s_nothing);
    e.vtable[SLOT_UPDATE] = reinterpret_cast<void*>(&s_update);
    e.vtable[SLOT_UPDATE_MATRIX] = reinterpret_cast<void*>(&s_nothing);
    e.vtable[SLOT_SET_ENABLE] = reinterpret_cast<void*>(&s_set_enable);
    spdlog::info("PlayerWeapons: weapon class {} ({} bytes of fields)", e.name, c.fields_size);
    return (int)g_classes.size() - 1;
}

int find_class(const char* name) {
    if (!name) return -1;
    for (size_t i = 0; i < g_classes.size(); ++i)
        if (g_classes[i].name == name) return (int)i;
    return -1;
}

uintptr_t create(uintptr_t pl, int cls, int id, bool pose) {
    if (!pl || cls < 0 || cls >= (int)g_classes.size()) return 0;
    Entry& e = g_classes[cls];
    ensure_dti(e);
    uintptr_t* slots = reinterpret_cast<uintptr_t*>(pl + kSlotsOff);
    int free_slot = -1;
    for (int i = 0; i < 7; ++i)
        if (!slots[i]) { free_slot = i; break; }
    if (free_slot < 0) {
        spdlog::warn("PlayerWeapons: player {:x} has no free weapon slot for {} (id {})", pl, e.name, id);
        return 0;
    }
    const uint32_t size = kFields + ((e.c.fields_size + 15u) & ~15u);
    void* mem = alloc_unit(size);
    if (!mem) {
        spdlog::warn("PlayerWeapons: no memory for {} (id {}, {} bytes) on player {:x}", e.name, id, size, pl);
        return 0;
    }
    construct_weapon(mem);
    const uintptr_t w = reinterpret_cast<uintptr_t>(mem);
    std::memset(reinterpret_cast<void*>(w + kTail), 0, size - kTail);
    at<void*>(w, 0) = e.vtable;
    at<uint32_t>(w, kTail) = kTag;
    at<int32_t>(w, kTail + 4) = cls;
    at<int32_t>(w, kId) = id;
    at<uint8_t>(w, kPose) = pose ? 1 : 0;
    at<uintptr_t>(w, kParent) = pl;              // the game's setup<T>: the ctrl's mpParent
    slots[free_slot] = w;
    s_setup(w, nullptr);                         // slot 5
    return w;
}

bool is_plugin_weapon(uintptr_t w) { return class_of(w) >= 0; }

void* fields(uintptr_t w) { return class_of(w) >= 0 ? reinterpret_cast<void*>(w + kFields) : nullptr; }

uintptr_t of(uintptr_t pl, int id) {
    if (!pl) return 0;
    const uintptr_t* slots = reinterpret_cast<const uintptr_t*>(pl + kSlotsOff);
    for (int i = 0; i < 7; ++i)
        if (slots[i] && at<int32_t>(slots[i], kId) == id) return slots[i];
    return 0;
}

int id_of(uintptr_t w) { return w ? at<int32_t>(w, kId) : -1; }

void restore_held(uintptr_t pl) {
    // a clone isn't one of the four players (it gets its owner's weapon from its plugin): left in the list, its entry
    // would stay for good and could push out a real player's
    if (!pl || own_object::clone_owner(pl)) return;
    for (const uintptr_t p : g_pending)
        if (p == pl) return;
    g_pending[g_pending_next] = pl;
    g_pending_next = (g_pending_next + 1) % 8;
}

int change_short(uintptr_t pl, int step) {
    if (!pl || !step) return 0;
    const int32_t* list = at<const int32_t*>(pl, kShortList);
    if (!list || list[0] == -1) return 0;
    int n = 0;
    while (n < 16 && list[n] != -1) ++n;
    const int32_t cur = at<int32_t>(pl, kShortId);
    int i = 0;
    while (i < n && list[i] != cur) ++i;
    if (i >= n) i = 0;
    const int next = ((i + (step > 0 ? 1 : -1)) % n + n) % n;
    if (list[next] == cur) return 0;
    at<int32_t>(pl, kShortId) = list[next];
    at<uint8_t>(pl, kChangeEnable) = 1;
    return 1;
}

} // namespace player_weapons
