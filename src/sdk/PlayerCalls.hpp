#pragma once
// player_calls - the game's uPlayer helpers that MoveDef and the plugin API (players table) both use, in one place:
// addresses and calling conventions are DX9's (Vibed/RE/player_move_pipeline.md, the IDB).
#include <cstdint>

namespace player_calls {

// uPlayer::checkStingerWall 0x804C90: a wall (channel 0x20000) 45 cm up, within 100 cm ahead
bool stinger_wall(uintptr_t player);

// The stinger jump off a ledge ahead, as Dante's sub_7B8D90 starts it: uPlayer::checkStingerJump 0x804020 toward his
// facing, then mSJumpParam (+0x1520) with these speeds, setAction(9) and moveActStingerJump 0x8227E0 this tick. True =
// he jumped (action 9 took over).
bool stinger_jump(uintptr_t player, float speed_xz, float speed_y, float add_y);

// SE uPlayer::setAtckRenda(level, min, max ...): the mash timers (+0x1F10 the minimum, +0x1F14 / 18 / 1C the maximum
// below rank B / B-A / S and up, +0x1F20 the level, +0x1F21 the command table index: 1 = CMD_RENDA_SHORT_LV0, melee)
void renda_set(uintptr_t player, int level, float min_time, float max_low, float max_mid, float max_high);
// uPlayer::checkAtckRenda 0x803E80: the timers run down by a frame; true while the minimum lasts, then while melee is
// mashed and the rank's maximum lasts
bool renda_check(uintptr_t player);

// uPlayer::requestClearMotionAttribute 0x821400: clears motion attribute bits on the lower body's controller
void clear_motion_attr(uintptr_t player, uint32_t bits);

// Dante's Devil Trigger stats on any player of his role (uPlayerDante::reqMajin's writes, field by field): the body
// collision manager's DT flags (+0x3E / +0x40), the action data (air hikes, wall jumps: 0xC41678 in DT, 0xC3FE9C
// human), the defend status (the .dfd's entry 2 / 0), the work rates (1.1 in DT) and the weapon's
void devil_stats(uintptr_t player, bool devil);

// the body collision manager's mDamageValueCorrect (+0x44): the damage his attacks deal, x scale
void set_damage_scale(uintptr_t player, float scale);
// the player's defend entry in use = entry `index` of his own .dfd (flinch limits by attack level, damage resists);
// false = no such entry
bool defend_entry(uintptr_t player, int index);

} // namespace player_calls
