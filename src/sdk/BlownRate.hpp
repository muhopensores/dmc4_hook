#pragma once
// blown_rate - Special Edition's kAttackStatus::mBlownSpdYRate in DX9: an attack entry that launches an enemy less high.
//
// SE's .atk entries carry a launch-speed rate (SE-only member after DX9's 0x58 bytes; Albam's conversion keeps them in
// convert_se_extras.json, character files list them as <attack file= entry= blown_y_rate=>). SE's uDamage::calc copies
// the rate of the hit's attack group into the enemy's uDamage on the blown branch (unless mResetBlownReq), every
// blown hit, 1.0 for attacks without one; the enemy's own HighTime state then multiplies the launch's initial vertical
// speed by it once (gravity unscaled: height x rate^2, rise time x rate). DX9 has neither the member nor the copy, so
// this module captures the rate at DX9 uDamage::calc's blown branch (0x51C46F, per enemy in a side table, cleared by
// uDamage::init) and scales the launch speed after the stores of the 13 DX9 enemy states SE reads it in (em000 base,
// 005, 008 / 009, 010 x2, 011 x2, 012, 013 die, 017, 029, 030, 035; the others ignore the rate in SE too).
// RE: Vibed/RE/blown_speed_rate.md.

namespace blown_rate {

// Entry `entry` of the .atk at `atk_path` (game path without extension, "Collision\pl030") launches at `rate` x the
// enemy's own speed. 1.0 = the game's own (removes it). Installs the hooks on the first call.
void set(const char* atk_path, int entry, float rate);

// True when the hooks are in.
bool install();

} // namespace blown_rate
