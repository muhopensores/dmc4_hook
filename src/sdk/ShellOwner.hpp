#pragma once
// shell_owner - who is behind an attack. A hit's report actor (uCollisionMgr::mpReportActor) is the unit whose collision
// it was: for a projectile the shell itself, and a uShell isn't always a projectile either: some are managers (uEm010
// ShlCtrl, uEm025Shl02Ctrl, ...) whose own position says nothing. Where a shell keeps its shooter differs by class (the
// SE PDB's names; every write of mpSrcActor in SE's code, constructors, setups and the enemies' attacks, 2026-12-25):
// - uShell::mpSrcActor (DX9 +0x1370, SE +0x1880): set by the shell's own set function (uEm005GenkiShl, uEm017HeadShl,
//   uEm022JavelinShl, uEm023ShlCutlass / Gladius) or by the attack that makes it (uEm011Shl: uEm011::atkMissile /
//   atkRockBuster, uEm022EngelShl, uEm023Shl); 0 on the rest;
// - uPlShl::mpParent (+0x17B0): the players' shells, the boss Dante's too;
// - a member of its own class: mpParent (uEm003Shl, uEm012Shl, uEmBombShl, uEmPushShl), mpEm009, mpBoss (uEm013
//   SeedShell, uEm019's), mpShooter (uEm019_ice), mpEm025 (uEm025's and their controllers), a cPopeCommon* = the
//   Sanctus fights' uEnemy base (uEm030Shl);
// - nowhere: uEm010CrawShl, uEm010ShlCtrl, uEm018FireShl (its create() takes the enemy, but doesn't keep it), uEm033Shl.
#include <cstdint>

namespace shell_owner {

// The actor behind `attacker` (a hit's report actor): an enemy or a player for itself; for a shell its owner, through
// other shells when a manager made it; for a shell that keeps none, the living enemy of its own kind (uEm018FireShl
// -> uEm018) nearest `near_pos3` (NULL = nearest the shell). 0 = nobody known (a trap, the stage, the shooter gone).
uintptr_t of(uintptr_t attacker, const float* near_pos3 = nullptr);

} // namespace shell_owner
