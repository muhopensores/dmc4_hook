#pragma once

#include <cstdint>

struct sprMap;
struct ANM_SPRITE;

// A character's own HUD on Dante's cockpit (uCockpitDante, Vibed/RE/cockpit_dante.md), from its character file's
// <cockpit hide="..."><unit layout= anm= texture=/></cockpit> (sdk/CharacterFiles). The game builds the cockpit as always
// (uCockpitMgr for player 1 by the area byte, Coop for players 2-4); on its first frame with a player of such a character
// the cockpit is taken over:
//   - the pieces in hide= don't run, so their sprites stay hidden (the cockpit hides every sprite each frame and each
//     piece shows its own): hp (slot 25), dt (27), style (45), pandora (46), guard (47), weapons (48), goldorb (49);
//     the shared ones keep working (the style rank meter, red orbs, the show / fade timer);
//   - each <unit> is a sprite layout of its own (a uDevilCock built like the cockpit's red-orb digits: own .sprmap,
//     .anm and texture), stepped with the cockpit and drawn right after it, in the cockpit's view;
//   - the character's tick (set_tick) runs after the cockpit's move, in its player's context, to drive the sprites.
// The shared vtable's slots are wrapped (not a per-instance copy: Coop's HUD code recognises cockpits by their vtable);
// every other cockpit runs exactly as before. Only Dante's cockpit: a character on Nero's base keeps Nero's.
namespace cockpits {

constexpr int kMaxUnits = 8;

// The pieces of Dante's cockpit a character file can hide (bits of a mask)
enum Piece : uint32_t {
    kHp = 1u << 0, kDt = 1u << 1, kStyle = 1u << 2, kPandora = 1u << 3, kGuard = 1u << 4, kWeapons = 1u << 5,
    kGoldOrb = 1u << 6, kRank = 1u << 7,   // kRank: the style rank meter (D .. SSS, slot 37)
    kReticle = 1u << 8,                    // the lock-on reticle (uLockOnDante, drawn on its own: Dante-based characters)
};

// Called after the cockpit's move, each frame: shown = the HUD is up (Dante's own pieces run only then), alpha = its
// fade (0-255: multiply the units' sprites by it)
typedef void (*TickFn)(uintptr_t player, uintptr_t cockpit, bool shown, int alpha, void* user);

bool install();                                         // once; true when the slots are wrapped
void set_tick(int character, TickFn fn, void* user);   // the character's cockpit driver (one per character)

uintptr_t of_player(uintptr_t player);                 // the taken-over cockpit showing that player, 0 = none
// unit 0 = the cockpit's own layout (Dante's sprites), 1.. = the character file's <unit>s in order
sprMap* sprite(uintptr_t cockpit, int unit, int index);
int sprite_count(uintptr_t cockpit, int unit);
// a frame's parts in the unit's loaded .anm (read at every draw: rewrite one to crop a frame); shared by every unit that
// loaded the same file
ANM_SPRITE* frame_part(uintptr_t cockpit, int unit, int frame, int part);
int frame_part_count(uintptr_t cockpit, int unit, int frame);
// keeps the HUD up as the game does when something changes (checkPtr: 120 frames, then a 15-frame fade)
void keep_shown(uintptr_t cockpit);

} // namespace cockpits
