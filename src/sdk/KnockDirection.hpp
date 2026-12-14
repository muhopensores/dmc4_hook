#pragma once
// knock_direction - Special Edition's knock directions 2-5 (kAttackStatus::mBlownAngleType) in DX9.
//
// uActor::calcDamageVec (DX9 0x4A9BD0, SE 0x62D290) turns the attacking group's mBlownAngleType into the victim's
// damage vector (mDamageVec, the front / back / left / right classes, the blown states' facing). DX9 knows 0 (from
// the attacker's position to the victim) and 1 (the attacker's facing); every other value falls through to world +Z.
// SE has six: 2 = against the attacker's facing, 3 = toward the attacker when the victim's isEnableDamageInvCalc says
// so, else away (DX9 has no such virtual: away), 4 = from the victim toward the attacker (SE: the group's
// mPlayerPos), 5 = away from it. No DX9 .atk uses 2-5 (123 files scanned, 2026-12-13); SE Vergil's converted entries
// use 3 (Rasen Tensho, Kick 13), which knocked along world +Z before this. DMC5 Void Slash's pull-in uses 4.
// 2 is dmc4_hook's own, not SE's: from the victim toward player 1, the pull the Lucifer air throw's pins write (it was
// mods/PullKnockback's hook at 0x4A9C2C, after this one's: this hook took 2 as SE's from 2026-12-13 to -14, which broke
// that pull; PullKnockback retired 2026-12-14, the user). SE's 2 isn't in any file we load. Vergil's air taunt swords
// use it too. Installed by MoveDef and by LuciAirThrow.
// The hook sits on calcDamageVec's type read (0x4A9C1A) and hands 2-5 to the code after the type 0 / 1 branches
// (0x4A9D59: x, y, z in xmm0, xmm3, xmm1, then normalised there).
namespace knock_direction {

bool install();   // once; true when the hook is in

} // namespace knock_direction
