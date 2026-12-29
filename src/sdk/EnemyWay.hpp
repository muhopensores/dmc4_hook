#pragma once

// The game's own enemies find their way with sdk/NavGrid (results: Vibed\NGEnemies\README.md "The game's own enemies").
//
// The Scarecrows (em000 / 001 / 003), the Angelos (em005 / 006), the Assault (em011) and the Basilisk (em017) follow the room's
// route file (.rut, rRouteNode: Vibed\RE\route_nodes.md) with their own code: they walk to a node's middle, and jump where the
// link to the next node is marked so. Rooms without a file (the plugins' maps) leave them running at walls. Here each of them
// gets a small route of its own while it moves: two nodes, where it stands and the next point of the grid's way, the link marked
// as a jump where the way is a leap. The room's own route is back in place after its move, and used where the grid knows nothing.
namespace enemy_way {

bool install();   // once, at start-up

} // namespace enemy_way
