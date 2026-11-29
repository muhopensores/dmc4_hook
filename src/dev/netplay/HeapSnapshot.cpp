#include "HeapSnapshot.hpp"
#include "sdk/TestSwitch.hpp"
#include <cstdio>
#include <cstdlib>

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "utility/CommandLineArgs.hpp"
#include "utility/FunctionHook.hpp"
#include "sdk/LocalWorld.hpp"
#include "sdk/Rollback.hpp"

#include <memory>
#include <set>

#pragma intrinsic(_ReturnAddress)

namespace heap_snapshot {
namespace {

constexpr size_t kPage = 0x1000;

constexpr uintptr_t kVirtualAllocCell = 0x00B850CC;   // the VirtualAlloc import cell
constexpr uintptr_t kHeapSiteReturn = 0x008BB6FE;     // after sub_8BB6A0's call ds:VirtualAlloc (0x8BB6F8): a heap
constexpr uintptr_t kRootSiteReturn = 0x008BB567;     // after sub_8BB540's call (0x8BB561): the root allocator

// MtHeapAllocator (heap constructor sub_8BB6A0, alloc sub_8BB910, memSize 0x8BBA80): 640 bytes, the lock at
// +0x1C (a CRITICAL_SECTION, taken when the flags word +0x16 says so), the region at +0x34, then the free-list
// bins. A block's user pointer p has its unit count at p - 16 and its padding at p - 6.
constexpr size_t kAllocatorBytes = 640;
constexpr uintptr_t kAllocatorLockBegin = 0x1C;
constexpr uintptr_t kAllocatorLockEnd = 0x34;
constexpr uintptr_t kAllocatorRegion = 0x34;

struct HeapSlot {
    uintptr_t global;     // the static MtHeapAllocator* (InitAllocators)
    const char* name;
    bool include;
};
constexpr HeapSlot kHeapSlots[] = {
    {0x00C307A8, "Global", true},
    {0x00C307AC, "Temp", false},       // scratch, and the sound thread streams through it (a rewind crashed its decoder)
    {0x00E14348, "Resource", false},   // loaded files and the renderer's and sound's objects for them: shared, never rewound
    {0x00E143E4, "Material", true},
    {0x00E14378, "System", true},
    {0x00E1434C, "Unit", true},
    {0x00E14344, "Area", true},
    {0x00E143E0, "Trans", true},
    {0x00E142FC, "Array", true},        // 0xE142F8 (String) is the same allocator
    {0x00E143DC, "Sound", false},      // the sound thread's
};

// .data ranges that are simulation state and are restored with the heaps.
struct DataRange {
    uintptr_t address;
    size_t bytes;
};
constexpr DataRange kDataRanges[] = {
    {0x00EAC6B0, 0x9C4},   // MtRandom global_rng (+ mti), sdk/MtRandom.hpp
};
constexpr uintptr_t kDataBegin = 0x00C20000;   // .data + .bss of DevilMayCry4_DX9.exe
constexpr uintptr_t kDataEnd = 0x00EB3000;

// Objects that belong to other threads, the hardware or the picture: their bytes are never restored. Each entry is the
// static that holds the object (with `member`, a member of the object that static points at); `fields` are members of it
// that point at further blocks to leave alone.
struct Owned {
    uintptr_t global;
    uint32_t member;      // then *(object + member), if not 0
    uint32_t member2;     // then *(object + member2), if not 0
    const char* name;
    uint32_t fields[4];
    bool sound;           // the sound system's: rolled back with the Sound heap when that is in
};
constexpr Owned kOwned[] = {
    {0x00E552D8, 0, 0, "sRender", {0x15914, 0x15918, 0x1591C, 0x15920}, false},   // the draw-command buffers
    {0x00E559D4, 0, 0, "sPrim", {0x1E94, 0x1E9C, 0x1EA0, 0}, false},                // primitive sort lists (sPrim::sPrim 0xA340E0)
    {0x00E55700, 0, 0, "sShader", {0, 0, 0, 0}, false},
    {0x00E47D38, 0, 0, "sDevil4Sound", {0, 0, 0, 0}, true},
    {0x00E559D8, 0, 0, "sSoundN", {0, 0, 0, 0}, true},
    {0x00E552D0, 0, 0, "sDevil4Resource", {0, 0, 0, 0}, false},
    {0x00E559C0, 0, 0, "sKeyboard", {0, 0, 0, 0}, false},
    {0x00E559DC, 0, 0, "sMouse", {0, 0, 0, 0}, false},
    {0x00E559C4, 0, 0, "sDevil4Pad", {0, 0, 0, 0}, false},                          // netplay writes the recorded input itself
    // sDevil4Main members the prelude runs outside the tick: the GPU particles (0x8AEF4F: their cClothVertex at +0x20,
    // whose +0x20 vertex buffer applyWorldOffset moves) and the rumble (0x1038C)
    {0x00E5574C, 0x10378, 0, "GPU particles", {0x20, 0, 0, 0}, false},
    {0x00E5574C, 0x10378, 0x20, "GPU particle vertices", {0x20, 0, 0, 0}, false},
    {0x00E5574C, 0x1038C, 0, "sVibration", {0, 0, 0, 0}, false},
};

// Classes whose objects are the renderer's, found by their vtable when the snapshot starts (nothing points at them from a
// known static): the object and the blocks its `fields` point at are left out.
struct OwnedClass {
    uintptr_t vtable;
    const char* name;
    uint32_t fields[2];
};
constexpr OwnedClass kOwnedClasses[] = {
    {0x00C03498, "render vertex buffer", {0x20, 0}},   // +0x20: its 2 MiB CPU copy, rewritten every frame
};

using VirtualAllocFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
VirtualAllocFn g_real_virtual_alloc = nullptr;

// Every CRITICAL_SECTION the game makes (its InitializeCriticalSection / DeleteCriticalSection import cells): a restore
// keeps their bytes as they are. Copied back, a lock another thread held at the save stays held for good (the sound
// system's deadlocked the game).
constexpr uintptr_t kInitLockCell = 0x00B850C8;
constexpr uintptr_t kDeleteLockCell = 0x00B8509C;
constexpr size_t kLockBytes = sizeof(CRITICAL_SECTION);
using LockFn = void(WINAPI*)(LPCRITICAL_SECTION);
LockFn g_real_init_lock = nullptr;
LockFn g_real_delete_lock = nullptr;
SRWLOCK g_locks_guard = SRWLOCK_INIT;
std::set<uintptr_t>* g_locks = nullptr;   // allocated at install: the CRT may not have run its initialisers yet

void WINAPI snap_init_lock(LPCRITICAL_SECTION cs)
{
    g_real_init_lock(cs);
    AcquireSRWLockExclusive(&g_locks_guard);
    g_locks->insert((uintptr_t)cs);
    ReleaseSRWLockExclusive(&g_locks_guard);
}

void WINAPI snap_delete_lock(LPCRITICAL_SECTION cs)
{
    AcquireSRWLockExclusive(&g_locks_guard);
    g_locks->erase((uintptr_t)cs);
    ReleaseSRWLockExclusive(&g_locks_guard);
    g_real_delete_lock(cs);
}

// The locks that overlap [begin, end) (caller holds g_locks_guard shared).
template <typename F>
void for_locks_in(uintptr_t begin, uintptr_t end, F&& f)
{
    if (!g_locks) {
        return;
    }
    for (auto it = g_locks->lower_bound(begin >= kLockBytes ? begin - kLockBytes + 1 : 0); it != g_locks->end() && *it < end;
         ++it) {
        f(*it);
    }
}

bool redirect_cell(uintptr_t cell_address, const char* name, void* wrapper, void** real)
{
    DWORD* cell = (DWORD*)cell_address;
    const HMODULE mods[] = {GetModuleHandleA("kernel32.dll"), GetModuleHandleA("KernelBase.dll"),
        GetModuleHandleA("ntdll.dll")};
    const char* rtl = std::strcmp(name, "InitializeCriticalSection") == 0 ? "RtlInitializeCriticalSection"
        : std::strcmp(name, "DeleteCriticalSection") == 0 ? "RtlDeleteCriticalSection" : name;
    bool known = false;
    for (HMODULE m : mods) {
        if (m && (*cell == (DWORD)(uintptr_t)GetProcAddress(m, name) || *cell == (DWORD)(uintptr_t)GetProcAddress(m, rtl))) {
            known = *cell != 0;
        }
    }
    if (!known) {
        return false;
    }
    *real = (void*)(uintptr_t)*cell;
    DWORD old = 0;
    if (!VirtualProtect(cell, sizeof(DWORD), PAGE_READWRITE, &old)) {
        return false;
    }
    *cell = (DWORD)(uintptr_t)wrapper;
    VirtualProtect(cell, sizeof(DWORD), old, &old);
    return true;
}

struct Region {
    const char* name = "";
    uint8_t* base = nullptr;
    size_t size = 0;
    size_t pages = 0;
    bool include = false;
    uintptr_t allocator = 0;              // its MtHeapAllocator object
    std::vector<uint8_t*> shadow;         // per page, the content at the newest save; null = all zero
    std::vector<uint8_t> excluded;        // per page: 0 none, 1 partly, 2 whole page
    // per page, written since the heap was made (every write-watch scan of it adds its pages; kept across sessions): a
    // session's saves reset the watch, so the next session's begin() sees only what changed since, and a page written
    // before without a copy would be put back as zeros by a rewind
    std::vector<uint8_t> written;
    // the session's saves and loads scan [base, scan_end) only: the allocator's blocks reach no further (scan_to_top)
    uintptr_t scan_end = 0;
    double scan_ms = 0.0;
    uint64_t scan_pages = 0;
    uint32_t last_dirty = 0, max_dirty = 0, shadow_pages = 0;
};

Region g_regions[kMaxHeaps];
volatile LONG g_region_lock = 0;
int g_region_count = 0;
bool g_bound = false;
bool g_with_resource = false;
bool g_with_sound = false;
bool g_installed = false;
bool g_active = false;
bool g_track_data = false;
volatile LONG g_direct_allocs = 0;

std::vector<std::pair<uintptr_t, uintptr_t>> g_exclusions;   // [begin, end), sorted, merged
std::vector<std::pair<uintptr_t, uintptr_t>> g_sound_blocks;  // the sound system's objects, while the Sound heap is in
std::vector<PVOID> g_watch;                                    // GetWriteWatch output

struct BlobPart {
    uintptr_t address;
    size_t bytes;
    uintptr_t skip_begin, skip_end;   // bytes not restored (offsets inside the part)
    const char* where;
};
std::vector<BlobPart> g_blob_parts;
size_t g_blob_bytes = 0;

struct UndoEntry {
    uint16_t region;
    uint32_t page;
    uint8_t* old;   // the page before this frame's writes; null = all zero
};
struct Record {
    int frame = 0;
    std::vector<UndoEntry> undo;
    std::vector<uint8_t> blobs;
    std::vector<std::pair<uintptr_t, int32_t>> resources;   // each resource's count, without the hold
    std::vector<uint8_t> mods;                                // the mods' state (sdk/Rollback.hpp)
    std::vector<uintptr_t> sound_units;                       // the unit each sound voice / command followed
    uint32_t gpu_mark = 0;                                    // gpu_blocks' event count at this save
};
std::deque<Record> g_records;
size_t g_max_records = 16;

std::vector<uint8_t*> g_free;
std::vector<void*> g_chunks;
size_t g_pool_bytes = 0;

std::vector<uint8_t> g_data_copy;   // .data at the newest save (with g_track_data)

Stats g_stats;

// Resources: the Resource heap is never rewound (loaded files, the renderer's and sound's objects for them), but who holds
// a resource is: its count (+0x44) goes with the frames. Every save records the count of each resource in sDevil4Resource's
// table (+0x1038: 0x800 buckets of 4, sResource::releaseTable 0x8DFC90), every load puts them back, and while the snapshot
// runs each resource also carries kHold more, so none is destroyed while a rewind could bring back what held it (173
// places release one inline, so a hook on cResource::release alone let an effect's .efl go: its next frame read the freed
// record). end() takes the hold off again.
constexpr uintptr_t kResourceManager = 0x00E552D0;
constexpr uintptr_t kResourceTable = 0x1038, kResourceLock = 0x4, kResourceLockFlag = 0x1C;
constexpr int kResourceSlots = 0x800 * 4;
constexpr uintptr_t kResourceCount = 0x44;
constexpr int32_t kHold = 0x100000;
std::unordered_set<uintptr_t> g_held;
std::unordered_map<uintptr_t, int> g_unheld_since;   // resources nothing but the hold keeps: the first frame they were so
uint32_t g_freed_resources = 0;
uintptr_t g_traced = 0;

// Diagnostics (DMC4_TRACE_NEW_RES): the save that first saw each resource, the ones a load left behind (made by ticks the
// load undid: they stay loaded), and when the game asks for one of those again (a file already there on this machine
// may be read on the other).
std::unordered_map<uintptr_t, int> g_first_seen;
struct LeftByRewind {
    int first_seen;   // the save that first saw it
    int32_t own;      // its own count after the load
};
std::unordered_map<uintptr_t, LeftByRewind> g_left_by_rewind;
bool trace_new_resources()
{
    static const bool on = test_switch("DMC4_TRACE_NEW_RES") != nullptr;
    return on;
}
void trace_resource_line(const char* what, uintptr_t r, int frame, int other)
{
    if (FILE* f = std::fopen("netplay_probe.log", "a")) {
        char path[72] = {};
        std::memcpy(path, (const char*)r + 4, 64);
        std::fprintf(f, "res %s f%d (%d) %08X %s, state %02X, own %d\n", what, frame, other, (unsigned)r, path,
            (unsigned)*(const uint8_t*)(r + 0x4C), *(const int32_t*)(r + kResourceCount) - kHold);
        std::fclose(f);
    }
}

// cResource::release 0x8DDA00: eax = the resource manager, edi = the resource.
void release_resource(uintptr_t manager, uintptr_t resource)
{
    const uintptr_t fn = 0x008DDA00;
    __asm {
        mov eax, manager
        mov edi, resource
        call fn
    }
}

struct ResourceLock {
    LPCRITICAL_SECTION cs = nullptr;
    ResourceLock()
    {
        const uintptr_t m = *(const uintptr_t*)kResourceManager;
        if (m) {
            cs = (LPCRITICAL_SECTION)(m + kResourceLock);
            EnterCriticalSection(cs);
        }
    }
    ~ResourceLock()
    {
        if (cs) {
            LeaveCriticalSection(cs);
        }
    }
};

template <typename F>
void for_resources(F&& f)
{
    const uintptr_t m = *(const uintptr_t*)kResourceManager;
    if (!m) {
        return;
    }
    const uintptr_t* slots = (const uintptr_t*)(m + kResourceTable);
    for (int i = 0; i < kResourceSlots; ++i) {
        if (slots[i]) {
            f(slots[i]);
        }
    }
}

// Sound is never rewound, but it counts references to resources (the holders sSoundN's reset sub_A42000 releases): each
// queued command (requestSe 0xA47AFC: +0x2C, and +0x30; released when the tail clears the queue, 0xA49E50), each queued
// stream (requestStream 0xA4898E: +0x2C) and each voice (sub_A47E20: its bank +0x320 through sub_A3FDE0, its data +0x324
// at 0xA48137), the voices' kept until they are reused. A count put back as it was at the save forgot the references sound took or gave
// back since, and a bank freed that way while its enemy still used it (a later command read the effect list that took
// its memory). So the counts are recorded without sound's references, and a load adds the ones sound holds then.
constexpr uintptr_t kSound = 0x00E559D8;   // sSoundN::mpInstance (requestSe's object)
constexpr uintptr_t kSoundLock = 0x1082C;
struct SoundHolders { uintptr_t first; uint32_t stride; int count; uintptr_t fields[2]; };
constexpr SoundHolders kSoundHolders[] = {
    {0x24, 60, 0x400, {0x2C, 0x30}},       // commands
    {0xF028, 48, 0x80, {0x2C, 0}},         // streams
    {0x10850, 0x500, 0x80, {0x320, 0x324}},   // voices
    {0x38850, 0x7C0, 8, {0x320, 0x324}},      // stream voices (the same voice class first)
};

void count_sound_references(std::unordered_map<uintptr_t, int32_t>& out)
{
    out.clear();
    const uintptr_t sound = *(const uintptr_t*)kSound;
    if (!sound) {
        return;
    }
    // taken before the resource lock, as requestSe does (sound, then the resource's count)
    EnterCriticalSection((LPCRITICAL_SECTION)(sound + kSoundLock));
    for (const SoundHolders& h : kSoundHolders) {
        for (int i = 0; i < h.count; ++i) {
            for (uintptr_t field : h.fields) {
                if (!field) {
                    continue;
                }
                const uintptr_t r = *(const uintptr_t*)(sound + h.first + i * h.stride + field);
                if (r) {
                    ++out[r];
                }
            }
        }
    }
    LeaveCriticalSection((LPCRITICAL_SECTION)(sound + kSoundLock));
}

int32_t sound_count(const std::unordered_map<uintptr_t, int32_t>& refs, uintptr_t r)
{
    const auto it = refs.find(r);
    return it == refs.end() ? 0 : it->second;
}

// The Resource heap's free bytes (MtHeapAllocator +0x04 = the bytes in use), and whether it runs short (under an eighth
// of it left).
bool resource_heap_short(size_t& free_bytes)
{
    for (int i = 0; i < g_region_count; ++i) {
        const Region& r = g_regions[i];
        if (r.allocator && r.size && r.name && std::strcmp(r.name, "Resource") == 0) {
            const uint32_t used = *(const uint32_t*)(r.allocator + 4);
            free_bytes = used < r.size ? r.size - used : 0;
            return free_bytes < r.size / 8;
        }
    }
    free_bytes = 0;
    return false;
}

// New resources get the hold; the counts without it go into `out`. A resource nothing but the hold has kept since before
// the oldest frame still kept is released for real only while the Resource heap runs short (the hold keeps every
// short-lived resource of a long session, and a heap ran out); otherwise it stays held until the session ends. A count
// of 0 doesn't prove a resource unused: a rewind puts the counts back but not every reference the rewound frames took
// or dropped outside the rewound heaps, and releasing at the count freed Dante's effect textures (effect\add\com\ec800_*)
// while the renderer still drew them (0xA37B71) at a 500 ms round trip: 3 of 3 runs crashed, none with the release left
// to the session's end.
void hold_and_record(std::vector<std::pair<uintptr_t, int32_t>>& out, int frame, int oldest)
{
    size_t free_bytes = 0;
    const bool short_of_room = resource_heap_short(free_bytes);
    std::unordered_map<uintptr_t, int32_t> sound_refs;
    count_sound_references(sound_refs);
    ResourceLock lock;
    out.clear();
    std::vector<uintptr_t> done;
    for_resources([&](uintptr_t r) {
        int32_t& count = *(int32_t*)(r + kResourceCount);
        if (g_held.insert(r).second) {
            count += kHold;
            if (trace_new_resources()) {
                g_first_seen[r] = frame;
                trace_resource_line("new", r, frame, oldest);
            }
        }
        const int32_t own = count - kHold;
        if (trace_new_resources()) {
            const auto left = g_left_by_rewind.find(r);
            if (left != g_left_by_rewind.end() && own > left->second.own) {
                trace_resource_line("asked for again", r, frame, left->second.first_seen);
                g_left_by_rewind.erase(left);
            }
        }
        if (own > 0) {
            g_unheld_since.erase(r);
        } else {
            auto it = g_unheld_since.emplace(r, frame).first;
            static const bool early = test_switch("DMC4_TEST_HOLD_RELEASE") != nullptr;   // test: the release by count alone
            if (it->second < oldest && (short_of_room || early)) {
                done.push_back(r);
            }
        }
        out.emplace_back(r, own - sound_count(sound_refs, r));
        static const char* trace = test_switch("DMC4_TRACE_RES");   // diagnostics: one resource's count at every save
        if (trace && std::strstr((const char*)r + 4, trace)) {
            g_traced = r;
            if (FILE* f = std::fopen("netplay_probe.log", "a")) {
                std::fprintf(f, "res f%d %08X own %d sound %d\n", frame, (unsigned)r, own, sound_count(sound_refs, r));
                std::fclose(f);
            }
        }
    });
    const uintptr_t manager = *(const uintptr_t*)kResourceManager;
    for (uintptr_t r : done) {
        if (FILE* f = std::fopen("netplay_probe.log", "a")) {   // diagnostics
            char path[72] = {};
            std::memcpy(path, (const char*)r + 4, 64);
            std::fprintf(f, "hold: released %08X (%08X) %s at save f%d, count %d (the Resource heap has %u KB free)\n",
                (unsigned)r, *(const uint32_t*)r, path, frame, *(const int32_t*)(r + kResourceCount),
                (unsigned)(free_bytes / 1024));
            std::fclose(f);
        }
        g_unheld_since.erase(r);
        g_held.erase(r);
        *(int32_t*)(r + kResourceCount) = 1;
        release_resource(manager, r);   // its last reference: sResource::releaseTable and the destructor
        ++g_freed_resources;
    }
    // the records may still name them (count 0): a load skips what the table no longer has
}

bool in_rewound_heap(uintptr_t a)
{
    for (int i = 0; i < g_region_count; ++i) {
        const Region& r = g_regions[i];
        if (a >= (uintptr_t)r.base && a < (uintptr_t)r.base + r.size) {
            return r.include;
        }
    }
    return false;
}

// A voice follows the unit its command named (sub_A47E20: command +0x14 / +0x18 -> voice +0xA0 unit, +0xA4 joint; the
// voice job sub_A3EAC0 reads the unit's joint through vtable +0x3C each frame unless the unit is 0). Sound isn't
// rewound, so after a load a voice started in the undone frames can name a unit those frames made, whose memory is
// another object's now (a dead unit's garbage vtable, or a live unit of another class read with a joint it lacks). Each
// save records the unit of every voice and queued command; a load takes the unit off those that changed since (the
// sound plays on where it is).
struct SoundFollow { uintptr_t first; uint32_t stride; int count; uintptr_t unit; };
constexpr SoundFollow kSoundFollows[] = {
    {0x24, 60, 0x400, 0x14},        // commands
    {0x10850, 0x500, 0x80, 0xA0},   // voices
    {0x38850, 0x7C0, 8, 0xA0},      // stream voices
};

void record_sound_units(std::vector<uintptr_t>& out)
{
    out.clear();
    const uintptr_t sound = *(const uintptr_t*)kSound;
    if (!sound) {
        return;
    }
    EnterCriticalSection((LPCRITICAL_SECTION)(sound + kSoundLock));
    for (const SoundFollow& f : kSoundFollows) {
        for (int i = 0; i < f.count; ++i) {
            out.push_back(*(const uintptr_t*)(sound + f.first + i * f.stride + f.unit));
        }
    }
    LeaveCriticalSection((LPCRITICAL_SECTION)(sound + kSoundLock));
}

void drop_new_sound_units(const std::vector<uintptr_t>& saved)
{
    const uintptr_t sound = *(const uintptr_t*)kSound;
    if (!sound || saved.empty()) {
        return;
    }
    size_t k = 0;
    EnterCriticalSection((LPCRITICAL_SECTION)(sound + kSoundLock));
    for (const SoundFollow& f : kSoundFollows) {
        for (int i = 0; i < f.count && k < saved.size(); ++i, ++k) {
            uintptr_t* unit = (uintptr_t*)(sound + f.first + i * f.stride + f.unit);
            if (*unit && *unit != saved[k] && in_rewound_heap(*unit)) {
                *unit = 0;
            }
        }
    }
    LeaveCriticalSection((LPCRITICAL_SECTION)(sound + kSoundLock));
}

void restore_counts(const std::vector<std::pair<uintptr_t, int32_t>>& counts)
{
    std::unordered_map<uintptr_t, int32_t> sound_refs;
    count_sound_references(sound_refs);
    ResourceLock lock;
    std::unordered_set<uintptr_t> live;
    for_resources([&](uintptr_t r) { live.insert(r); });
    for (const auto& [r, count] : counts) {
        if (live.count(r) && g_held.count(r)) {
            *(int32_t*)(r + kResourceCount) = count + sound_count(sound_refs, r) + kHold;
            static const char* trace = test_switch("DMC4_TRACE_RES");
            if (trace && std::strstr((const char*)r + 4, trace)) {
                if (FILE* f = std::fopen("netplay_probe.log", "a")) {
                    std::fprintf(f, "res load %08X game %d sound %d\n", (unsigned)r, count, sound_count(sound_refs, r));
                    std::fclose(f);
                }
            }
        }
    }
}

// local_refs_enter / _exit: the counts as the outermost local scope found them
std::unordered_map<uintptr_t, int32_t> g_scope_counts;
bool g_scope_open = false;

void release_hold()
{
    g_unheld_since.clear();
    int held = 0, unheld = 0;
    {
        ResourceLock lock;
        for_resources([&](uintptr_t r) {
            if (g_held.count(r)) {
                int32_t& count = *(int32_t*)(r + kResourceCount);
                ++held;
                unheld += count - kHold <= 0;
                count = std::max<int32_t>(count - kHold, 1);   // never 0 here: nothing would free it; it stays loaded
            }
        });
    }
    g_held.clear();
    size_t free_bytes = 0;
    resource_heap_short(free_bytes);
    if (held) {
        if (FILE* f = std::fopen("netplay_probe.log", "a")) {   // diagnostics: what the session's hold leaves loaded
            std::fprintf(f, "hold: off, %d resources, %d kept by nothing but the hold (left at count 1), the Resource heap "
                            "has %u KB free\n", held, unheld, (unsigned)(free_bytes / 1024));
            std::fclose(f);
        }
    }
}

uint8_t* pool_get()
{
    if (g_free.empty()) {
        constexpr size_t kChunk = 0x100000;
        void* chunk = VirtualAlloc(nullptr, kChunk, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!chunk) {
            return nullptr;
        }
        g_chunks.push_back(chunk);
        g_pool_bytes += kChunk;
        for (size_t off = kChunk; off > 0; off -= kPage) {
            g_free.push_back((uint8_t*)chunk + off - kPage);
        }
    }
    uint8_t* page = g_free.back();
    g_free.pop_back();
    return page;
}

void pool_put(uint8_t* page)
{
    if (page) {
        g_free.push_back(page);
    }
}

void pool_release()
{
    for (void* chunk : g_chunks) {
        VirtualFree(chunk, 0, MEM_RELEASE);
    }
    g_chunks.clear();
    g_free.clear();
    g_pool_bytes = 0;
}

double now_ms()
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

LPVOID WINAPI snap_virtual_alloc(LPVOID address, SIZE_T bytes, DWORD type, DWORD protect)
{
    const uintptr_t from = (uintptr_t)_ReturnAddress();
    if (from == kHeapSiteReturn && address == nullptr && (type & MEM_COMMIT) != 0) {
        LPVOID region = g_real_virtual_alloc(nullptr, bytes, type | MEM_RESERVE | MEM_WRITE_WATCH, protect);
        if (!region) {
            return g_real_virtual_alloc(address, bytes, type, protect);
        }
        while (InterlockedCompareExchange(&g_region_lock, 1, 0) != 0) {
            YieldProcessor();
        }
        if (g_region_count < kMaxHeaps) {
            Region& r = g_regions[g_region_count++];
            r.base = (uint8_t*)region;
            r.size = bytes;
            r.pages = (bytes + kPage - 1) / kPage;
        }
        InterlockedExchange(&g_region_lock, 0);
        return region;
    }
    if (from == kRootSiteReturn && g_active) {
        InterlockedIncrement(&g_direct_allocs);
    }
    return g_real_virtual_alloc(address, bytes, type, protect);
}

// A block the game allocated from one of the heaps: [p, p + size).
bool block_range(uintptr_t p, uintptr_t& begin, uintptr_t& end)
{
    if (p < 0x10000 || (p & 0xF) != 0) {
        return false;
    }
    for (int i = 0; i < g_region_count; ++i) {
        const Region& r = g_regions[i];
        const uintptr_t base = (uintptr_t)r.base;
        if (p >= base + 32 && p < base + r.size) {
            const uint32_t units = *(const uint32_t*)(p - 16);
            const uint16_t pad = *(const uint16_t*)(p - 6);
            const uintptr_t bytes = (uintptr_t)units * 16 - pad;
            if (units == 0 || p + bytes > base + r.size) {
                return false;
            }
            begin = p;
            end = p + bytes;
            return true;
        }
    }
    return false;
}

void bind()
{
    if (g_bound) {
        return;
    }
    for (const HeapSlot& slot : kHeapSlots) {
        const uintptr_t allocator = *(const uintptr_t*)slot.global;
        if (!allocator) {
            continue;
        }
        const uintptr_t base = *(const uintptr_t*)(allocator + kAllocatorRegion);
        for (int i = 0; i < g_region_count; ++i) {
            if ((uintptr_t)g_regions[i].base == base) {
                g_regions[i].name = slot.name;
                g_regions[i].include = slot.include;
                g_regions[i].allocator = allocator;
            }
        }
    }
    for (int i = 0; i < g_region_count; ++i) {
        Region& r = g_regions[i];
        if (r.name && std::strcmp(r.name, "Resource") == 0) {
            r.include = g_with_resource;
        } else if (r.name && std::strcmp(r.name, "Sound") == 0) {
            r.include = g_with_sound;
        }
    }
    for (int i = 0; i < g_region_count; ++i) {
        if (!g_regions[i].allocator) {
            g_regions[i].name = local_world::contains((uintptr_t)g_regions[i].base) ? "Local" : "?";
            g_regions[i].include = false;
        }
    }
    g_bound = true;
}

void build_exclusions()
{
    g_exclusions.clear();
    g_sound_blocks.clear();
    auto add = [](uintptr_t p) {
        uintptr_t b = 0, e = 0;
        if (block_range(p, b, e)) {
            g_exclusions.emplace_back(b, e);
        }
    };
    for (const Owned& owned : kOwned) {
        if (owned.sound && g_with_sound) {
            uintptr_t b = 0, e = 0;
            const uintptr_t object = *(const uintptr_t*)owned.global;
            if (object && block_range(object, b, e)) {
                g_sound_blocks.emplace_back(b, e);
            }
            continue;
        }
        if (owned.global == 0x00E5574C && owned.member == 0x10378 && GetEnvironmentVariableA("DMC4_GPU_IN", nullptr, 0)) {
            continue;   // test: the GPU particles rewound with the effects
        }
        uintptr_t object = *(const uintptr_t*)owned.global;
        if (object && owned.member) {
            object = *(const uintptr_t*)(object + owned.member);
        }
        if (object && owned.member2) {
            object = *(const uintptr_t*)(object + owned.member2);
        }
        if (!object) {
            continue;
        }
        add(object);
        for (uint32_t field : owned.fields) {
            if (field) {
                add(*(const uintptr_t*)(object + field));
            }
        }
    }
    // the renderer's objects found by class: walk every included heap's blocks (32-byte headers, +4 next, +16 units)
    for (int i = 0; i < g_region_count; ++i) {
        const Region& r = g_regions[i];
        if (!r.include) {
            continue;
        }
        const uintptr_t base = (uintptr_t)r.base, end = base + r.size;
        for (uintptr_t h = base; h >= base && h < end;) {
            const uint32_t units = *(const uint32_t*)(h + 16);
            const uintptr_t user = h + 32;
            if (units > 2 && user + 4 <= end) {
                const uintptr_t vt = *(const uintptr_t*)user;
                for (const OwnedClass& c : kOwnedClasses) {
                    if (vt == c.vtable) {
                        add(user);
                        for (uint32_t field : c.fields) {
                            if (field) {
                                add(*(const uintptr_t*)(user + field));
                            }
                        }
                    }
                }
            }
            const uintptr_t next = *(const uintptr_t*)(h + 4);
            if (next <= h) {
                break;
            }
            h = next;
        }
    }
    // the local world's line header (sdk/LocalWorld.hpp): its units are not the synced world's
    if (const uintptr_t su = *(const uintptr_t*)0x00E552CC) {
        const uintptr_t line = su + 0x20 + 0x18 * local_world::kLine;
        g_exclusions.emplace_back(line, line + 0x18);
    }
    std::sort(g_exclusions.begin(), g_exclusions.end());
    std::vector<std::pair<uintptr_t, uintptr_t>> merged;
    for (const auto& range : g_exclusions) {
        if (!merged.empty() && range.first <= merged.back().second) {
            merged.back().second = std::max(merged.back().second, range.second);
        } else {
            merged.push_back(range);
        }
    }
    g_exclusions.swap(merged);
    for (int i = 0; i < g_region_count; ++i) {
        Region& r = g_regions[i];
        r.excluded.assign(r.pages, 0);
        const uintptr_t base = (uintptr_t)r.base;
        for (const auto& range : g_exclusions) {
            if (range.second <= base || range.first >= base + r.size) {
                continue;
            }
            const uintptr_t b = std::max(range.first, base) - base;
            const uintptr_t e = std::min(range.second, base + r.size) - base;
            for (uintptr_t page = b / kPage; page * kPage < e; ++page) {
                const uintptr_t pb = page * kPage, pe = pb + kPage;
                const bool whole = b <= pb && e >= pe;
                if (whole) {
                    r.excluded[page] = 2;
                } else if (r.excluded[page] == 0) {
                    r.excluded[page] = 1;
                }
            }
        }
    }
}

void build_blob_layout()
{
    g_blob_parts.clear();
    g_blob_bytes = 0;
    for (int i = 0; i < g_region_count; ++i) {
        const Region& r = g_regions[i];
        if (r.include && r.allocator) {
            g_blob_parts.push_back({r.allocator, kAllocatorBytes, kAllocatorLockBegin, kAllocatorLockEnd, "allocator"});
        }
    }
    for (const DataRange& range : kDataRanges) {
        g_blob_parts.push_back({range.address, range.bytes, 0, 0, ".data"});
    }
    for (const BlobPart& part : g_blob_parts) {
        g_blob_bytes += part.bytes;
    }
}

// Every page written since the last reset (and resets the watch).
size_t collect_dirty(const Region& r)
{
    ULONG_PTR count = g_watch.size();
    ULONG granularity = 0;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, r.base, r.size, g_watch.data(), &count, &granularity) != 0) {
        return 0;
    }
    return (size_t)count;
}

