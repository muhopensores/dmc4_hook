#pragma once
// clones - copies of a player that play on their own (Vibed/Vergil/v6_dt.md: Vergil's Doppelganger). A clone is a new
// unit of the player's own class (player_types::make(of(player))), on the player line but kept off sMediator (CharSwitcher's
// external spawn: the camera, HUD, lock-on reticle and save stay on player 1; player_info::index_of says -1), placed
// beside its owner on its first input tick, invincible. Own-object classes only (its owner and place live in the
// object's own block, sdk/OwnObject, so a rollback rewinds them).
//
// The input tick: every uPlayer's uPlayer::main, right after cInterface::update (0x7A7EA2, before the stick becomes the
// move angle +0x1E24 and before executeCommandCheck), runs the registered callbacks with the player: what a player's
// interface holds there (+0x140C on, +0x1410 trg, +0x1414 rel, +0x1418 old, +0x141C stick level 0-2, +0x1420 stick yaw
// in the world, +0x1424 / +0x1428 / +0x142C its digital on / trg / rel) is what the tick's commands and actions read, so
// a callback may record it (the owner) or replace it (a clone replaying the owner's inputs).
#include <cstdint>

namespace clones {

// A clone of `owner` at pos3 facing yaw (game cm / radians); 0 = refused (not an own-object player, no memory).
uintptr_t spawn(uintptr_t owner, const float* pos3, float yaw);
// It goes (with the shells it owns). Nothing if it's already gone.
void despawn(uintptr_t clone);
uintptr_t owner_of(uintptr_t unit);   // the player a live clone copies, 0 = not a clone
bool alive(uintptr_t clone);          // still on the player line

typedef void (*InputTick)(uintptr_t player, void* user);
bool add_input_tick(InputTick fn, void* user);   // the hook goes in with the first one

} // namespace clones
