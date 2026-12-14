#pragma once
// push_pass - a player who pushes no one (and no one pushes) for a few frames: the actor-actor push pairs
// (uCollisionMgr checkPush, dev/coop/CoopPvp's push_blocked) skip every pair with him. For moves that pass through
// enemies (plugin API 31 players->no_push; Vergil's Flying Swallow). Set every tick of the move: it runs out on its
// own, so an interrupted move can't leave it on.
#include <cstdint>

namespace push_pass {
// `actor` (a player) pushes no one for the next `frames` frames (1/60 s each, real time); 0 = off now
void set(uintptr_t actor, int frames);
// `actor` is in such a window now
bool active(uintptr_t actor);
}