// How far the heap's blocks reach, from the allocator (MtHeapAllocator, sub_8BB910 / sub_8BB6A0): a block header has +4
// next, +16 used units, +20 free units after them (16 bytes each); new blocks are cut from the start of a free tail, so
// the heap fills from its base, and the block whose free tail runs to the region's end is the top. A tail of 0x10000
// units or more sits in the last size bin (head +0x238, first block +0x244, next +0x0C). 0: not found (the tail is
// smaller, or another thread is moving it), scan the whole region.
uintptr_t allocator_top(const Region& r)
{
    if (!r.allocator) {
        return 0;
    }
    const uintptr_t base = (uintptr_t)r.base, end = base + r.size;
    uintptr_t b = *(const volatile uintptr_t*)(r.allocator + 0x244);
    for (int guard = 0; b && guard < 64; ++guard) {
        if (b < base || b + 32 > end) {
            return 0;
        }
        const uint32_t used = *(const volatile uint32_t*)(b + 16), free = *(const volatile uint32_t*)(b + 20);
        if (b + ((uintptr_t)used + free) * 16 == end) {
            return b + (uintptr_t)used * 16;
        }
        b = *(const volatile uintptr_t*)(b + 12);
    }
    return 0;
}

// The pages written since the last scan, among [base, scan_end). scan_end only grows in a session: a block freed below a
// lower top would keep its pages written after the save, and a rewind wouldn't put them back. 2 MB above the top cover
// a block another thread cuts while the top is read.
constexpr uintptr_t kScanMargin = 2 * 1024 * 1024;
size_t collect_dirty_to_top(Region& r)
{
    const uintptr_t base = (uintptr_t)r.base, end = base + r.size;
    // test switch DMC4_TEST_SCAN_TOP: not yet checked over room changes, so the whole region otherwise (the scan's cost is
    // mostly a fixed 0.12-0.2 ms a call, so it saves little: ~0.25 ms a save)
    static const bool to_top = test_switch("DMC4_TEST_SCAN_TOP") != nullptr;
    const uintptr_t top = to_top ? allocator_top(r) : 0;
    const uintptr_t want = top ? std::min(end, (top + kScanMargin + kPage - 1) & ~(uintptr_t)(kPage - 1)) : end;
    r.scan_end = std::max(r.scan_end, want);
    ULONG_PTR count = g_watch.size();
    ULONG granularity = 0;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, r.base, r.scan_end - base, g_watch.data(), &count, &granularity) != 0) {
        return 0;
    }
    return (size_t)count;
}

