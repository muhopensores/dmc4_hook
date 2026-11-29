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
#include <cstdint>

namespace player_types {

constexpr int kNero = 0;
constexpr int kDante = 1;

int count();
const char* name(int character);   // nullptr past the table
void* make(int character);         // a new player unit, or nullptr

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

} // namespace player_types
