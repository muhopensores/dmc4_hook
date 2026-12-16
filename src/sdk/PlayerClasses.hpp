#pragma once
// player_classes - new player classes made from the game's (Vibed/Vergil/README.md V2, "Class registration").
//
// A class is a copy of a base character's class: the object is built by the base's constructor (uPlayerDante 0x7B2150
// or uPlayerNero 0x7E1B30) in memory sized for the base plus the class's own members (extra_size bytes after the base's
// object, zeroed), then gets the class's vtable: a copy of the base's with the class's slot overrides, and extra_slots
// new slots after the base's. Whatever the class doesn't override runs as the base character, so a class with no
// overrides plays exactly as its base (the placeholder of Decision 1). Each class is also a character in the registry
// (sdk/PlayerTypes): `is` = its vtable, make() builds it, its base is the role it takes.
//
// The vtable is copied the first time the class is built, after every mod has started, so slot patches mods make at
// start-up (SpineAim's slot 13, GuardianDevil's slot 83) are in the copy. A slot patched later goes through patch_slot,
// which also updates every copy that still holds the base's function there.
//
// Slot functions are thiscall (ecx = the player). From C or a plugin, write them as
//     void* __fastcall my_slot(void* player, void* edx_unused, <the slot's arguments>)
// (__fastcall with an unused second argument has thiscall's registers and stack cleanup).
//
// Slot 0 (the deleting destructor) is the class's own unless overridden: it calls `destroy`, then the base's slot 0.
// Slot 5 (setup) too: the base's setup with the class's character file nativePC\character\<name>.xml in force, so it
// loads the character's own model, coat chains, collision, tables and sounds in place of the base's
// (sdk/CharacterFiles, Vibed/CustomCharacter/manifest.md). The file is read again at every build.
#include <cstdint>
#include <string>

namespace character_files { struct Files; }

