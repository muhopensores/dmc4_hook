#pragma once
// hit_slow - Special Edition's per-hit slow of the struck actor (kAttackStatus::mSlowRate / mSlowTimer, uActor::
// hitSlowMessage 0x62C7B0 -> setDeltaTimeRate) in DX9: SE Vergil's Heavy Rain pins freeze an enemy for 150 frames, Combo
// B's finisher slows it, Judgement Cut End freezes everything it marked. DX9 .atk files carry the values in Albam's
// "ATKX" block (sdk/BlownRate reads it); DX9's own files have none, so the game's attacks are unchanged.
//
// DX9 has the per-actor multiplier SE's mDeltaTimeRate stands for: uDevil4Model's cWorkRate (+0xCF0; mWorkRate +0xCF4),
// whose update (vtable +0x14, 0x463C50; uEnemy::move 0x7308C6 calls it) sets the model's frame time to the line's x its
// type's rate x mWorkRate. A slowed actor's mWorkRate is its own x the hit's rate for the hit's timer (game frames,
// counted at FRAME_END), then back; a hit whose record has timer 0 ends a running slow (SE's setDeltaTimeRate). The hit is
// taken in uActor::damagePreMessage where SE calls hitSlowMessage (after the duplicate check and the hit stops, before
// calcDamageVec: 0x4A80C8).
//
// Ours: a negative timer (no game file has one) is a slow of that many frames that later hits don't end. In SE every hit
// whose record has timer 0 ends a running slow, so a slowed enemy is back to full speed at the first follow-up; Ryu's
// parry riposte (the NG3 plugin) slows the enemy for the combo after it. Another slowing hit still replaces it.
namespace hit_slow {

bool install();   // once; true when the hook is in
// the same slow without a hit: a live uDevil4Model at `rate` x its own speed for `frames` game frames; held = later hits
// don't end it. false = nothing done
bool slow(uintptr_t actor, float rate, float frames, bool held);

} // namespace hit_slow
