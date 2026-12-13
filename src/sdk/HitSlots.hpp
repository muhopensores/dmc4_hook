#pragma once
// SE's hit slot 8 and SE's per-slot check (isEnableColBit) for characters with an own object (sdk/OwnObject).
//
// A motion's LMT event table 1 switches hitboxes: slot bit i turns on the .idx row the block names for slot i.
// DX9's uCollisionMgr::move 0x50CC40 reads slots 0-7; SE's (0x6A7900) reads 0-8, and SE's motions use slot 8 for real
// hits (SE Vergil's Yamato combo A1 0x103 has its only hit there, row 0x14). Albam's conversion keeps SE's slots 8-31
// in the block (the v49 header holds 32), so for own objects the loop runs slot 8 too. A block whose slot 8 names row 0
// is left alone: DX9 blocks (Dante's, which own objects play too) set table-1 bit 8 with nothing there.
#include <cstdint>

namespace hit_slots {

// SE's uPlayer::isEnableColBit (vtable; SE's loop asks it before a slot turns on, DX9's never does): a character's
// filter, 1 = the slot may turn on, 0 = it stays off for that run of the bit. Keyed by the registry's character number
// (player_classes::class_of); asked only for the managers whose report actor is that class's player, with `user`.
// nullptr removes.
using SlotFilter = int (*)(void* player, int slot, void* user);
void set_filter(int character, SlotFilter filter, void* user);

// The hooks in uCollisionMgr::move's slot loop (its end test and its turn-on test); true when they're in.
bool install();

} // namespace hit_slots