// Writes `src` (null = zeros) over page `page` of `r`, keeping excluded bytes as they are.
// [from, to) of a page back from `src` (null = zeros), around the excluded ranges.
void restore_span(uint8_t* dst, const uint8_t* src, uintptr_t from, uintptr_t to, bool partly_excluded)
{
    const uintptr_t pb = (uintptr_t)dst;
    if (!partly_excluded) {
        if (src) {
            std::memcpy(dst + (from - pb), src + (from - pb), to - from);
        } else {
            std::memset(dst + (from - pb), 0, to - from);
        }
        return;
    }
    for (uintptr_t a = from; a < to;) {
        auto it = std::upper_bound(g_exclusions.begin(), g_exclusions.end(), std::make_pair(a, UINTPTR_MAX));
        bool inside = false;
        uintptr_t next = to;
        if (it != g_exclusions.begin()) {
            auto prev = std::prev(it);
            if (a < prev->second) {
                inside = true;
                next = std::min(to, prev->second);
            }
        }
        if (!inside && it != g_exclusions.end()) {
            next = std::min(to, it->first);
        }
        if (!inside) {
            const size_t off = a - pb;
            if (src) {
                std::memcpy(dst + off, src + off, next - a);
            } else {
                std::memset(dst + off, 0, next - a);
            }
        }
        a = next;
    }
}

