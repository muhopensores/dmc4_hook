#pragma once
// grip_lockon - Grim Grips (uStageSetSnatch) for characters other than Nero, as SE's sMediator::isSnatchPlayer (Nero,
// Vergil, Lady) allows them.
//
// DX9 keeps grips Nero's in two places (Vibed/RE/grim_grip_lockon.md):
//   - cLockOnTarget::checkLen 0x451060, case 4 (a grip on its own): a lock-on target only when the room's area byte
//     (sArea +0x3834 -> +0x28) is 1, a Nero mission. The player isn't passed: it is sMediator->mpPlayer.
//   - uStageSetSnatchBase::main 0x88FB40 (a grip tied to its pad, type 5): the pad wakes its grip only for a player
//     with mPlayerID 1 and save bit 1 (checkAtckBit).
//   - the grip itself (uStageSetSnatch main 0x88EBD0) starts its pad's scripted jump when the player snatches it:
//     sub_88E2C0 and its inline copy at 0x88EF16 test Nero's snatch (action 12, attack 3).
// Hooks at 0x4510BC and 0x88FBA0 also let through a player whose character is allowed here (SE skips the save bit for
// everyone but Nero, and so does this), and hooks on sub_88E2C0 and 0x88EF16 count that player's own snatch action
// (SE's getSnatchActId: Vergil's Grim Trick, 37) as snatching. Nero and Dante behave as before.
#include <cstdint>

namespace grip_lockon {

// a character (sdk/PlayerTypes) may lock onto and use grips; `snatch_action` = its action that counts as snatching one
// (-1 none). Installs the hooks. `when` (optional): asked for each player, false = he is as before
bool allow(int character, int snatch_action, bool (*when)(uintptr_t player) = nullptr);
bool allowed(uintptr_t player);         // that player's character was allowed (and `when` says yes)

// a coded move of an allowed player's catches `grip` (a uStageSetSnatch), as Nero's arm does: the grip's grabMessage (its
// effect and sound; one with a pad starts its scripted jump: the camera, no stage or object hits until the landing area,
// invincible until he stands). The player counts as snatching it until his action or attack changes, or snatch(player, 0).
// He flies to the grip himself. false = not allowed, or the grip refused
bool snatch(uintptr_t player, uintptr_t grip);

} // namespace grip_lockon
