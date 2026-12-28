#pragma once
#include <cstdint>
// Our own foot IK for a character class, in place of the game's (uPlayer::cLegIkCtrl, which finds the floor only 14 cm under
// an ankle, never lowers the hips and never tilts a foot). The spec, shared with Albam's preview: Vibed\FootIK\README.md; the
// maths: LegIkSolver.hpp. It runs in the players' local pass after SpineAim's pokes: joint 0's translation and the rotations
// of thighs, shins and feet are changed before the world pass, and put back before the engine reads the joints again.
// The motion's bits (event table 1, 24 right / 25 left) say when a foot is planted, as in the game, and the game's
// controllers go on finding the floor for the footsteps; only their own pull on the leg is off.

namespace foot_ik {

// character = the registry's number (player_classes::class_of); sole = cm of the ankle joint over the sole as he stands;
// 0 = the game's foot IK again
void set_sole(int character, float sole);

// the hooks in cLegIkCtrl::update and SpineAim's; true when they're in
bool install();

// SpineAim's local pass: the legs as the motion left them, before the engine's part; a new motion step; the solve, last
void undo(uintptr_t model);
void step(uintptr_t model);
void apply(uintptr_t model);

} // namespace foot_ik