// A lock's owner field names a thread of this process (a stale entry's memory holds other data by now).
bool live_thread(uint32_t id)
{
    static std::unordered_map<uint32_t, bool> known;
    if (id == 0 || (id & 3) != 0) {
        return false;
    }
    auto it = known.find(id);
    if (it != known.end() && it->second) {
        return true;
    }
    bool ours = false;
    if (HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id)) {
        ours = GetProcessIdOfThread(h) == GetCurrentProcessId();
        CloseHandle(h);
    }
    known[id] = ours;
    return ours;
}

void restore_page(const Region& r, uint32_t page, const uint8_t* src)
{
    uint8_t* dst = r.base + (size_t)page * kPage;
    if (r.excluded[page] == 2) {
        return;
    }
    // The game's locks in this page are never written while they are held, now or in the copy: another thread may enter
    // or leave one while the page is copied, and bytes put back over that leave it owned by a thread that has let it go
    // (or free under one that holds it), so the next EnterCriticalSection waits for good. A lock free in both is
    // restored like any data (the memory may hold something else by now: objects that made a lock aren't always deleted
    // with DeleteCriticalSection), unless its bytes are the same anyway.
    struct Span {
        uintptr_t b, e;
    } skip[32];
    int skip_n = 0;
    const uintptr_t pb = (uintptr_t)dst, pe = pb + kPage;
    AcquireSRWLockShared(&g_locks_guard);
    for_locks_in(pb, pe, [&](uintptr_t lock) {
        const uintptr_t b = std::max(lock, pb), e = std::min(lock + kLockBytes, pe);
        if (e <= b) {
            return;
        }
        constexpr uintptr_t kOwner = offsetof(RTL_CRITICAL_SECTION, OwningThread);
        bool keep;
        if (lock >= pb && lock + kOwner + 4 <= pe) {
            const uint32_t now = *(const uint32_t*)(lock + kOwner);
            uint32_t then = 0;
            if (src) {
                std::memcpy(&then, src + (lock + kOwner - pb), 4);
            }
            keep = live_thread(now) || live_thread(then) ||
                (src ? std::memcmp((const void*)b, src + (b - pb), e - b) == 0 : false);
        } else {
            keep = true;   // straddles the page: left alone rather than guessed
        }
        if (keep && skip_n < 32) {
            skip[skip_n++] = {b, e};
        }
    });
    ReleaseSRWLockShared(&g_locks_guard);
    std::sort(skip, skip + skip_n, [](const Span& x, const Span& y) { return x.b < y.b; });
    const bool partly = r.excluded[page] != 0;
    uintptr_t a = pb;
    for (int i = 0; i < skip_n; ++i) {
        if (skip[i].b > a) {
            restore_span(dst, src, a, skip[i].b, partly);
        }
        a = std::max(a, skip[i].e);
    }
    if (a < pe) {
        restore_span(dst, src, a, pe, partly);
    }
}

bool byte_excluded(uintptr_t a)
{
    auto it = std::upper_bound(g_exclusions.begin(), g_exclusions.end(), std::make_pair(a, UINTPTR_MAX));
    return it != g_exclusions.begin() && a < std::prev(it)->second;
}

void capture_blobs(std::vector<uint8_t>& out)
{
    out.resize(g_blob_bytes);
    size_t off = 0;
    for (const BlobPart& part : g_blob_parts) {
        std::memcpy(out.data() + off, (const void*)part.address, part.bytes);
        off += part.bytes;
    }
}

void apply_blobs(const std::vector<uint8_t>& in)
{
    size_t off = 0;
    for (const BlobPart& part : g_blob_parts) {
        uint8_t* dst = (uint8_t*)part.address;
        const uint8_t* src = in.data() + off;
        if (part.skip_end > part.skip_begin) {
            std::memcpy(dst, src, part.skip_begin);
            std::memcpy(dst + part.skip_end, src + part.skip_end, part.bytes - part.skip_end);
        } else {
            std::memcpy(dst, src, part.bytes);
        }
        off += part.bytes;
    }
}

void drop_oldest()
{
    Record& rec = g_records.front();
    for (const UndoEntry& e : rec.undo) {
        pool_put(e.old);
    }
    g_records.pop_front();
}

void fail(const char* why)
{
    g_stats.last_error = why;
}

void refresh_stats()
{
    g_stats.installed = g_installed;
    g_stats.active = g_active;
    g_stats.heap_count = g_region_count;
    for (int i = 0; i < g_region_count; ++i) {
        const Region& r = g_regions[i];
        HeapStats& h = g_stats.heaps[i];
        h.name = r.name ? r.name : "?";
        h.base = (uintptr_t)r.base;
        h.size = r.size;
        h.included = r.include;
        h.shadow_pages = r.shadow_pages;
        h.last_dirty = r.last_dirty;
        h.max_dirty = r.max_dirty;
        h.scan_ms = r.scan_ms;
        h.scan_pages = r.scan_pages;
    }
    g_stats.records = (uint32_t)g_records.size();
    g_stats.oldest_frame = g_records.empty() ? 0 : g_records.front().frame;
    g_stats.newest_frame = g_records.empty() ? 0 : g_records.back().frame;
    g_stats.pool_bytes = g_pool_bytes;
    g_stats.direct_allocs = (uint32_t)g_direct_allocs;
    g_stats.exclusions = (uint32_t)g_exclusions.size();
    g_stats.pinned_resources = (uint32_t)g_held.size();
    if (g_locks) {
        AcquireSRWLockShared(&g_locks_guard);
        g_stats.locks = (uint32_t)g_locks->size();
        ReleaseSRWLockShared(&g_locks_guard);
    }
}

// ---- verify (probe) ----
struct RefPage {
    uint16_t region;
    uint32_t page;
    uint8_t* copy;   // null = zero page
};
std::vector<RefPage> g_ref_pages;
std::unordered_set<uint64_t> g_ref_keys;
std::vector<uint8_t> g_ref_blobs;
std::vector<uint8_t> g_ref_data;
int g_verify_frame = 0;
int g_verify_newest = 0;
bool g_verifying = false;

uint64_t key_of(uint16_t region, uint32_t page)
{
    return ((uint64_t)region << 32) | page;
}

void verify_clear()
{
    for (RefPage& ref : g_ref_pages) {
        pool_put(ref.copy);
    }
    g_ref_pages.clear();
    g_ref_keys.clear();
    g_ref_blobs.clear();
    g_ref_data.clear();
    g_verifying = false;
}

