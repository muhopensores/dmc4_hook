#pragma once
// SE's hit slot 8 for characters with an own object (sdk/OwnObject).
//
// A motion's LMT event table 1 switches hitboxes: slot bit i turns on the .idx row the block names for slot i.
// DX9's uCollisionMgr::move 0x50CC40 reads slots 0-7; SE's (0x6A7900) reads 0-8, and SE's motions use slot 8 for real
// hits (SE Vergil's Yamato combo A1 0x103 has its only hit there, row 0x14). Albam's conversion keeps SE's slots 8-31
// in the block (the v49 header holds 32), so for own objects the loop runs slot 8 too. A block whose slot 8 names row 0
// is left alone: DX9 blocks (Dante's, which own objects play too) set table-1 bit 8 with nothing there.
#include <cstdint>

namespace hit_slots {

// The hook at the end of uCollisionMgr::move's slot loop; true when it's in.
bool install();

} // namespace hit_slots
