#pragma once
// player_types - the playable characters, and which one a stage makes player 1.
//
// The characters are numbered as Coop's per-player choice (coop::Player::character): 0 Nero, 1 Dante. Each has its
// class's DTI newInstance (the Unit heap, then the constructor), its player archive, and the room area's player byte
// the game's own code reads for it. make() builds one, not yet on a move line. New characters go in the table in
// PlayerTypes.cpp.
//
// The game picks player 1 from the room area's player byte (sArea +0x3834, +0x28: 1 Nero, else Dante): aMission::load
// requests that character's archive (0x405F28), aRoom::setRoom builds the class for every room (0x40D899-0x40D90C, onto
// move line 13 at 0x40D90C), uCockpitMgr its cockpit (0x507401). In Bloody Palace the byte is copied from aGame +0x7C
// (the Mission Menu's character) only when the area is made, so an area made earlier (at boot, by an earlier run) keeps
// its own: two machines starting the same Bloody Palace built different players. With set_player1(c) that is ours:
// c's archive is requested and held, the area byte is kept at c's (enforce(), every frame: the archive request and the
// save copy read it too), and every room built once the archive is in makes c. Without one, or before the archive is in, the game's own choice runs unchanged.
//
// A character beyond the game's two still maps onto one of their area types; to be its own, the readers of the area
// byte become ours too: aMission::load's archive request (0x405F28), the save block sMediator copies (sub_494B30,
// 0x494B51: Nero's or Dante's), player 1 here (0x40D899), uCockpitMgr's cockpit and reticle (0x507401).
//
// A mod installs the hook once:
//     if (!player_types::hook_installed) { install_hook_absolute(player_types::kSite, hook, &player_types::detour,
//         &player_types::jmp_ret, 6); player_types::hook_installed = true; }
//
// The table is also the character registry everything per-character asks (2026-12-04; MoveDef was the first: its
// character= names any character here, Vibed/Vergil/README.md). Each character has a BASE, one of the two game
// characters, whose machinery it runs on: the move table (MoveTable rows), the move dispatch and id numbering
// (sdk/MoveRegistry), the input-command bits (sdk/InputCommand) and the motion banks (sdk/MotionRegistry) are per base.
// Nero and Dante are their own bases. A character added later (a plugin's player class, built on a copy of Dante's or
// Nero's) names its base, how to recognise its players (`is`), and optionally a `parent` whose MoveDef moves it also
// runs (a variant of that character); without one it runs only its own.
#include <cstdint>

namespace player_types {

constexpr int kNero = 0;
constexpr int kDante = 1;
constexpr int kMaxCharacters = 16;

int count();
const char* name(int character);   // nullptr past the table
void* make(int character);         // a new player unit, or nullptr

// ---- the registry -------------------------------------------------------------------------------------------------
typedef bool (*IsFn)(uintptr_t player, void* ctx);   // does this uPlayer object belong to the character?

struct Character {
    const char* name;          // "Nero", "Dante", "Vergil": matched case-insensitively (MoveDef character=)
    const char* file;          // "pl000": its file prefix (Collision\pl000, chartbl\pl000), also accepted as its name
    int base;                  // kNero / kDante: whose move table, dispatch, command bits and motion banks it uses
    int parent;                // -1, or the character whose MoveDef moves also run on it
    IsFn is;                   // recognises its players (nullptr for the bases: they go by uPlayer::mPlayerID)
    void* ctx;
    uintptr_t new_instance;    // its DTI newInstance (make()); 0 = can't be made here
    const char* archive;       // its player archive (set_player1); nullptr = the base's
    uint8_t area_type;         // the room area's player byte the game's own code reads for it (its base's)
    // A plugin player class (sdk/PlayerClasses): make() calls this instead of new_instance.
    void* (*make_fn)(int character);
    // The object isn't its base's class (Vibed/Vergil/README.md Decision 1's end state: an own uPlayer subclass). The
    // base is then only its ROLE (mPlayerID, area byte, save block, bindings), and code that reads the base class's
    // members for that role must skip it (has_base_object).
    bool own_object;
};

// Adds a character at start-up, before the mods that read the registry load their files (MoveDef reads its files at
// initialisation and retries the ones naming an unknown character when one is added). Strings must outlive the
// registry. Returns its number, or -1 (the table is full, the name or file is taken, the base or parent is wrong).
int add(const Character& c);
// Called with the new character's number after every add (MoveDef loads the files that named it).
void on_added(void (*fn)(int character));

int find(const char* name_or_file);      // the character with that name or file prefix (case-insensitive), -1 none
const char* file(int character);         // "pl000", nullptr past the table
int base(int character);                 // kNero / kDante, -1 past the table
int parent(int character);               // -1 none
bool own_object(int character);          // Character::own_object (false past the table)
// The character of a uPlayer object: the last added character whose `is` says yes, else the base by mPlayerID
// (uPlayer +0x1494: 1 Nero, else Dante). Cheap: called from per-row and per-tick checks.
int of(uintptr_t player);
// A move of `move_character` runs on a player of `player_character`: the same character, or `move_character` is up its
// parent chain.
bool runs_on(int move_character, int player_character);

// The role of a uPlayer object (uPlayer::mPlayerID +0x1494: 0 Dante, 1 Nero; the game's own numbering, the opposite
// of this registry's kNero 0 / kDante 1). Use these instead of comparing numbers: a rewrite of `mPlayerID == 1` into
// `base(of(pl)) == 1` would invert the test (Vibed/RE/character_assumptions_hook.md "Numbering trap").
bool dante_role(uintptr_t player);
bool nero_role(uintptr_t player);
bool is_dante_base(int character);
bool is_nero_base(int character);
// The object is its base's class (Nero, Dante, or a plugin class still built on the base's object): code may read the
// base class's members. False for an own-object class (Character::own_object).
bool has_base_object(uintptr_t player);

// Player 1's character for the rooms built from now on (its archive requested now); -1: the game's own choice.
void set_player1(int character);
int player1();
bool player1_ready();              // set and its archive in
// Every frame while set: the current room area's player byte is the character's, so what the game reads from it before
// the room is built (its archive request, the save block it copies, sub_494B30) follows from the area's first frame.
void enforce();

constexpr uintptr_t kSite = 0x0040D899;   // `mov edx, sArea::mpInstance` (6 bytes); jmp_ret = 0x40D89F
extern uintptr_t jmp_ret;
extern bool hook_installed;
void detour();
// Installs the hook above if no one has (a mod can still install it itself, as before). True when it's in.
bool install_hook();

} // namespace player_types