// The block of heap `r` that holds `address`. Block headers (32 bytes, sub_8BB910) form an address-ordered list from
// the region's base: +4 next header, +16 the block's 16-byte units (header included); the user pointer follows the header.
bool find_block(const Region& r, uintptr_t address, uintptr_t& block, uint32_t& bytes)
{
    uintptr_t h = (uintptr_t)r.base;
    const uintptr_t end = h + r.size;
    for (int guard = 0; h && h >= (uintptr_t)r.base && h < end && guard < 4000000; ++guard) {
        const uint32_t units = *(const uint32_t*)(h + 16);
        if (address >= h && address < h + (uintptr_t)units * 16) {
            block = h + 32;
            bytes = units * 16 - 32;
            return true;
        }
        const uintptr_t next = *(const uintptr_t*)(h + 4);
        if (next <= h) {
            break;
        }
        h = next;
    }
    return false;
}

// The first dword in the included heaps equal to the block's address, and the block holding it.
void find_referrer(Mismatch& m)
{
    for (int i = 0; i < g_region_count; ++i) {
        const Region& r = g_regions[i];
        if (!r.include) {
            continue;
        }
        const uint32_t* p = (const uint32_t*)r.base;
        const size_t n = r.size / 4;
        for (size_t k = 0; k < n; ++k) {
            if (p[k] == (uint32_t)m.block && (r.shadow.empty() || r.shadow[(k * 4) / kPage])) {
                const uintptr_t at = (uintptr_t)(p + k);
                uintptr_t block = 0;
                uint32_t bytes = 0;
                if (find_block(r, at, block, bytes)) {
                    m.referrer = block;
                    m.referrer_word = *(const uint32_t*)block;
                    m.referrer_offset = (uint32_t)(at - block);
                    return;
                }
            }
        }
    }
}

void note_mismatch(VerifyResult& out, uintptr_t address, uint32_t bytes, const char* where, const Region* r = nullptr)
{
    if (out.mismatch_count >= kMaxMismatches) {
        return;
    }
    Mismatch m{address, bytes, where};
    if (r && find_block(*r, address, m.block, m.block_bytes)) {
        m.first_word = *(const uint32_t*)m.block;
        const bool vtable = m.first_word >= 0x00B85390 && m.first_word < 0x00C20000;
        // the scan reads every included heap: only for the first few distinct data blocks
        int distinct = 0;
        for (int i = 0; i < out.mismatch_count; ++i) {
            distinct += out.mismatches[i].referrer != 0;
        }
        const bool repeat = out.mismatch_count > 0 && out.mismatches[out.mismatch_count - 1].block == m.block;
        if (!vtable && distinct < 6 && !repeat) {
            find_referrer(m);
        } else if (repeat) {
            m.referrer = out.mismatches[out.mismatch_count - 1].referrer;
            m.referrer_word = out.mismatches[out.mismatch_count - 1].referrer_word;
            m.referrer_offset = out.mismatches[out.mismatch_count - 1].referrer_offset;
        }
    }
    out.mismatches[out.mismatch_count++] = m;
}

bool in_lock(uintptr_t a);

// A value that points into one of the heaps (the local one too): the same object can sit at another address after a
// re-run (the forward frames' presentation work allocates too), so two such pointers aren't a difference in what the
// game plays.
bool heap_pointer(uint32_t v)
{
    for (int i = 0; i < g_region_count; ++i) {
        const uintptr_t b = (uintptr_t)g_regions[i].base;
        if (v >= b && v < b + g_regions[i].size) {
            return true;
        }
    }
    return false;
}

// Compares a page of `r` held in `a` against `b` (null = zero), outside the exclusions.
void compare_page(const Region& r, uint32_t page, const uint8_t* a, const uint8_t* b, VerifyResult& out)
{
    if (r.name && std::strcmp(r.name, "Temp") == 0) {
        return;   // per-frame scratch: restored, not compared
    }
    static const uint8_t zero[kPage] = {};
    const uint8_t* x = a ? a : zero;
    const uint8_t* y = b ? b : zero;
    ++out.pages_checked;
    if (std::memcmp(x, y, kPage) == 0) {
        return;
    }
    const uintptr_t pb = (uintptr_t)r.base + (size_t)page * kPage;
    uint32_t differing = 0;
    uintptr_t first = 0;
    for (size_t i = 0; i < kPage; ++i) {
        if (x[i] != y[i]) {
            const size_t w = i & ~(size_t)3;
            uint32_t vx, vy;
            std::memcpy(&vx, x + w, 4);
            std::memcpy(&vy, y + w, 4);
            if (heap_pointer(vx) && heap_pointer(vy)) {
                continue;
            }
        }
        if (x[i] != y[i] && (r.excluded[page] == 0 || !byte_excluded(pb + i)) && !in_lock(pb + i)) {
            if (!differing) {
                first = pb + i;
            }
            ++differing;
        }
    }
    if (differing) {
        ++out.pages_differing;
        note_mismatch(out, first, differing, r.name, &r);
    }
}

// While the Sound heap is rolled back, the sound thread must not be inside the sound system's state: every lock in the
// sound system's objects is taken (all or none, retried, so no lock order can deadlock) around a save or a load.
struct SoundLocks {
    LPCRITICAL_SECTION held[32];
    int n = 0;
    bool take()
    {
        if (g_sound_blocks.empty()) {
            return true;
        }
        LPCRITICAL_SECTION wanted[32];
        int count = 0;
        AcquireSRWLockShared(&g_locks_guard);
        for (const auto& block : g_sound_blocks) {
            for_locks_in(block.first, block.second, [&](uintptr_t lock) {
                if (lock >= block.first && lock + kLockBytes <= block.second && count < 32) {
                    wanted[count++] = (LPCRITICAL_SECTION)lock;
                }
            });
        }
        ReleaseSRWLockShared(&g_locks_guard);
        const double deadline = now_ms() + 200.0;
        for (;;) {
            n = 0;
            for (int i = 0; i < count; ++i) {
                if (!TryEnterCriticalSection(wanted[i])) {
                    break;
                }
                held[n++] = wanted[i];
            }
            if (n == count) {
                return true;
            }
            release();
            if (now_ms() > deadline) {
                return false;
            }
            SwitchToThread();
        }
    }
    void release()
    {
        while (n > 0) {
            LeaveCriticalSection(held[--n]);
        }
    }
    ~SoundLocks()
    {
        release();
    }
};

bool in_lock(uintptr_t a)
{
    bool inside = false;
    AcquireSRWLockShared(&g_locks_guard);
    for_locks_in(a, a + 1, [&](uintptr_t lock) {
        inside = inside || (a >= lock && a < lock + kLockBytes);
    });
    ReleaseSRWLockShared(&g_locks_guard);
    return inside;
}

