#include "PlayerClasses.hpp"
#include "Cockpits.hpp"
#include "OwnObject.hpp"
#include "HitSlots.hpp"
#include "CharacterFiles.hpp"
#include "MoveRegistry.hpp"
#include "PlayerTypes.hpp"
#include "FrameHooks.hpp"
#include <algorithm>
#include <set>
#include "../utility/FunctionHook.hpp"
#include <Windows.h>
#include <spdlog/spdlog.h>
#include <cstring>
#include <deque>
#include <memory>
#include <vector>

namespace player_classes {
namespace {

// The two classes a class can copy (Vibed/RE/character_assumptions.md A3 / A8): vtable, its slot count, the object's
// size, the constructor and where it takes `this` (Dante: eax, as uPlayerDante::newInstance 0x7B2130 jumps in; Nero:
// esi, as 0x7E1A70 calls it). Indexed by player_types::kNero / kDante.
struct BaseInfo {
    uintptr_t vtable;
    int slots;
    uint32_t size;
    uintptr_t ctor;
    bool this_in_esi;
    uintptr_t actions;   // its character action table (+0x1560, set by its constructor: actions 35+, 8 bytes each)
    int action_count;    // the actions its moveActionLower (slot 153) runs: Nero 35-39, Dante 35-57
};
const BaseInfo kBases[2] = {
    {0x00BE4FA0, 184, 0xD680, 0x007E1B30, true, 0x00C3F908, 5},      // uPlayerNero
    {0x00BE3C50, 222, 0x152F0, 0x007B2150, false, 0x00C418A0, 23},  // uPlayerDante
};
// An own-object class's layout (sdk/OwnObject): uPlayer's vtable / size / constructor (this in edi), the role's actions
const BaseInfo kOwnBases[2] = {
    {own_object::kUPlayerVtable, own_object::kSlots, own_object::kObjectSize, own_object::kUPlayerCtor, false, 0x00C3F908, 5},
    {own_object::kUPlayerVtable, own_object::kSlots, own_object::kObjectSize, own_object::kUPlayerCtor, false, 0x00C418A0, 23},
};
constexpr uintptr_t kActionTableOffset = 0x1560;   // uPlayer: setAction 0x7AA030 reads action n >= 35 at [+0x1560] + (n - 35) * 8

constexpr uintptr_t kUnitAllocator = 0x00E1434C;   // the Unit heap (vtable slot 5: alloc(size, align), thiscall)
constexpr uintptr_t kAtckDefTblOffset = 0x1DCC;    // uPlayer::kAtckDefTblPtr
constexpr int kRowWords = 14;                      // kAtckDefTbl

struct Cls {
    std::string name, file, archive;
    int base = 0;
    bool own = false;                    // kOwnObject: a plain uPlayer object (sdk/OwnObject)
    int parent = -1;
    uint32_t extra_size = 0;
    std::vector<Slot> slots;
    int extra_slots = 0;
    void (*create)(uintptr_t, void*, void*) = nullptr;
    void (*destroy)(uintptr_t, void*, void*) = nullptr;
    uint32_t (*motion)(uintptr_t, uint32_t, void*) = nullptr;   // ClassDesc::motion
    uint32_t (*checksum)(uintptr_t, const void*, void*) = nullptr;   // ClassDesc::checksum
    void* user = nullptr;
    uint32_t flags = 0;
    std::vector<uint32_t> moves;         // its own attack table (kOwnMoves): rows of 14 dwords, then the end row
    int extra_rows = 0;                  // rows added (markers 1..extra_rows, the newest first in the table)
    std::vector<uint32_t> actions;       // its character action table (pairs from action 35), empty = the base's
    int character = -1;
    uintptr_t* table = nullptr;          // the vtable (entry -1 = the base's RTTI locator), built at the first make
    std::vector<uintptr_t> base_fns;     // the base's slots as they were when the copy was made
    character_files::Files files;        // its character file, read again at every make
};
std::deque<Cls> g_classes;   // a deque: the registry keeps pointers to them (Character::ctx)

const BaseInfo& base_of(const Cls& c) { return c.own ? kOwnBases[c.base] : kBases[c.base]; }

// ---- motion remaps (the character file's <remap>, the class's motion callback) ----
// uModel::setMotionEx 0x9F9FD0 stores the motion number in the layer, then looks its block up here: `mov edx, eax;
// shr edx, 8; and edx, 0Fh` (8 bytes; eax = the number, ebx = the uModel; the bank's list is [ebx + edx*4 + 0xA38],
// the block is al): the frame count and the event sequences. Changing eax here plays another block while the layer
// (and the player's motion controller, set before by requestSetMotion) keep the number the game asked for, which
// shared code compares (walk 1, run 2 / 3). uModel::moveMotion then binds the tracks in uModel::setupMotionParam
// 0x9F9060 (for a layer with mState & 2, once per new motion), which looks the block up again from the layer's
// number: the same 8 bytes at 0x9F907B with ecx = the number, eax = the uModel (the block is cl). Both sites take the
// remap; with only the first (until 2026-12-05) a remapped motion ran the other block's frames and events with the
// asked block's tracks, so no <remap> ever changed a pose.
constexpr uintptr_t kLookupSite = 0x009FA047;
const uint8_t kLookupBytes[] = {0x8B, 0xD0, 0xC1, 0xEA, 0x08, 0x83, 0xE2, 0x0F};
uintptr_t g_lookup_ret = kLookupSite + sizeof kLookupBytes;
std::unique_ptr<FunctionHook> g_lookup_hook;
constexpr uintptr_t kBindSite = 0x009F907B;
const uint8_t kBindBytes[] = {0x8B, 0xD1, 0xC1, 0xEA, 0x08, 0x83, 0xE2, 0x0F};
uintptr_t g_bind_ret = kBindSite + sizeof kBindBytes;
std::unique_ptr<FunctionHook> g_bind_hook;
int g_lookup_state = 0;   // 0 not tried, 1 in, -1 failed

// The coats are uModels inside the player object (uPlayer.hpp: mCoat 0x52C0 for both, Dante's mCoatDevil 0xCFC0).
const uintptr_t kCoatOffsets[2][2] = {{0x52C0, 0}, {0x52C0, 0xCFC0}};

// Class players seen lately: a coat is found by its player's address. Noted whenever the body sets a motion (so a
// player rebuilt without our constructor, e.g. by a rollback, is found again), dropped by the destructor.
struct Live {
    uintptr_t player;
    const Cls* cls;
};
constexpr int kLive = 16;   // four players and their clones, with room to spare
Live g_live[kLive] = {};

// the entry still describes a live object of its class (its vtable is the class's): a player dropped without our
// destructor (a rollback's heap restore, a full list) leaves an address that later holds something else
bool live_valid(const Live& live)
{
    return live.player && live.cls && *(const uintptr_t*)live.player == (uintptr_t)live.cls->table;
}

void note_live(uintptr_t player, const Cls* c)
{
    int free_slot = -1;
    for (int index = 0; index < kLive; ++index) {
        if (g_live[index].player == player) {
            g_live[index].cls = c;
            return;
        }
        if (free_slot < 0 && !live_valid(g_live[index])) {
            free_slot = index;
        }
    }
    if (free_slot < 0) {
        spdlog::warn("PlayerClasses: more than {} live players of plugin classes; the oldest loses its coat remaps", kLive);
        free_slot = 0;
    }
    g_live[free_slot] = {player, c};
}

// ---- the own objects' guard ----
// An own object (sdk/OwnObject) is a plain uPlayer with the hook's blocks and the class's fields (~0xDC60 bytes for
// Vergil), but it plays its base's role (mPlayerID), and code that picks the base class's members by mPlayerID writes
// them on it: past its end that hit the next object on the unit heap (sdk/PlayerExt's DanteExt pointer at +0x14DF8 threw
// a co-op Dante's coat 40 m, 2026-12-13). So an own object's memory runs to its base class's size (uPlayerDante
// 0x152F0) plus a little: such writes stay in its own (zeroed, unused) bytes, and a check every 30 frames logs each
// offset written there once, naming what still treats it as its base's class.
constexpr uint32_t kGuardTail = 0x100;
struct Guard {
    uintptr_t player;
    const Cls* cls;
    uint32_t from, to;   // offsets: the class's fields' end, the allocation's end
    std::set<uint32_t> reported;
};
std::vector<Guard> g_guards;
int g_guard_hook = 0;
uint32_t g_guard_frames = 0;
void check_guards(void*)
{
    if (++g_guard_frames % 30) return;
    for (Guard& guard : g_guards) {
        if (!guard.player || *(const uintptr_t*)guard.player != (uintptr_t)guard.cls->table) continue;   // gone
        const uint32_t* words = (const uint32_t*)(guard.player + guard.from);
        for (uint32_t index = 0; index < (guard.to - guard.from) / 4; ++index) {
            if (!words[index]) continue;
            const uint32_t offset = guard.from + index * 4;
            if (guard.reported.size() >= 32 || !guard.reported.insert(offset).second) continue;
            spdlog::warn("PlayerClasses: {} at {:#x}: written past its own memory at +{:#x} ({:#010x}): code treating it as "
                         "its base's class", guard.cls->name, guard.player, offset, words[index]);
        }
    }
}
void add_guard(uintptr_t player, const Cls* c, uint32_t from, uint32_t to)
{
    if (!g_guard_hook && frame_hooks::install()) g_guard_hook = frame_hooks::add(frame_hooks::FRAME_END, &check_guards, nullptr, "PlayerClasses guard");
    for (Guard& guard : g_guards)
        if (guard.player == player || !guard.player || *(const uintptr_t*)guard.player != (uintptr_t)guard.cls->table) {
            guard = {player, c, from, to, {}};
            return;
        }
    g_guards.push_back({player, c, from, to, {}});
}

// a player of this class is alive now (its character file was read for this room)
bool class_alive(const Cls* c)
{
    for (const Live& live : g_live) {
        if (live.cls == c && live_valid(live)) {
            return true;
        }
    }
    return false;
}

void forget_live(uintptr_t player)
{
    for (Live& l : g_live) {
        if (l.player == player) {
            l = {};
        }
    }
}

uint32_t remapped(const Cls* c, uint32_t motion)
{
    for (const character_files::Remap& r : c->files.remaps) {
        if (r.from == (motion & 0xFFFF)) {
            return r.to;
        }
    }
    return motion;
}

Cls* by_vtable(uintptr_t vt);

bool remaps_motions(const Cls* c) { return c->motion || !c->files.remaps.empty(); }

// the class's callback first (its own state: a held weapon's walk), then the character file's <remap>s
uint32_t pick(const Cls* c, uintptr_t player, uint32_t motion)
{
    if (c->motion) {
        const uint32_t m = c->motion(player, motion, c->user);
        if (m != 0xFFFFFFFFu) {
            return m;
        }
    }
    return c->files.remaps.empty() ? motion : remapped(c, motion);
}

uint32_t __stdcall remap_lookup(uintptr_t model, uint32_t motion)
{
    if (Cls* c = by_vtable(*(const uintptr_t*)model)) {   // the body: the player is the uModel
        note_live(model, c);
        return pick(c, model, motion);
    }
    for (const Live& l : g_live) {
        if (!live_valid(l) || !remaps_motions(l.cls)) {
            continue;
        }
        static const uintptr_t kOwnCoat[2] = {0x52C0, 0};   // sdk/OwnObject's coat
        for (const uintptr_t off : l.cls->own ? kOwnCoat : kCoatOffsets[l.cls->base]) {
            if (off && model == l.player + off) {
                return pick(l.cls, l.player, motion);
            }
        }
    }
    return motion;
}

// setMotionEx keeps floats in xmm registers across this point (xmm0 = 0.0, which it writes into a layer whose block
// isn't found: a garbage value there made uModel::updateFrame's loop wrap spin for good; xmm2 = 1.0 for the start
// frame clamp), so they're saved as well as the integer registers: remap_lookup runs C++ and plugin code
__declspec(naked) void lookup_detour()
{
    __asm {
        pushad
        sub esp, 128
        movups [esp], xmm0
        movups [esp + 16], xmm1
        movups [esp + 32], xmm2
        movups [esp + 48], xmm3
        movups [esp + 64], xmm4
        movups [esp + 80], xmm5
        movups [esp + 96], xmm6
        movups [esp + 112], xmm7
        push eax                     // the motion number
        push ebx                     // the uModel
        call remap_lookup
        movups xmm0, [esp]
        movups xmm1, [esp + 16]
        movups xmm2, [esp + 32]
        movups xmm3, [esp + 48]
        movups xmm4, [esp + 64]
        movups xmm5, [esp + 80]
        movups xmm6, [esp + 96]
        movups xmm7, [esp + 112]
        add esp, 128
        mov [esp + 28], eax          // pushad's eax
        popad
        mov edx, eax
        shr edx, 8
        and edx, 0x0F
        jmp dword ptr [g_lookup_ret]
    }
}

// setupMotionParam's lookup: the same, with the number in ecx and the uModel in eax
__declspec(naked) void bind_detour()
{
    __asm {
        pushad
        sub esp, 128
        movups [esp], xmm0
        movups [esp + 16], xmm1
        movups [esp + 32], xmm2
        movups [esp + 48], xmm3
        movups [esp + 64], xmm4
        movups [esp + 80], xmm5
        movups [esp + 96], xmm6
        movups [esp + 112], xmm7
        push ecx                     // the motion number
        push eax                     // the uModel
        call remap_lookup
        movups xmm0, [esp]
        movups xmm1, [esp + 16]
        movups xmm2, [esp + 32]
        movups xmm3, [esp + 48]
        movups xmm4, [esp + 64]
        movups xmm5, [esp + 80]
        movups xmm6, [esp + 96]
        movups xmm7, [esp + 112]
        add esp, 128
        mov [esp + 24], eax          // pushad's ecx
        popad
        mov edx, ecx
        shr edx, 8
        and edx, 0x0F
        jmp dword ptr [g_bind_ret]
    }
}

bool install_lookup_hook()
{
    if (g_lookup_state) {
        return g_lookup_state > 0;
    }
    g_lookup_state = -1;
    if (std::memcmp((const void*)kLookupSite, kLookupBytes, sizeof kLookupBytes) != 0) {
        spdlog::error("PlayerClasses: uModel::setMotionEx's block lookup ({:x}) isn't as expected (hooked by something "
                      "else?): character motion remaps are off", kLookupSite);
        return false;
    }
    if (std::memcmp((const void*)kBindSite, kBindBytes, sizeof kBindBytes) != 0) {
        spdlog::error("PlayerClasses: uModel::setupMotionParam's block lookup ({:x}) isn't as expected (hooked by "
                      "something else?): character motion remaps are off", kBindSite);
        return false;
    }
    g_lookup_hook = std::make_unique<FunctionHook>(kLookupSite, (uintptr_t)&lookup_detour);
    if (!g_lookup_hook->create()) {
        spdlog::error("PlayerClasses: failed to hook uModel::setMotionEx ({:x}): character motion remaps are off",
                      kLookupSite);
        g_lookup_hook.reset();
        return false;
    }
    g_bind_hook = std::make_unique<FunctionHook>(kBindSite, (uintptr_t)&bind_detour);
    if (!g_bind_hook->create()) {
        spdlog::error("PlayerClasses: failed to hook uModel::setupMotionParam ({:x}): character motion remaps are off",
                      kBindSite);
        g_bind_hook.reset();
        g_lookup_hook.reset();   // half a remap (frames without tracks) is worse than none
        return false;
    }
    g_lookup_state = 1;
    return true;
}

Cls* by_character(int character)
{
    for (Cls& c : g_classes) {
        if (c.character == character) {
            return &c;
        }
    }
    return nullptr;
}

Cls* by_vtable(uintptr_t vt)
{
    if (!vt) {
        return nullptr;
    }
    for (Cls& c : g_classes) {
        if (c.table && (uintptr_t)c.table == vt) {
            return &c;
        }
    }
    return nullptr;
}

// The deleting destructor (slot 0, thiscall, one argument: the delete flags) of every class that doesn't override it:
// the class's destroy, then the base's slot 0 (which destroys the base object and frees the memory).
void* __fastcall destructor(void* self, void* /*edx*/, unsigned flags)
{
    using Fn = void*(__fastcall*)(void*, void*, unsigned);
    Cls* c = by_vtable(*(uintptr_t*)self);
    if (!c) {   // can't happen (only our vtables point here); the Dante base is the safer guess
        return ((Fn)((uintptr_t*)kBases[player_types::kDante].vtable)[0])(self, nullptr, flags);
    }
    if (c->destroy) {
        c->destroy((uintptr_t)self, (char*)self + base_of(*c).size, c->user);
    }
    if (c->own) {
        own_object::teardown((uintptr_t)self);   // its sub-models and collision manager, before uPlayer's destructor
    }
    forget_live((uintptr_t)self);
    return ((Fn)c->base_fns[0])(self, nullptr, flags);
}

// Setup (slot 5, thiscall, no arguments; Dante 0x7B3850 / Nero 0x7E2C10) of every class that doesn't override it: the
// base's setup with the class's character file in force, so it loads the character's files (sdk/CharacterFiles).
uintptr_t __fastcall setup(void* self, void* /*edx*/)
{
    using Fn = uintptr_t(__fastcall*)(void*, void*);
    Cls* c = by_vtable(*(uintptr_t*)self);
    if (!c) {
        return 0;
    }
    spdlog::info("PlayerClasses: {} sets up ({} file(s) of its own)", c->name, c->files.redirects.size());
    if (c->own) {   // its own setup: every file from the character file (sdk/OwnObject)
        own_object::setup((uintptr_t)self, c->files, c->base == player_types::kDante);
        return 0;
    }
    character_files::begin(&c->files);
    const uintptr_t r = ((Fn)c->base_fns[5])(self, nullptr);
    character_files::end();
    return r;
}

// moveActAtckL (slot 156, thiscall; Dante 0x7CD190 / Nero 0x7F9CD0 switch on mAtckId +0x1564 over their own moves) of a
// class with a table of its own that doesn't replace it: its ids are its own, so the registry runs them (sdk/MoveRegistry,
// keyed by the table's owner); an id nobody registered does nothing, as the game's default case.
constexpr int kAtckTickSlot = 156;
constexpr uintptr_t kAtckIdOffset = 0x1564;
void __fastcall own_atck_tick(void* self, void* /*edx*/)
{
    const Cls* c = by_vtable(*(uintptr_t*)self);
    const int owner = c ? table_owner(c->character) : -1;
    if (owner >= 0) {
        move_registry::dispatch(owner, *(const uint32_t*)((char*)self + kAtckIdOffset), (uintptr_t)self);
    }
}

void build_vtable(Cls& c)
{
    if (c.table) {
        return;
    }
    const BaseInfo& b = base_of(c);
    const int n = b.slots + c.extra_slots;
    auto* arr = new uintptr_t[n + 1]();
    const auto* src = (const uintptr_t*)b.vtable;
    arr[0] = src[-1];   // the RTTI complete object locator, as MSVC lays a vtable out
    if (c.own) {        // uPlayer's slots, then sdk/OwnObject's defaults (what base_slot gives the class)
        own_object::fill_vtable(arr + 1, c.base == player_types::kDante);
        c.base_fns.assign(arr + 1, arr + 1 + b.slots);
    } else {
        c.base_fns.assign(src, src + b.slots);
        std::memcpy(arr + 1, src, sizeof(uintptr_t) * b.slots);
    }
    arr[1] = (uintptr_t)&destructor;
    arr[1 + 5] = (uintptr_t)&setup;
    if (table_owner(c.character) >= 0) {
        arr[1 + kAtckTickSlot] = (uintptr_t)&own_atck_tick;   // the base's would run the base's moves for its ids
    }
    for (const Slot& s : c.slots) {
        if (s.index >= 0 && s.index < n && s.fn) {
            arr[1 + s.index] = s.fn;
        }
    }
    c.table = arr + 1;
}

void* make_class(int character)
{
    Cls* c = by_character(character);
    if (!c) {
        return nullptr;
    }
    build_vtable(*c);
    // read at the room's first build: edits apply from the next room on. A build while one is alive (a clone spawned
    // mid-fight) keeps what that player uses: no disk read and parse on the game thread, no files swapped under it
    if (!class_alive(c)) {
        const character_files::Files previous = c->files;
        character_files::load(c->name.c_str(), c->base, c->files);
        character_files::apply(c->files, previous);
    }
    if (remaps_motions(c)) {
        install_lookup_hook();
    }
    const BaseInfo& b = base_of(*c);
    const uint32_t used = (b.size + c->extra_size + 15) & ~15u;
    const uint32_t size = c->own ? std::max(used, (kBases[c->base].size + 15) & ~15u) + kGuardTail : used;
    const uintptr_t allocator = *(const uintptr_t*)kUnitAllocator;
    if (!allocator) {
        return nullptr;
    }
    using AllocFn = void*(__fastcall*)(uintptr_t self, void* edx, uint32_t size, uint32_t align);
    void* mem = ((AllocFn)(*(const uintptr_t* const*)allocator)[5])(allocator, nullptr, size, 16);
    if (!mem) {
        return nullptr;
    }
    const uintptr_t ctor = b.ctor;
    if (c->own) {   // uPlayer::uPlayer 0x7A5B30 (this in edi), then sdk/OwnObject's sub-objects and role fields
        __asm {
            push edi
            mov edi, mem
            mov eax, ctor
            call eax
            pop edi
        }
        own_object::construct((uintptr_t)mem, c->base == player_types::kDante);
    } else if (b.this_in_esi) {
        __asm {
            push esi
            mov esi, mem
            mov eax, ctor
            call eax
            pop esi
        }
    } else {
        __asm {
            mov eax, mem
            mov ecx, ctor
            call ecx
        }
    }
    *(uintptr_t*)mem = (uintptr_t)c->table;
    if (Cls* owner = by_character(table_owner(c->character))) {   // the base's constructor put the base's table there
        *(uintptr_t*)((char*)mem + kAtckDefTblOffset) = (uintptr_t)owner->moves.data();
    }
    if (!c->actions.empty()) {
        *(uintptr_t*)((char*)mem + kActionTableOffset) = (uintptr_t)c->actions.data();
    } else if (c->own) {   // uPlayer's constructor doesn't set it: the role's table
        *(uintptr_t*)((char*)mem + kActionTableOffset) = b.actions;
    }
    note_live((uintptr_t)mem, c);
    void* fields = (char*)mem + b.size;
    std::memset(fields, 0, size - b.size);
    if (c->own) add_guard((uintptr_t)mem, c, used, size);
    if (c->create) {
        c->create((uintptr_t)mem, fields, c->user);
    }
    return mem;
}

bool is_class(uintptr_t player, void* ctx)
{
    const Cls* c = static_cast<const Cls*>(ctx);
    return c->table && *(const uintptr_t*)player == (uintptr_t)c->table;
}

} // namespace

int add(const ClassDesc& d, std::string* why)
{
    auto fail = [&](const char* text) {
        if (why) {
            *why = text;
        }
        return -1;
    };
    if (!d.name || !*d.name) {
        return fail("no name");
    }
    if (d.base != player_types::kNero && d.base != player_types::kDante) {
        return fail("the base must be Nero or Dante");
    }
    if (d.slot_count < 0 || (d.slot_count && !d.slots) || d.extra_slots < 0 || d.extra_slots > 256) {
        return fail("bad slot list");
    }
    const bool own = (d.flags & kOwnObject) != 0;
    if (own && d.base != player_types::kDante) {
        // own_object::fill_vtable fills the role's slots (181 save data, 150 the jump, 182-184) with Dante's: a
        // Nero-role own object isn't traced yet
        return fail("an own object (kOwnObject) takes Dante's role only for now");
    }
    const int base_slots = own ? own_object::kSlots : kBases[d.base].slots;
    for (int i = 0; i < d.slot_count; ++i) {
        if (d.slots[i].index < 0 || d.slots[i].index >= base_slots + d.extra_slots || !d.slots[i].fn) {
            return fail("a slot index is past the vtable, or its function is null");
        }
    }
    Cls& c = g_classes.emplace_back();
    c.name = d.name;
    c.file = d.file ? d.file : "";
    c.archive = d.archive ? d.archive : "";
    c.base = d.base;
    c.own = own;
    c.parent = d.parent;
    c.extra_size = d.extra_size;
    c.slots.assign(d.slots, d.slots + d.slot_count);
    c.extra_slots = d.extra_slots;
    c.create = d.create;
    c.destroy = d.destroy;
    c.motion = d.motion;
    c.checksum = d.checksum;
    c.user = d.user;
    c.flags = d.flags;
    if (d.actions && d.action_count > 0) {   // the base's table, the class's entries over it
        const BaseInfo& b = kBases[d.base];
        const int n = d.action_count > b.action_count ? d.action_count : b.action_count;
        c.actions.assign((size_t)n * 2, 0);
        std::memcpy(c.actions.data(), (const void*)b.actions, sizeof(uint32_t) * 2 * b.action_count);
        std::memcpy(c.actions.data(), d.actions, sizeof(uint32_t) * 2 * d.action_count);
    }
    if (c.flags & kOwnMoves) {
        c.moves.reserve(kRowWords * 257);   // room for 256 rows: the table rarely moves under live players
        c.moves.assign(kRowWords, 0);       // a whole end row (attr 3), so readers of a row's fields stay inside it
        c.moves[0] = 3;
    }

    player_types::Character ch = {};
    ch.name = c.name.c_str();
    ch.file = c.file.empty() ? nullptr : c.file.c_str();
    ch.base = d.base;
    ch.parent = d.parent;
    ch.is = is_class;
    ch.ctx = &c;
    ch.archive = c.archive.empty() ? nullptr : c.archive.c_str();
    ch.make_fn = make_class;
    ch.own_object = c.own;
    // the number the registry is about to give it: add() tells its listeners (MoveDef's waiting files) before it
    // returns, and they ask table_owner() about this character
    c.character = player_types::count();
    const int n = player_types::add(ch);
    if (n < 0) {
        g_classes.pop_back();
        return fail("the registry refused it (full, or the name / file prefix is taken, or a bad parent)");
    }
    c.character = n;
    player_types::install_hook();   // set_player1 builds player 1 through it
    character_files::install();     // its setup loads its character file's files
    if (c.own) {
        own_object::install();      // the game's Dante code skips its object (damage, opcode 0x4E, gauges, cockpit)
        hit_slots::install();       // SE's hit slot 8 in its motions
    }
    cockpits::install();            // a <cockpit> in its character file: its own HUD (after OwnObject's guards: they chain)
    return n;
}

int class_of(uintptr_t player)
{
    const Cls* c = player ? by_vtable(*(const uintptr_t*)player) : nullptr;
    return c ? c->character : -1;
}

uintptr_t base_vtable(uintptr_t vtable)
{
    const Cls* c = by_vtable(vtable);
    return c ? base_of(*c).vtable : vtable;
}

void* fields(uintptr_t player)
{
    const Cls* c = player ? by_vtable(*(const uintptr_t*)player) : nullptr;
    return c ? (void*)(player + base_of(*c).size) : nullptr;
}

uint32_t fields_size(uintptr_t player)
{
    const Cls* c = player ? by_vtable(*(const uintptr_t*)player) : nullptr;
    return c ? c->extra_size : 0;
}

uint32_t fields_checksum(uintptr_t player)
{
    const Cls* c = player ? by_vtable(*(const uintptr_t*)player) : nullptr;
    if (!c || !c->checksum) return 0;
    return c->checksum(player, (const void*)(player + base_of(*c).size), c->user);
}

const character_files::Files* files_of(uintptr_t player)
{
    const Cls* c = player ? by_vtable(*(const uintptr_t*)player) : nullptr;
    return c ? &c->files : nullptr;
}

uintptr_t base_slot(int character, int slot)
{
    const Cls* c = by_character(character);
    if (!c || slot < 0 || slot >= base_of(*c).slots) {
        return 0;
    }
    return c->base_fns.empty() ? ((const uintptr_t*)base_of(*c).vtable)[slot] : c->base_fns[slot];
}

bool has_flag(uintptr_t player, uint32_t flag)
{
    const int character = class_of(player);
    const Cls* c = character >= 0 ? by_character(character) : nullptr;
    return c && (c->flags & flag) != 0;
}

const uint32_t* own_move_table(int character)
{
    const Cls* c = by_character(character);
    return c && (c->flags & kOwnMoves) ? c->moves.data() : nullptr;
}

int table_owner(int character)
{
    for (int guard = 0; character >= 0 && guard < 64; ++guard) {   // the registry refuses parent cycles; guard anyway
        const Cls* c = by_character(character);
        if (c && (c->flags & kOwnMoves)) {
            return character;
        }
        character = player_types::parent(character);
    }
    return -1;
}

int add_row(int owner, const uint32_t words[14])
{
    Cls* c = by_character(owner);
    if (!c || !(c->flags & kOwnMoves)) {
        return 0;
    }
    const uintptr_t old = (uintptr_t)c->moves.data();
    c->moves.insert(c->moves.begin(), words, words + kRowWords);
    ++c->extra_rows;
    const uintptr_t now = (uintptr_t)c->moves.data();
    if (now != old) {   // the vector moved: players holding the old table get the new one
        for (const Live& live : g_live) {
            if (live_valid(live) && *(uintptr_t*)(live.player + kAtckDefTblOffset) == old) {
                *(uintptr_t*)(live.player + kAtckDefTblOffset) = now;
            }
        }
    }
    return c->extra_rows;
}

uint32_t* row(int owner, int marker)
{
    Cls* c = by_character(owner);
    if (!c || !(c->flags & kOwnMoves) || marker <= 0 || marker > c->extra_rows) {
        return nullptr;
    }
    return c->moves.data() + (size_t)(c->extra_rows - marker) * kRowWords;
}

uintptr_t uplayer_slot(int slot)
{
    constexpr uintptr_t kUPlayerVtable = 0x00BE30E0;
    constexpr int kUPlayerSlots = 181;
    constexpr uintptr_t kEmptyStub = 0x00507330;   // ICF's shared empty function (uPlayer's abstract slots)
    if (slot < 0 || slot >= kUPlayerSlots) {
        return 0;
    }
    const uintptr_t fn = ((const uintptr_t*)kUPlayerVtable)[slot];
    return fn == kEmptyStub ? 0 : fn;
}

uintptr_t vtable(int character)
{
    const Cls* c = by_character(character);
    return c ? (uintptr_t)c->table : 0;
}

int slot_count(int character)
{
    const Cls* c = by_character(character);
    return c ? base_of(*c).slots + c->extra_slots : 0;
}

uintptr_t patch_slot(uintptr_t base_vtable, int slot, uintptr_t fn)
{
    auto* entry = (uintptr_t*)base_vtable + slot;
    const uintptr_t old = *entry;
    DWORD protect = 0;
    if (VirtualProtect(entry, sizeof(uintptr_t), PAGE_EXECUTE_READWRITE, &protect)) {
        *entry = fn;
        VirtualProtect(entry, sizeof(uintptr_t), protect, &protect);
    }
    for (Cls& c : g_classes) {
        if (base_of(c).vtable != base_vtable || slot >= (int)c.base_fns.size()) {
            continue;
        }
        if (c.table && c.table[slot] == old) {
            c.table[slot] = fn;   // the class didn't override it
        }
        c.base_fns[slot] = fn;
    }
    return old;
}

} // namespace player_classes
