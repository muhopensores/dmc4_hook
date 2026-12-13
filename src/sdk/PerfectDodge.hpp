#pragma once
// perfect_dodge - the game's dodge sensor as an event for any player (co-op too).
//
// DX9's evasive moves leave a sensor shell, uPlCmnShl000 (create 0x805860, from the player's slot 112 createCmnShl000:
// moveActJumpBegin, moveActPoseJumpBegin's rolls / side steps, Dante's Trickster dashes, Nero's evade): a 50 cm sphere
// 120 cm above where the move began (Collision\plcmn group 0), alive 20 frames and while the owner stays in that action
// and attack (actions 7, 11, 19 tolerated). An enemy attack touching it is a dodge: its damageMessage (0x8057F0) skips
// damage types 10-12 and stage sets, then sets mIsHit (+0x17B4); its update pays DT and style (the .plp's dodge values,
// sStylishCount::addComboGauge2 kind 5) and SE calls the owner's justEscape there. Not invincibility frames and not "it
// would have hit": the attack only has to reach the spot.
//
// The event fires once per sensor, for a first touch within kWindow frames of the move's start (the sensor lives 20; the
// game still pays its own dodge bonus over all 20), from the collision pass, with the sensor's owner and the attack's
// actor (the attacking group's report actor: the enemy, or its shell for a projectile).
#include <cstdint>

namespace perfect_dodge {

constexpr float kWindow = 10.0f;   // frames from the move's start (the user, 2026-12-13)

using Listener = void (*)(uintptr_t player, uintptr_t attacker, void* user);

bool install();                                     // once; true when the hook is in
bool add_listener(Listener listener, void* user);   // installs on first use
bool spawn_sensor(uintptr_t player);                // a sensor for this player now (what a jump / roll makes at its start)

} // namespace perfect_dodge