// GPU particle blocks (sub_AA82C0: 832 bytes each). Effect generators of particle type 8 hold one at Generator +0xD8
// (uEffectVFR::Generator::AllocMemory, 0x9DD73B), the uEm005 emitters at +0xAC (sub_B1A920, 0xB1A977). The blocks belong
// to the GPU particle pool (sDevil4Main +0x10378, its list at +0x28), which the snapshot leaves out with the renderer's
// objects, and come from the pool's allocator (off_E145A0) in memory no rewind touches; the generators are rewound. A
// generator lets go of its block by setting the block's +0x28 (0x9DDA8D, 0xAEA5E3), and the pool deletes such blocks in
// its pass at the frame's start (sub_AA8390, 0xAA83A0). So a load could bring back a generator whose block the pool had
// deleted since: its next writes went into whatever had the memory (an AfterImage copy's material array, read by
// uModel::setupLitPass 0x9F591C). Each release and allocation made by the synced world is numbered and every save keeps
// the count:
//   - a released block is stamped with its number and the pool keeps it until no kept frame is older than the release;
//   - load(frame) undoes what came after that frame's save, newest first: an undone release clears its stamp (the
//     generator holds the block again), an undone allocation releases its block (nothing holds it any more).
// Blocks of the local world's generators, and ones let go inside a local_world::Scope, are left to the game. All five
// hooks or none: a stamp the pool's own test deleted at once would leave a load writing into a freed block.
namespace gpu_blocks {
constexpr uintptr_t kAllocEffect = 0x009DD73B, kAllocEm005 = 0x00B1A977;   // call sub_AA82C0
constexpr uintptr_t kReleaseEffect = 0x009DDA8D, kReleaseEm005 = 0x00AEA5E3;   // mov dword ptr [eax+28h], 1
constexpr uintptr_t kDeletePass = 0x00AA83A0;   // cmp [ecx+28h], ebp; mov edi, [ecx+10h]; jz 0xAA83C9
constexpr uint32_t kReleased = 0x28;

struct Event {
    uintptr_t block;
    uint32_t seq;
    bool alloc;
};
SRWLOCK g_lock = SRWLOCK_INIT;
std::deque<Event> g_events;                       // in number order
uint32_t g_seq = 1;                               // numbers start at 2: the game's own release writes 1
bool g_hooked = false;
std::atomic<bool> g_tracking{false};
std::atomic<uint32_t> g_oldest{0xFFFFFFFFu};      // the oldest kept save's count: releases up to it are final
int g_logged = 0;
std::unique_ptr<FunctionHook> g_hooks[5];
uintptr_t g_alloc_fn = 0x00AA82C0;
uintptr_t g_alloc_effect_next = kAllocEffect + 5, g_alloc_em005_next = kAllocEm005 + 5;
uintptr_t g_release_effect_next = kReleaseEffect + 7, g_release_em005_next = kReleaseEm005 + 7;
uintptr_t g_delete_next = 0x00AA83A8, g_keep_next = 0x00AA83C9;

bool synced_owner(uintptr_t owner)
{
    return g_tracking.load(std::memory_order_relaxed) && !local_world::contains(owner) && !local_world::in_scope();
}

void __stdcall note_alloc(uintptr_t block, uintptr_t owner)
{
    if (!block || !synced_owner(owner)) {
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    g_events.push_back({block, ++g_seq, true});
    ReleaseSRWLockExclusive(&g_lock);
}

void __stdcall note_release(uintptr_t block, uintptr_t owner)
{
    uint32_t stamp = 1;
    if (synced_owner(owner)) {
        AcquireSRWLockExclusive(&g_lock);
        stamp = ++g_seq;
        g_events.push_back({block, stamp, false});
        ReleaseSRWLockExclusive(&g_lock);
    }
    *(uint32_t*)(block + kReleased) = stamp;
}

// the pool's pass, for a released block: may it delete it now
bool __stdcall deletable(uintptr_t block)
{
    const uint32_t stamp = *(const uint32_t*)(block + kReleased);
    if (stamp != 1 && g_tracking.load(std::memory_order_relaxed) && stamp > g_oldest.load(std::memory_order_relaxed)) {
        return false;
    }
    AcquireSRWLockExclusive(&g_lock);
    for (auto it = g_events.begin(); it != g_events.end();) {
        it = it->block == block ? g_events.erase(it) : it + 1;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return true;
}

__declspec(naked) void alloc_effect_detour()
{
    __asm {
        call dword ptr [g_alloc_fn]   // as the game called it: eax = the pool, the count pushed (sub_AA82C0 pops it)
        pushad
        push esi                      // the generator
        push eax                      // its block, 0 when the pool is full
        call note_alloc
        popad
        jmp dword ptr [g_alloc_effect_next]
    }
}

__declspec(naked) void alloc_em005_detour()
{
    __asm {
        call dword ptr [g_alloc_fn]
        pushad
        push esi                      // the emitter
        push eax
        call note_alloc
        popad
        jmp dword ptr [g_alloc_em005_next]
    }
}

__declspec(naked) void release_effect_detour()
{
    __asm {
        pushad
        push esi                      // the generator
        push eax                      // its block
        call note_release
        popad
        jmp dword ptr [g_release_effect_next]
    }
}

__declspec(naked) void release_em005_detour()
{
    __asm {
        pushad
        push esi                      // the emitter
        push eax
        call note_release
        popad
        jmp dword ptr [g_release_em005_next]
    }
}

__declspec(naked) void delete_pass_detour()
{
    __asm {
        mov edi, [ecx+0x10]           // the next block, as the original
        cmp dword ptr [ecx+0x28], 0
        je keep
        pushad
        push ecx
        call deletable
        test al, al
        popad                         // leaves the flags
        jz keep
        jmp dword ptr [g_delete_next]
    keep:
        jmp dword ptr [g_keep_next]
    }
}

bool calls_alloc(uintptr_t at)
{
    return *(const uint8_t*)at == 0xE8 && at + 5 + *(const int32_t*)(at + 1) == g_alloc_fn;
}

bool sets_released(uintptr_t at)
{
    static const uint8_t kBytes[] = {0xC7, 0x40, 0x28, 0x01, 0x00, 0x00, 0x00};
    return std::memcmp((const void*)at, kBytes, sizeof kBytes) == 0;
}

// Main.cpp startup, through install_early: before the game's threads run the effects
void install()
{
    if (test_switch("DMC4_NO_GPU_BLOCKS")) {   // test: the GPU particle blocks without the journal
        return;
    }
    static const uint8_t kPass[] = {0x39, 0x69, 0x28, 0x8B, 0x79, 0x10, 0x74, 0x21};
    if (g_hooked || !calls_alloc(kAllocEffect) || !calls_alloc(kAllocEm005) || !sets_released(kReleaseEffect)
        || !sets_released(kReleaseEm005) || std::memcmp((const void*)kDeletePass, kPass, sizeof kPass) != 0) {
        return;
    }
    const struct {
        uintptr_t at;
        void (*detour)();
    } sites[] = {
        {kDeletePass, &delete_pass_detour},
        {kAllocEffect, &alloc_effect_detour},
        {kAllocEm005, &alloc_em005_detour},
        {kReleaseEffect, &release_effect_detour},
        {kReleaseEm005, &release_em005_detour},
    };
    bool ok = true;
    for (int i = 0; i < 5 && ok; ++i) {
        g_hooks[i] = std::make_unique<FunctionHook>(sites[i].at, (uintptr_t)sites[i].detour);
        ok = g_hooks[i]->create();
    }
    if (!ok) {
        for (auto& hook : g_hooks) {
            if (hook) {
                hook->remove();
                hook.reset();
            }
        }
        return;
    }
    g_hooked = true;
}

void start()
{
    AcquireSRWLockExclusive(&g_lock);
    g_events.clear();
    g_oldest.store(0xFFFFFFFFu);
    g_tracking.store(g_hooked);
    ReleaseSRWLockExclusive(&g_lock);
}

void stop()
{
    AcquireSRWLockExclusive(&g_lock);
    g_tracking.store(false);
    g_events.clear();
    g_oldest.store(0xFFFFFFFFu);
    ReleaseSRWLockExclusive(&g_lock);
}

uint32_t mark()
{
    AcquireSRWLockShared(&g_lock);
    const uint32_t seq = g_seq;
    ReleaseSRWLockShared(&g_lock);
    return seq;
}

void set_oldest(uint32_t mark)
{
    AcquireSRWLockExclusive(&g_lock);
    g_oldest.store(mark);
    while (!g_events.empty() && g_events.front().seq <= mark) {
        g_events.pop_front();
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void undo_after(uint32_t mark, int frame)
{
    uint32_t releases = 0, allocs = 0;
    AcquireSRWLockExclusive(&g_lock);
    while (!g_events.empty() && g_events.back().seq > mark) {
        const Event e = g_events.back();
        g_events.pop_back();
        uint32_t& word = *(uint32_t*)(e.block + kReleased);
        if (e.alloc) {
            word = 1;
            ++allocs;
        } else if (word == e.seq) {
            word = 0;
            ++releases;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if ((releases || allocs) && g_logged < 20) {
        ++g_logged;
        if (FILE* f = std::fopen("netplay_probe.log", "a")) {   // diagnostics
            std::fprintf(f, "gpu blocks: load f%d gave back %u released, let go of %u made since\n", frame, releases, allocs);
            std::fclose(f);
        }
    }
}
} // namespace gpu_blocks

// Dependency references. A resource's load takes a reference on each file it uses (rEffectList::load 0xA3B6F0 ->
// sub_A3DD10 -> sResource::create for its .ean, textures, models), and that reference lives as long as the resource.
// A file the undone ticks asked for stays loaded after a load (nothing frees a resource then), but restore_counts put
// the files it uses back to their counts at the save, without its references: each came out one short, and once the
// hold came off (the room change ends the session) and the old room let go of its own, the file was freed under the
// resource still using it (an effect's animation table read at 0x97C0B0 / 0x9780DD, a texture at 0xA37B71, both in the
// next room). sResource::create called inside another resource's load (one of the loaders' vtable +0x20 calls below is
// on the stack) is such a reference: it is added to the resource's count in every kept frame, so a load keeps it. A
// stale return address in a caller's locals can only add one too many: that file stays loaded, nothing else.
namespace dep_refs {
constexpr uintptr_t kCreate = 0x008DF530;        // sResource::create: eax = sResource, dti, path, mode; retn 0Ch
constexpr uintptr_t kLoadReturns[] = {
    0x008DDD93,   // sResource::loaderHandler (the loader thread)
    0x008DF4FE,   // sub_8DF380 (an archive's files)
    0x008DFACD,   // sResource::create_file_load
    0x008E0162,   // sResource::decodeProc
    0x008E18A8,   // sub_8E17B0
};

SRWLOCK g_lock = SRWLOCK_INIT;
std::vector<uintptr_t> g_pending;
std::atomic<bool> g_on{false};
uint32_t g_added = 0;
std::unique_ptr<FunctionHook> g_create_hook;
uintptr_t g_create_original = 0;

bool inside_load()
{
    const uintptr_t* sp = (const uintptr_t*)_AddressOfReturnAddress();
    const uintptr_t top = (uintptr_t)__readfsdword(4);   // the thread's stack base
    for (int i = 0; i < 2048 && (uintptr_t)(sp + i + 1) <= top; ++i) {
        const uintptr_t v = sp[i];
        if (v < kLoadReturns[0] || v > kLoadReturns[4]) {
            continue;
        }
        for (uintptr_t ret : kLoadReturns) {
            if (v == ret) {
                return true;
            }
        }
    }
    return false;
}

void __stdcall created(uintptr_t resource)
{
    if (!resource || !g_on.load(std::memory_order_relaxed) || !inside_load()) {
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    g_pending.push_back(resource);
    ReleaseSRWLockExclusive(&g_lock);
}

__declspec(naked) void create_detour()
{
    __asm {
        push dword ptr [esp+0x0C]     // mode
        push dword ptr [esp+0x0C]     // path
        push dword ptr [esp+0x0C]     // dti
        call dword ptr [g_create_original]   // eax = the sResource, as called; pops its three
        pushad
        push eax
        call created
        popad
        ret 0x0C
    }
}

void install()
{
    if (test_switch("DMC4_NO_DEP_REFS")) {   // test: loads' references not kept
        return;
    }
    static const uint8_t kEntry[] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};
    if (g_create_hook || std::memcmp((const void*)kCreate, kEntry, sizeof kEntry) != 0) {
        return;
    }
    g_create_hook = std::make_unique<FunctionHook>(kCreate, (uintptr_t)&create_detour);
    g_create_original = (uintptr_t)g_create_hook->get_original();
    if (!g_create_original || !g_create_hook->create()) {
        g_create_hook->remove();
        g_create_hook.reset();
        g_create_original = 0;
    }
}

void set_on(bool on)
{
    AcquireSRWLockExclusive(&g_lock);
    g_pending.clear();
    g_on.store(on && g_create_hook != nullptr);
    ReleaseSRWLockExclusive(&g_lock);
    if (!on && g_added) {
        if (FILE* f = std::fopen("netplay_probe.log", "a")) {   // diagnostics
            std::fprintf(f, "dependency references kept through loads: %u\n", g_added);
            std::fclose(f);
        }
    }
    g_added = 0;
}

// game thread, before a save or a load uses the records: the references taken since go into every frame kept
void apply(std::deque<Record>& records)
{
    std::vector<uintptr_t> taken;
    AcquireSRWLockExclusive(&g_lock);
    taken.swap(g_pending);
    ReleaseSRWLockExclusive(&g_lock);
    if (taken.empty()) {
        return;
    }
    std::unordered_map<uintptr_t, int32_t> more;
    for (uintptr_t r : taken) {
        ++more[r];
    }
    for (Record& rec : records) {
        for (auto& [r, count] : rec.resources) {
            const auto it = more.find(r);
            if (it != more.end()) {
                count += it->second;
            }
        }
    }
    g_added += (uint32_t)taken.size();
}
} // namespace dep_refs

} // namespace

void install_early()
{
    if (g_installed) {
        return;
    }
    // the netplay harness's page observer redirects the same cell
    if (utility::check_argument("-netplay-page-watch")) {
        fail("left to the harness's page observer");
        return;
    }
    g_locks = new std::set<uintptr_t>();
    if (!redirect_cell(kInitLockCell, "InitializeCriticalSection", (void*)&snap_init_lock, (void**)&g_real_init_lock)
        || !redirect_cell(kDeleteLockCell, "DeleteCriticalSection", (void*)&snap_delete_lock, (void**)&g_real_delete_lock)) {
        fail("the critical section import cells do not hold the kernel's functions");
        return;
    }
    DWORD* cell = (DWORD*)kVirtualAllocCell;
    const HMODULE k32 = GetModuleHandleA("kernel32.dll");
    const HMODULE kbase = GetModuleHandleA("KernelBase.dll");
    const DWORD real = k32 ? (DWORD)(uintptr_t)GetProcAddress(k32, "VirtualAlloc") : 0;
    const DWORD base_real = kbase ? (DWORD)(uintptr_t)GetProcAddress(kbase, "VirtualAlloc") : 0;
    if (*cell == 0 || (*cell != real && *cell != base_real)) {
        fail("the VirtualAlloc import cell does not hold VirtualAlloc");
        return;
    }
    g_real_virtual_alloc = (VirtualAllocFn)(uintptr_t)*cell;
    DWORD old = 0;
    if (!VirtualProtect(cell, sizeof(DWORD), PAGE_READWRITE, &old)) {
        fail("VirtualProtect on the import cell failed");
        return;
    }
    *cell = (DWORD)(uintptr_t)&snap_virtual_alloc;
    VirtualProtect(cell, sizeof(DWORD), old, &old);
    g_installed = true;
    gpu_blocks::install();
    dep_refs::install();
}

bool available()
{
    return g_installed && g_region_count > 0;
}

bool active()
{
    return g_active;
}

void set_included(int heap, bool on)
{
    if (g_active || heap < 0 || heap >= g_region_count) {
        return;
    }
    bind();
    g_regions[heap].include = on && g_regions[heap].allocator != 0;
    refresh_stats();
}

void set_optional_heaps(bool resource, bool sound)
{
    if (g_active) {
        return;
    }
    g_with_resource = resource;
    g_with_sound = sound;
    g_bound = false;
}

void set_track_data(bool on)
{
    g_track_data = on;
    if (!on) {
        g_data_copy.clear();
    }
}

void heap_span(uintptr_t& lowest, uintptr_t& highest)
{
    lowest = ~(uintptr_t)0;
    highest = 0;
    for (int i = 0; i < g_region_count; ++i) {
        lowest = std::min(lowest, (uintptr_t)g_regions[i].base);
        highest = std::max(highest, (uintptr_t)g_regions[i].base + g_regions[i].size);
    }
}

uintptr_t traced_resource()
{
    return g_traced;
}

bool resource_live(uintptr_t resource)
{
    bool live = false;
    for_resources([&](uintptr_t r) { live |= r == resource; });
    return live;
}

const char* locate(uintptr_t address, uintptr_t& block, uint32_t& block_bytes)
{
    block = 0;
    block_bytes = 0;
    for (int i = 0; i < g_region_count; ++i) {
        const Region& r = g_regions[i];
        if (address >= (uintptr_t)r.base && address < (uintptr_t)r.base + r.size) {
            find_block(r, address, block, block_bytes);
            return r.name;
        }
    }
    return nullptr;
}

void describe(uintptr_t a, char* out, size_t n)
{
    for (int i = 0; i < g_region_count; ++i) {
        const Region& r = g_regions[i];
        if (a < (uintptr_t)r.base || a >= (uintptr_t)r.base + r.size) {
            continue;
        }
        const size_t page = (a - (uintptr_t)r.base) / kPage;
        bool lock = false;
        AcquireSRWLockShared(&g_locks_guard);
        for_locks_in(a, a + 4, [&](uintptr_t) { lock = true; });
        ReleaseSRWLockShared(&g_locks_guard);
        snprintf(out, n, "%s%s page %u: excluded %d, byte excluded %d, lock %d, shadow %d", r.name, r.include ? "" : " (not restored)",
            (unsigned)page, page < r.excluded.size() ? r.excluded[page] : -1, (int)byte_excluded(a), (int)lock,
            page < r.shadow.size() ? (r.shadow[page] != nullptr) : -1);
        return;
    }
    snprintf(out, n, "in no heap");
}

uintptr_t region_base(const char* name)
{
    for (int i = 0; i < g_region_count; ++i) {
        if (std::strcmp(g_regions[i].name, name) == 0) {
            return (uintptr_t)g_regions[i].base;
        }
    }
    return 0;
}

bool begin(int max_records)
{
    local_world::set_scope_watch(&local_refs_enter, &local_refs_exit);
    if (g_active) {
        end();
    }
    g_stats.last_error = "";
    if (!available()) {
        fail(g_installed ? "no heap was made under write watch" : "not installed");
        refresh_stats();
        return false;
    }
    bind();
    build_exclusions();
    build_blob_layout();
    size_t largest = 0;
    for (int i = 0; i < g_region_count; ++i) {
        largest = std::max(largest, g_regions[i].pages);
    }
    g_watch.assign(largest + 1, nullptr);
    const double begin_t0 = now_ms();
    uint32_t earlier_pages = 0;
    for (int i = 0; i < g_region_count; ++i) {
        Region& r = g_regions[i];
        r.shadow.clear();
        r.shadow_pages = 0;
        r.last_dirty = r.max_dirty = 0;
        if (!r.include) {
            continue;
        }
        r.shadow.assign(r.pages, nullptr);
        if (r.written.size() != r.pages) {
            r.written.assign(r.pages, 0);
        }
        r.scan_end = 0;
        r.scan_ms = 0.0;
        r.scan_pages = 0;
        // the pages written since the watch was last reset: on the first begin every page the game ever wrote, later
        // only what changed since the last session's last save (copied below with the rest of the written pages)
        const size_t n = collect_dirty(r);
        for (size_t k = 0; k < n; ++k) {
            const uint32_t page = (uint32_t)(((uint8_t*)g_watch[k] - r.base) / kPage);
            r.written[page] = 1;
            if (r.excluded[page] == 2) {
                continue;
            }
            uint8_t* copy = pool_get();
            if (!copy) {
                fail("out of memory for the shadow");
                end();
                return false;
            }
            std::memcpy(copy, g_watch[k], kPage);
            r.shadow[page] = copy;
            ++r.shadow_pages;
        }
        // pages written before that (an earlier session's): a page without a copy is put back as zeros by a rewind
        for (uint32_t page = 0; page < (uint32_t)r.pages; ++page) {
            if (r.shadow[page] || !r.written[page] || r.excluded[page] == 2) {
                continue;
            }
            uint8_t* copy = pool_get();
            if (!copy) {
                fail("out of memory for the shadow");
                end();
                return false;
            }
            std::memcpy(copy, r.base + (size_t)page * kPage, kPage);
            r.shadow[page] = copy;
            ++r.shadow_pages;
            ++earlier_pages;
        }
    }
    // diagnostics: how far each kept heap's blocks reach (MtHeapAllocator blocks: +4 next, +16 used units, +20 free units
    // after them; new blocks are cut from the start of a free tail, so the heap fills from its base)
    static bool extents_logged = false;   // the process's first session only
    if (FILE* f = extents_logged ? nullptr : std::fopen("netplay_probe.log", "a")) {
        extents_logged = true;
        for (int i = 0; i < g_region_count; ++i) {
            const Region& r = g_regions[i];
            if (!r.include) {
                continue;
            }
            const uintptr_t base = (uintptr_t)r.base, end = base + r.size;
            uintptr_t top = base;
            uint32_t blocks = 0, written_pages = 0;
            for (uintptr_t h = base; h >= base && h < end && blocks < 4000000; ++blocks) {
                top = std::max<uintptr_t>(top, h + (uintptr_t)*(const uint32_t*)(h + 16) * 16);
                const uintptr_t next = *(const uintptr_t*)(h + 4);
                if (next <= h) {
                    break;
                }
                h = next;
            }
            uint32_t highest_written = 0;
            for (uint32_t page = 0; page < (uint32_t)r.pages; ++page) {
                if (r.written[page]) {
                    ++written_pages;
                    highest_written = page;
                }
            }
            const uintptr_t by_bins = allocator_top(r);
            std::fprintf(f, "heap %s: %.1f MB, %.1f MB in use, blocks reach %.1f MB (%u blocks; the allocator's top %s%.1f MB), "
                "%u pages written up to %.1f MB\n",
                r.name ? r.name : "?", r.size / 1048576.0, r.allocator ? *(const uint32_t*)(r.allocator + 4) / 1048576.0 : 0.0,
                (top - base) / 1048576.0, blocks, by_bins ? "" : "not found, ", by_bins ? (by_bins - base) / 1048576.0 : 0.0,
                written_pages, (highest_written + 1) * (double)kPage / 1048576.0);
        }
        std::fclose(f);
    }
    if (earlier_pages) {
        if (FILE* f = std::fopen("netplay_probe.log", "a")) {   // diagnostics
            std::fprintf(f, "heap snapshot: %u pages written in an earlier session copied too (%.1f ms for the shadow)\n",
                earlier_pages, now_ms() - begin_t0);
            std::fclose(f);
        }
    }
    g_held.clear();
    g_records.clear();
    g_max_records = (size_t)std::max(2, max_records);
    g_direct_allocs = 0;
    g_stats.saves = g_stats.loads = g_stats.repeat_saves = 0;
    g_stats.max_save_ms = g_stats.max_load_ms = 0.0f;
    g_active = true;
    gpu_blocks::start();
    dep_refs::set_on(true);
    refresh_stats();
    return true;
}

void local_refs_enter()
{
    g_scope_open = g_active;
    if (!g_scope_open) {
        return;
    }
    ResourceLock lock;
    g_scope_counts.clear();
    for_resources([&](uintptr_t r) { g_scope_counts[r] = *(const int32_t*)(r + kResourceCount); });
}

void local_refs_exit()
{
    if (!g_scope_open || !g_active) {
        g_scope_open = false;
        return;
    }
    g_scope_open = false;
    ResourceLock lock;
    std::vector<std::pair<uintptr_t, int32_t>> changed;
    for_resources([&](uintptr_t r) {
        const auto it = g_scope_counts.find(r);
        if (it != g_scope_counts.end()) {   // one made in the scope isn't in any older frame: loads leave it alone
            const int32_t delta = *(const int32_t*)(r + kResourceCount) - it->second;
            if (delta) {
                changed.emplace_back(r, delta);
            }
        }
    });
    for (Record& rec : g_records) {
        for (auto& [r, count] : rec.resources) {
            for (const auto& [cr, delta] : changed) {
                if (cr == r) {
                    count += delta;
                }
            }
        }
    }
}

void end()
{
    if (g_active) {
        release_hold();
    }
    g_first_seen.clear();
    g_left_by_rewind.clear();
    verify_clear();
    g_records.clear();
    for (int i = 0; i < g_region_count; ++i) {
        g_regions[i].shadow.clear();
        g_regions[i].shadow.shrink_to_fit();
        g_regions[i].shadow_pages = 0;
    }
    pool_release();
    g_data_copy.clear();
    g_data_copy.shrink_to_fit();
    g_active = false;
    gpu_blocks::stop();
    dep_refs::set_on(false);
    refresh_stats();
}

void set_max_records(int max_records)
{
    g_max_records = (size_t)std::max(2, max_records);
}

bool has_frame(int frame)
{
    for (const Record& rec : g_records) {
        if (rec.frame == frame) {
            return true;
        }
    }
    return false;
}

bool block_bytes(uintptr_t block, uint32_t& bytes)
{
    uintptr_t b = 0, e = 0;
    if (!block_range(block, b, e) || b != block) {
        return false;
    }
    bytes = (uint32_t)(e - b);
    return true;
}

bool in_heap(uintptr_t address)
{
    for (int i = 0; i < g_region_count; ++i) {
        const Region& r = g_regions[i];
        if (address >= (uintptr_t)r.base && address < (uintptr_t)r.base + r.size) {
            return true;
        }
    }
    return false;
}

bool read_at(int frame, uintptr_t address, void* out, size_t bytes)
{
    if (!g_active || !has_frame(frame)) {
        return false;
    }
    uint8_t* dst = (uint8_t*)out;
    while (bytes) {
        int ri = -1;
        for (int i = 0; i < g_region_count; ++i) {
            const Region& r = g_regions[i];
            if (address >= (uintptr_t)r.base && address < (uintptr_t)r.base + r.size) {
                ri = i;
                break;
            }
        }
        if (ri < 0 || !g_regions[ri].include) {
            return false;
        }
        const Region& r = g_regions[ri];
        const size_t off = address - (uintptr_t)r.base;
        const uint32_t page = (uint32_t)(off / kPage);
        const size_t in_page = off % kPage;
        const size_t n = std::min(bytes, kPage - in_page);
        // the page as that save left it: the copy the first later save took before its writes, else the newest save's
        const uint8_t* src = r.shadow[page];
        bool found = false;
        if (r.excluded[page] == 2) {
            src = r.base + (size_t)page * kPage;   // never kept: as it is now
            found = true;
        }
        for (auto rec = g_records.begin(); !found && rec != g_records.end(); ++rec) {
            if (rec->frame <= frame) {
                continue;
            }
            for (const UndoEntry& e : rec->undo) {
                if (e.region == (uint16_t)ri && e.page == page) {
                    src = e.old;
                    found = true;
                    break;
                }
            }
        }
        if (src) {
            std::memcpy(dst, src + in_page, n);
        } else {
            std::memset(dst, 0, n);
        }
        dst += n;
        address += n;
        bytes -= n;
    }
    return true;
}

bool save(int frame)
{
    if (!g_active) {
        return false;
    }
    // GekkoNet's health, checksum and replay captures save the frame it just saved again: the pages
    // already hold it (a rewind always loads before saving older frames)
    if (!g_records.empty() && frame <= g_records.back().frame) {
        ++g_stats.repeat_saves;
        return true;
    }
    dep_refs::apply(g_records);
    const double t0 = now_ms();
    SoundLocks sound;
    if (!sound.take()) {
        fail("the sound system kept its locks");
        return false;
    }
    double* part = g_stats.save_part_ms;
    double t = now_ms();
    part[0] += t - t0;
    const auto lap = [&](int k) {
        const double now = now_ms();
        part[k] += now - t;
        t = now;
    };
    Record rec;
    rec.frame = frame;
    for (int i = 0; i < g_region_count; ++i) {
        Region& r = g_regions[i];
        if (!r.include) {
            continue;   // not scanned: a scan walks the whole region (0.65 ms a save for these), and nothing needs it
        }
        const double scan_t0 = now_ms();
        const size_t n = collect_dirty_to_top(r);
        r.scan_ms += now_ms() - scan_t0;
        r.scan_pages += n;
        r.last_dirty = (uint32_t)n;
        r.max_dirty = std::max(r.max_dirty, r.last_dirty);
        lap(2);
        for (size_t k = 0; k < n; ++k) {
            const uint32_t page = (uint32_t)(((uint8_t*)g_watch[k] - r.base) / kPage);
            r.written[page] = 1;
            if (r.excluded[page] == 2) {
                continue;
            }
            uint8_t* copy = pool_get();
            if (!copy) {
                fail("out of memory for a save");
                return false;
            }
            std::memcpy(copy, g_watch[k], kPage);
            if (!r.shadow[page]) {
                ++r.shadow_pages;
            }
            rec.undo.push_back({(uint16_t)i, page, r.shadow[page]});
            r.shadow[page] = copy;
        }
        lap(3);
    }
    capture_blobs(rec.blobs);
    lap(4);
    hold_and_record(rec.resources, frame, g_records.empty() ? frame : g_records.front().frame);
    lap(5);
    rollback::capture(rec.mods);
    if (!g_with_sound) {
        record_sound_units(rec.sound_units);
    }
    rec.gpu_mark = gpu_blocks::mark();
    if (g_track_data) {
        g_data_copy.resize(kDataEnd - kDataBegin);
        std::memcpy(g_data_copy.data(), (const void*)kDataBegin, kDataEnd - kDataBegin);
    }
    g_records.push_back(std::move(rec));
    while (g_records.size() > g_max_records && !g_verifying) {
        drop_oldest();
    }
    gpu_blocks::set_oldest(g_records.front().gpu_mark);
    lap(6);
    const float ms = (float)(now_ms() - t0);
    ++g_stats.saves;
    g_stats.last_save_ms = ms;
    g_stats.max_save_ms = std::max(g_stats.max_save_ms, ms);
    refresh_stats();
    return true;
}

bool load(int frame)
{
    if (!g_active) {
        return false;
    }
    if (!has_frame(frame)) {
        fail("load of a frame that is no longer kept");
        return false;
    }
    dep_refs::apply(g_records);
    const double t0 = now_ms();
    SoundLocks sound;
    if (!sound.take()) {
        fail("the sound system kept its locks");
        return false;
    }
    uint32_t pages = 0;
    // pages written after the newest save go back to it
    for (int i = 0; i < g_region_count; ++i) {
        Region& r = g_regions[i];
        if (!r.include) {
            continue;
        }
        const size_t n = collect_dirty_to_top(r);
        for (size_t k = 0; k < n; ++k) {
            const uint32_t page = (uint32_t)(((uint8_t*)g_watch[k] - r.base) / kPage);
            r.written[page] = 1;
            restore_page(r, page, r.shadow[page]);
            ++pages;
        }
    }
    // then every newer frame is undone, newest first
    while (g_records.back().frame > frame) {
        Record& rec = g_records.back();
        for (auto it = rec.undo.rbegin(); it != rec.undo.rend(); ++it) {
            Region& r = g_regions[it->region];
            restore_page(r, it->page, it->old);
            pool_put(r.shadow[it->page]);
            r.shadow[it->page] = it->old;
            if (!it->old) {
                --r.shadow_pages;
            }
            ++pages;
        }
        g_records.pop_back();
    }
    gpu_blocks::undo_after(g_records.back().gpu_mark, frame);
    apply_blobs(g_records.back().blobs);
    restore_counts(g_records.back().resources);
    if (trace_new_resources()) {
        ResourceLock lock;
        std::unordered_set<uintptr_t> live;
        for_resources([&](uintptr_t r) { live.insert(r); });
        for (auto it = g_first_seen.begin(); it != g_first_seen.end();) {
            if (!live.count(it->first)) {
                it = g_first_seen.erase(it);
                continue;
            }
            if (it->second > frame && !g_left_by_rewind.count(it->first)) {
                // its count is what the undone ticks left it (no save of the loaded frame has it)
                g_left_by_rewind[it->first] = {it->second, *(const int32_t*)(it->first + kResourceCount) - kHold};
                trace_resource_line("left by a load", it->first, frame, it->second);
            }
            ++it;
        }
    }
    if (!g_with_sound) {
        drop_new_sound_units(g_records.back().sound_units);
    }
    rollback::apply(g_records.back().mods);
    // the restore itself was watched
    for (int i = 0; i < g_region_count; ++i) {
        if (g_regions[i].include) {
            ResetWriteWatch(g_regions[i].base, g_regions[i].size);
        }
    }
    const float ms = (float)(now_ms() - t0);
    ++g_stats.loads;
    g_stats.last_load_ms = ms;
    g_stats.max_load_ms = std::max(g_stats.max_load_ms, ms);
    g_stats.last_load_pages = pages;
    refresh_stats();
    return true;
}

const Stats& stats()
{
    if (!g_active) {
        refresh_stats();
    }
    return g_stats;
}

bool verify_begin(int frame)
{
    verify_clear();
    if (!g_active || g_records.empty() || !has_frame(frame)) {
        return false;
    }
    g_verify_frame = frame;
    g_verify_newest = g_records.back().frame;
    for (const Record& rec : g_records) {
        if (rec.frame <= frame) {
            continue;
        }
        for (const UndoEntry& e : rec.undo) {
            const uint64_t key = key_of(e.region, e.page);
            if (!g_ref_keys.insert(key).second) {
                continue;
            }
            const uint8_t* current = g_regions[e.region].shadow[e.page];
            uint8_t* copy = nullptr;
            if (current) {
                copy = pool_get();
                if (!copy) {
                    verify_clear();
                    return false;
                }
                std::memcpy(copy, current, kPage);
            }
            g_ref_pages.push_back({e.region, e.page, copy});
        }
    }
    g_ref_blobs = g_records.back().blobs;
    g_ref_data = g_data_copy;
    g_verifying = true;
    return true;
}

bool verify_end(VerifyResult& out)
{
    out = VerifyResult{};
    if (!g_verifying || g_records.empty() || g_records.back().frame != g_verify_newest) {
        verify_clear();
        return false;
    }
    // pages the original run wrote after the rewind point: they must hold what they held
    for (const RefPage& ref : g_ref_pages) {
        const Region& r = g_regions[ref.region];
        compare_page(r, ref.page, r.shadow[ref.page], ref.copy, out);
    }
    // pages only the re-run wrote: the original left them as they were at the rewind point
    std::unordered_set<uint64_t> seen;
    for (const Record& rec : g_records) {
        if (rec.frame <= g_verify_frame) {
            continue;
        }
        for (const UndoEntry& e : rec.undo) {
            const uint64_t key = key_of(e.region, e.page);
            if (g_ref_keys.count(key) || !seen.insert(key).second) {
                continue;
            }
            const Region& r = g_regions[e.region];
            compare_page(r, e.page, r.shadow[e.page], e.old, out);
        }
    }
    // allocator objects (the lock excluded) and restored .data ranges
    const std::vector<uint8_t>& now = g_records.back().blobs;
    size_t off = 0;
    for (const BlobPart& part : g_blob_parts) {
        uint32_t differing = 0;
        uintptr_t first = 0;
        for (size_t i = 0; i < part.bytes; ++i) {
            if (i >= part.skip_begin && i < part.skip_end) {
                continue;
            }
            if (now[off + i] != g_ref_blobs[off + i]) {
                if (!differing) {
                    first = part.address + i;
                }
                ++differing;
            }
        }
        if (differing) {
            ++out.pages_differing;
            note_mismatch(out, first, differing, part.where);
        }
        off += part.bytes;
    }
    // .data outside the restored ranges: reported, not restored
    if (!g_ref_data.empty() && g_ref_data.size() == g_data_copy.size()) {
        auto restored = [](uintptr_t a) {
            for (const DataRange& range : kDataRanges) {
                if (a >= range.address && a < range.address + range.bytes) {
                    return true;
                }
            }
            return false;
        };
        uintptr_t run_begin = 0;
        uint32_t run_bytes = 0;
        for (size_t i = 0; i < g_data_copy.size(); ++i) {
            const uintptr_t a = kDataBegin + i;
            const bool differs = g_data_copy[i] != g_ref_data[i] && !restored(a);
            if (differs) {
                ++out.data_bytes_differing;
                if (run_bytes && a - (run_begin + run_bytes) <= 16) {
                    run_bytes = (uint32_t)(a - run_begin + 1);
                } else {
                    if (run_bytes) {
                        note_mismatch(out, run_begin, run_bytes, ".data (not restored)");
                    }
                    run_begin = a;
                    run_bytes = 1;
                }
            }
        }
        if (run_bytes) {
            note_mismatch(out, run_begin, run_bytes, ".data (not restored)");
        }
    }
    verify_clear();
    while (g_records.size() > g_max_records) {
        drop_oldest();
    }
    if (!g_records.empty()) {
        gpu_blocks::set_oldest(g_records.front().gpu_mark);
    }
    refresh_stats();
    return true;
}

} // namespace heap_snapshot
