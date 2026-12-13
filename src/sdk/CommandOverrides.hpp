#pragma once
// command_overrides - a character's own copy of one of the game's input commands (Vibed/RE/player_move_pipeline.md
// "Command layouts"): uPlayer::executeCommandCheck 0x805920 reads every command's head from uPlayer::commandTbl
// (0xC3E328, 85 heads of 16 bytes, each with its steps); for a player of a character with an override it reads the
// override's head and steps instead. The game's table stays as it is, so the other characters keep the game's commands
// (SE Vergil's Round Trip charges in 105 frames, Dante's in 150: command 30's hold).
#include <cstdint>

namespace command_overrides {

constexpr int kCommands = 85;   // DX9's commandTbl

// Command `command`'s charge steps (CMD_TYPE_TAME) for `character`'s players take `frames` to fill (the step's
// threshold, kCmdData +0xA); 0 = the game's own again. Installs the hook on the first call. True = set.
bool set_hold(int character, int command, int frames);

} // namespace command_overrides