namespace player_classes {

struct Slot {
    int index;        // vtable slot (0-based)
    uintptr_t fn;     // the class's function (thiscall)
};

struct ClassDesc {
    const char* name;            // registry name ("Vergil"); copied
    const char* file;            // file prefix ("pl030"); copied, may be null
    int base;                    // player_types::kNero / kDante: the class it copies, and the role it takes
    int parent;                  // registry parent (MoveDef moves it also runs), -1 none
    uint32_t extra_size;         // bytes of the class's own members after the base object
    const Slot* slots;           // overrides (copied)
    int slot_count;
    int extra_slots;             // new slots after the base's (0 = none); their functions come from `slots`
    const char* archive;         // player archive for set_player1, null = the base's; copied
    // after the object is built (fields = its extra memory) / before the base's destructor runs. Game thread.
    void (*create)(uintptr_t player, void* fields, void* user);
    void (*destroy)(uintptr_t player, void* fields, void* user);
    void* user;
    uint32_t flags;              // kOwnMoves ...
    // the class's character actions (action 35 + i: two words each, the limit word setAction puts in +0x1550 and the
    // status word, as the game's tables), over its base's (Dante 35-57, Nero 35-39); copied. nullptr = the base's.
    const uint32_t* actions;
    int action_count;
    // which block plays for an asked motion (the body's or a coat's), before the character file's <remap>s;
    // 0xFFFFFFFF = the <remap>s decide. nullptr = the <remap>s only.
    uint32_t (*motion)(uintptr_t player, uint32_t motion, void* user);
    // a hash of the fields' comparable values (no pointers) for netplay's checksum; nullptr = not compared
    uint32_t (*checksum)(uintptr_t player, const void* fields, void* user);
};

// ClassDesc::flags
// kOwnMoves: the class gets an attack table of its own (uPlayer +0x1DCC, kAtckDefTbl rows, read by uPlayer::checkAtck
// 0x803B70) in place of its base's, set right after the base's constructor: none of the base's moves, only rows the
// class's own moves add (V3: MoveDef and plugin rows; empty until then, so the class has no attacks).
constexpr uint32_t kOwnMoves = 1;
// kOwnObject: the object is a plain uPlayer (sdk/OwnObject: head / hair / coat / collision of its own, set up from the
// character file), not the base's: the base is only its role (mPlayerID, bindings, save block). Its vtable starts from
// uPlayer's (own_object::fill_vtable, 185 slots: new slots from 185); `base_slot` gives those defaults; its fields sit
// after own_object::kObjectSize.
constexpr uint32_t kOwnObject = 2;
// kLockOnNoStance (with kOwnObject): lock-on without a stance table: sdk/OwnObject lets uPlayer::main's checkPose
// through (the target) while the stance checks still refuse (no stance, strafe or aim pose). Plugin API 33.
constexpr uint32_t kLockOnNoStance = 4;
// kNoLockOnRoll (with kOwnObject): a jump with lock-on held is a plain jump (sdk/OwnObject's slot 150). Plugin API 34.
constexpr uint32_t kNoLockOnRoll = 8;
bool has_flag(uintptr_t player, uint32_t flag);   // the player's registered class has `flag`

// The class's own attack table (kOwnMoves), nullptr for other characters: rows of 14 dwords, ended by a row whose
// first dword is 3.
const uint32_t* own_move_table(int character);

// Whose attack table a character's players use: the character itself when it has kOwnMoves, else the nearest parent
// that has, else -1 (its base's table, sdk MoveTable). Move ids and rows are keyed by this owner (sdk/MoveRegistry):
// an own table's ids are its own (from 1), not its base's.
int table_owner(int character);

// Adds a row at the front of `owner`'s own table (rows first in the table win a press, like MoveTable's). Returns its
// marker (1, 2, ...), 0 when `owner` has no own table. Live players of the class are pointed at the table again.
int add_row(int owner, const uint32_t words[14]);
uint32_t* row(int owner, int marker);   // that row, nullptr for a bad marker

// Registers a class and its character. Returns the character number, -1 (why says what was wrong).
int add(const ClassDesc& d, std::string* why = nullptr);

int class_of(uintptr_t player);            // the character number of a registered class's player, -1 otherwise
// The base's vtable (uPlayerDante 0xBE3C50 / uPlayerNero 0xBE4FA0) for a registered class's vtable, else `vtable` itself.
// Code that tells players apart by vtable compares base_vtable(vt) instead, so a class copied from Dante's or Nero's
// counts as that base (a pure lookup: safe on a vtable read from any unit).
uintptr_t base_vtable(uintptr_t vtable);
void* fields(uintptr_t player);            // its extra memory, nullptr for any other player
uint32_t fields_size(uintptr_t player);    // ... its size (ClassDesc::extra_size), 0 for any other player
// netplay's per-player compare (dev/netplay BattleSnapshot): the class's ClassDesc::checksum of its fields; 0 for a
// player without class fields or a class that declares none
uint32_t fields_checksum(uintptr_t player);
const character_files::Files* files_of(uintptr_t player);   // its character file's contents, nullptr for any other player
uintptr_t base_slot(int character, int slot);   // the base class's function in that slot (to call from an override)
// uPlayer's own function in that slot (its vtable 0xBE30E0, written by uPlayer::uPlayer 0x7A5B40; 181 slots), the
// shared code under both bases; 0 past them and where uPlayer has a do-nothing stub (0x507330) or none
uintptr_t uplayer_slot(int slot);
uintptr_t vtable(int character);           // the class's vtable, 0 until it has been built once
int slot_count(int character);             // the class's vtable length

// Writes fn into slot `slot` of the base vtable at base_vtable, and into every class copy of it that still holds the
// base's previous function there. Returns the previous function. For mods that patch player vtables.
uintptr_t patch_slot(uintptr_t base_vtable, int slot, uintptr_t fn);

} // namespace player_classes
