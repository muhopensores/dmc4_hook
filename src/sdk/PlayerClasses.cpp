#include "PlayerClasses.hpp"
#include "CharacterFiles.hpp"
#include "PlayerTypes.hpp"
#include <Windows.h>
#include <spdlog/spdlog.h>
#include <cstring>
#include <deque>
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
};
const BaseInfo kBases[2] = {
    {0x00BE4FA0, 184, 0xD680, 0x007E1B30, true},     // uPlayerNero
    {0x00BE3C50, 222, 0x152F0, 0x007B2150, false},   // uPlayerDante
};

constexpr uintptr_t kUnitAllocator = 0x00E1434C;   // the Unit heap (vtable slot 5: alloc(size, align), thiscall)

struct Cls {
    std::string name, file, archive;
    int base = 0;
    int parent = -1;
    uint32_t extra_size = 0;
    std::vector<Slot> slots;
    int extra_slots = 0;
    void (*create)(uintptr_t, void*, void*) = nullptr;
    void (*destroy)(uintptr_t, void*, void*) = nullptr;
    void* user = nullptr;
    int character = -1;
    uintptr_t* table = nullptr;          // the vtable (entry -1 = the base's RTTI locator), built at the first make
    std::vector<uintptr_t> base_fns;     // the base's slots as they were when the copy was made
    character_files::Files files;        // its character file, read again at every make
};
std::deque<Cls> g_classes;   // a deque: the registry keeps pointers to them (Character::ctx)

const BaseInfo& base_of(const Cls& c) { return kBases[c.base]; }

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
    character_files::begin(&c->files);
    const uintptr_t r = ((Fn)c->base_fns[5])(self, nullptr);
    character_files::end();
    return r;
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
    c.base_fns.assign(src, src + b.slots);
    std::memcpy(arr + 1, src, sizeof(uintptr_t) * b.slots);
    arr[1] = (uintptr_t)&destructor;
    arr[1 + 5] = (uintptr_t)&setup;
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
    character_files::load(c->name.c_str(), c->base, c->files);   // edits apply from the next room on
    const BaseInfo& b = base_of(*c);
    const uint32_t size = (b.size + c->extra_size + 15) & ~15u;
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
    if (b.this_in_esi) {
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
    void* fields = (char*)mem + b.size;
    std::memset(fields, 0, size - b.size);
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
    for (int i = 0; i < d.slot_count; ++i) {
        if (d.slots[i].index < 0 || d.slots[i].index >= kBases[d.base].slots + d.extra_slots || !d.slots[i].fn) {
            return fail("a slot index is past the vtable, or its function is null");
        }
    }
    Cls& c = g_classes.emplace_back();
    c.name = d.name;
    c.file = d.file ? d.file : "";
    c.archive = d.archive ? d.archive : "";
    c.base = d.base;
    c.parent = d.parent;
    c.extra_size = d.extra_size;
    c.slots.assign(d.slots, d.slots + d.slot_count);
    c.extra_slots = d.extra_slots;
    c.create = d.create;
    c.destroy = d.destroy;
    c.user = d.user;

    player_types::Character ch = {};
    ch.name = c.name.c_str();
    ch.file = c.file.empty() ? nullptr : c.file.c_str();
    ch.base = d.base;
    ch.parent = d.parent;
    ch.is = is_class;
    ch.ctx = &c;
    ch.archive = c.archive.empty() ? nullptr : c.archive.c_str();
    ch.make_fn = make_class;
    const int n = player_types::add(ch);
    if (n < 0) {
        g_classes.pop_back();
        return fail("the registry refused it (full, or the name / file prefix is taken, or a bad parent)");
    }
    c.character = n;
    player_types::install_hook();   // set_player1 builds player 1 through it
    character_files::install();     // its setup loads its character file's files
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

uintptr_t base_slot(int character, int slot)
{
    const Cls* c = by_character(character);
    if (!c || slot < 0 || slot >= base_of(*c).slots) {
        return 0;
    }
    return c->base_fns.empty() ? ((const uintptr_t*)base_of(*c).vtable)[slot] : c->base_fns[slot];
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
