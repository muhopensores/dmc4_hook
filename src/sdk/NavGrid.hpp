#pragma once

#include <cstdint>

// The room's walkable floor as a grid, found with the game's own stage collision while the room runs, and the way over it
// for enemies (plan and results: Vibed\NGEnemies\README.md "Finding the way"). No data files: every room has one, the
// game's and the plugins' alike. It starts at the enemies that ask and the player they ask for, and grows a few hundred
// casts a frame (the nearest floor first); once all of it is known, a few casts a frame look at it again, for doors that
// opened or walls that came down.
//
// Links between cells: walking (no wall at knee and chest height, no step or drop an enemy can't take), and leaps, for enemies
// that can: down from an edge, over a railing or a gap, and up the same way back (at most 10 m). Between floors nothing joins
// (two roofs), for those with FAR_LEAP: over the narrowest gaps, at most 28 m.
//
// Nothing runs until something asks, and it stops when nothing has asked for a while. Game thread.
namespace nav_grid {

enum Ability : uint32_t {
    LEAP = 1,          // up to 10 m up, any way down
    LEAP_DOWN = 2,     // only down
    LEAP_LOW = 4,      // up to 4 m up
    WIDE = 8,          // a big body: well off walls and corners, narrow ways only if there is no other
    TALL = 0x20,       // up to 4 m tall: not under low roofs if there is another way
    FLIES = 0x10,      // it may be up to 6 m over the floor: the way below it
    STANDS = 0x100,    // it isn't under way now: standing still is no sign of a closed way
    FAR_LEAP = 0x40,   // with LEAP: over a gap of up to 28 m, where no floor and no other leap leads on
    PAUSES = 0x200,    // it stops between its steps (Scarecrows): getting nowhere shows later
};

enum Way : int {
    NO_WAY  = -1,   // all of the floor is known, and none of it leads there
    UNKNOWN = 0,    // not known (yet): off the floor, or the grid hasn't got that far
    DIRECT  = 1,    // open floor all the way: go as you like
    WALK    = 2,    // out3 = the point to head for now
    LEAP_TO = 3,    // out3 = the floor to leap to, from where it stands
};

// The way for `enemy` (any unit: its position is read) to `target`, both points on or over the floor (game cm). Ask every frame
// it is under way: it also notices when the enemy gets nowhere, and then finds another way for a while.
Way way_to(uintptr_t enemy, const float* target, uint32_t abilities, float* out3);

} // namespace nav_grid
