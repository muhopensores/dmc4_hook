#include "PlayerTypes.hpp"

namespace player_types {
namespace {

struct Type {
    const char* name;
    uintptr_t new_instance;   // the class's DTI newInstance: allocates from the Unit heap and constructs
    const char* archive;      // its player archive (what aMission::load requests for it)
    uint8_t area_type;        // the room area's player byte the game's own code reads for it (+0x28: 1 Nero, 0 Dante)
};
constexpr Type kTypes[] = {
    {"Nero", 0x007E1A70, "rom\\player\\uPlayerNero", 1},     // uPlayerNero::newInstance (0xD680 bytes)
    {"Dante", 0x007B2130, "rom\\player\\uPlayerDante", 0},   // uPlayerDante::newInstance (0x152F0 bytes)
};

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
    return (int)(sizeof kTypes / sizeof kTypes[0]);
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
    return ((void* (*)())kTypes[character].new_instance)();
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
