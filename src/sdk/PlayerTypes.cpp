#include "PlayerTypes.hpp"
#include "../utility/FunctionHook.hpp"
#include <cstring>
#include <memory>

namespace player_types {
namespace {

// new_instance: the class's DTI newInstance (allocates from the Unit heap and constructs); archive: its player archive
// (what aMission::load requests for it); area_type: the room area's player byte the game's own code reads for it
// (+0x28: 1 Nero, 0 Dante).
Character kTypes[kMaxCharacters] = {
    {"Nero", "pl000", kNero, -1, nullptr, nullptr, 0x007E1A70, "rom\\player\\uPlayerNero", 1},     // uPlayerNero::newInstance (0xD680 bytes)
    {"Dante", "pl006", kDante, -1, nullptr, nullptr, 0x007B2130, "rom\\player\\uPlayerDante", 0},  // uPlayerDante::newInstance (0x152F0 bytes)
};
int g_count = 2;

constexpr int kMaxListeners = 8;
void (*g_listeners[kMaxListeners])(int) = {};
int g_listener_count = 0;

constexpr uintptr_t kResourceInstance = 0x00E552D0;   // sDevil4Resource*
constexpr uintptr_t kResCreate = 0x008DF530;          // sResource::create: eax = instance; DTI, path, flags; retn 0Ch
constexpr uintptr_t kResRelease = 0x008DDA00;         // cResource::release: eax = instance, edi = the resource
constexpr uintptr_t kArchiveDti = 0x00EAD4A0;         // rArchive::DTI
constexpr uint32_t kRequest = 2;                      // the flags aMission::requestLoadPlayer loads with

int g_player1 = -1;
uintptr_t g_archive = 0;              // g_player1's archive, held while it is set
uintptr_t g_area_slot = 0x00E552C8;   // sArea::mpInstance
uintptr_t g_built = 0x0040D90C;       // aRoom::setRoom: `mov esi, eax`, player 1 in eax, onto move line 13

uintptr_t resource_create(const char* path)
{
    const uintptr_t inst = *(const uintptr_t*)kResourceInstance;
    uintptr_t r = 0;
    if (!inst) {
        return 0;
    }
    const uintptr_t dti = kArchiveDti;
    const uint32_t flags = kRequest;
    __asm {
        push flags
        push path
        push dti
        mov eax, inst
        mov ecx, kResCreate
        call ecx
        mov r, eax
    }
    return r;
}

void resource_release(uintptr_t res)
{
    const uintptr_t inst = *(const uintptr_t*)kResourceInstance;
    if (!inst || !res) {
        return;
    }
    __asm {
        push edi
        mov eax, inst
        mov edi, res
        mov ecx, kResRelease
        call ecx
        pop edi
    }
}

bool archive_loaded()
{
    return g_archive && (*(const uint32_t*)(g_archive + 0x4C) & 1) != 0;   // cResource state: loaded
}

// Player 1 for this room, or 0: the game's own code chooses (no character set, or its archive isn't in yet). The room
// area's player byte follows, so what the room builds after player 1 from it (uCockpitMgr's cockpit and reticle,
// 0x507401) is that character's too.
uintptr_t __stdcall make_player1()
{
    if (g_player1 < 0 || !archive_loaded()) {
        return 0;
    }
    const uintptr_t area_system = *(const uintptr_t*)g_area_slot;
    if (const uintptr_t area = area_system ? *(const uintptr_t*)(area_system + 0x3834) : 0) {
        *(uint8_t*)(area + 0x28) = kTypes[g_player1].area_type;
    }
    return (uintptr_t)make(g_player1);
}

} // namespace

uintptr_t jmp_ret = 0;
bool hook_installed = false;

int count()
{
    return g_count;
}

const char* name(int character)
{
    return character >= 0 && character < count() ? kTypes[character].name : nullptr;
}

void* make(int character)
{
    if (character < 0 || character >= count()) {
        return nullptr;
    }
    if (kTypes[character].make_fn) {
        return kTypes[character].make_fn(character);
    }
    if (!kTypes[character].new_instance) {
        return nullptr;
    }
    return ((void* (*)())kTypes[character].new_instance)();
}

int add(const Character& c)
{
    if (g_count >= kMaxCharacters || !c.name || !*c.name) {
        return -1;
    }
    if (find(c.name) >= 0 || (c.file && *c.file && find(c.file) >= 0)) {
        return -1;
    }
    if (c.base != kNero && c.base != kDante) {
        return -1;
    }
    if (c.parent >= g_count || (c.parent >= 0 && base(c.parent) != c.base)) {
        return -1;   // a parent's moves run on its base's machinery: the same base only
    }
    Character& t = kTypes[g_count];
    t = c;
    if (!t.archive) {
        t.archive = kTypes[c.base].archive;
    }
    t.area_type = kTypes[c.base].area_type;
    const int n = g_count++;
    for (int i = 0; i < g_listener_count; ++i) {
        g_listeners[i](n);
    }
    return n;
}

void on_added(void (*fn)(int character))
{
    if (fn && g_listener_count < kMaxListeners) {
        g_listeners[g_listener_count++] = fn;
    }
}

int find(const char* name_or_file)
{
    if (!name_or_file || !*name_or_file) {
        return -1;
    }
    for (int i = 0; i < g_count; ++i) {
        if (_stricmp(kTypes[i].name, name_or_file) == 0 || (kTypes[i].file && _stricmp(kTypes[i].file, name_or_file) == 0)) {
            return i;
        }
    }
    return -1;
}

const char* file(int character)
{
    return character >= 0 && character < count() ? kTypes[character].file : nullptr;
}

int base(int character)
{
    return character >= 0 && character < count() ? kTypes[character].base : -1;
}

int parent(int character)
{
    return character >= 0 && character < count() ? kTypes[character].parent : -1;
}

bool own_object(int character)
{
    return character >= 0 && character < count() && kTypes[character].own_object;
}

int of(uintptr_t player)
{
    if (!player) {
        return -1;
    }
    for (int i = g_count - 1; i >= 2; --i) {
        if (kTypes[i].is && kTypes[i].is(player, kTypes[i].ctx)) {
            return i;
        }
    }
    return *(const int*)(player + 0x1494) == 1 ? kNero : kDante;   // uPlayer::mPlayerID
}

bool dante_role(uintptr_t player)
{
    return player && *(const int*)(player + 0x1494) != 1;
}

bool nero_role(uintptr_t player)
{
    return player && *(const int*)(player + 0x1494) == 1;
}

bool is_dante_base(int character)
{
    return base(character) == kDante;
}

bool is_nero_base(int character)
{
    return base(character) == kNero;
}

bool has_base_object(uintptr_t player)
{
    const int c = of(player);
    return c >= 0 && !kTypes[c].own_object;
}

bool runs_on(int move_character, int player_character)
{
    for (int c = player_character, depth = 0; c >= 0 && depth < kMaxCharacters; c = parent(c), ++depth) {
        if (c == move_character) {
            return true;
        }
    }
    return false;
}

void set_player1(int character)
{
    if (character < 0 || character >= count()) {
        character = -1;
    }
    if (character == g_player1) {
        return;
    }
    resource_release(g_archive);
    g_archive = 0;
    g_player1 = character;
    if (character >= 0) {
        g_archive = resource_create(kTypes[character].archive);   // in by the time the stage builds its rooms
    }
}

int player1()
{
    return g_player1;
}

void enforce()
{
    if (g_player1 < 0) {
        return;
    }
    const uintptr_t area_system = *(const uintptr_t*)g_area_slot;
    if (const uintptr_t area = area_system ? *(const uintptr_t*)(area_system + 0x3834) : 0) {
        *(uint8_t*)(area + 0x28) = kTypes[g_player1].area_type;
    }
}

bool player1_ready()
{
    return g_player1 >= 0 && archive_loaded();
}

bool install_hook()
{
    static std::unique_ptr<FunctionHook> hook;
    if (hook_installed) {
        return true;
    }
    hook = std::make_unique<FunctionHook>(kSite, (uintptr_t)&detour);
    if (!hook->create()) {
        hook.reset();
        return false;
    }
    jmp_ret = kSite + 6;
    hook_installed = true;
    return true;
}

// aRoom::setRoom 0x40D899 (ebx = 0 there, the code after reads only eax): our player 1 goes to 0x40D90C, past the
// game's choice and its allocation (the `push 10h` at 0x40D8A9 belongs to that allocation, so nothing is left on the
// stack); without one, the replaced instruction and on.
__declspec(naked) void detour()
{
    __asm {
        pushad
        call make_player1
        test eax, eax
        jz vanilla
        mov [esp + 28], eax   // pushad's eax slot
        popad
        jmp dword ptr [g_built]
    vanilla:
        popad
        mov edx, g_area_slot
        mov edx, [edx]
        jmp dword ptr [jmp_ret]
    }
}

} // namespace player_types
