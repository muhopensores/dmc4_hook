#pragma once
// bindings - a button set per character (Vibed/Rebinding/README.md, R1).
//
// The game keeps two sets, sSave.mDante.mBtn and sSave.mNero.mBtn (mActBtn[17] pad masks, mActBtnKB[25] Windows key
// codes; Vibed/RE/key_config.md), picked by uPlayer::mPlayerID, and reads style / the style switches (7-11) always from
// Dante's and Devil Bringer / Exceed (5, 6) always from Nero's. Here every registered character has a set:
//   - Nero and Dante: their sSave block (the save keeps it, the key-config screens edit it);
//   - any other character: dmc4_hook's own file (dmc4_hook_bindings.ini, a section per character), its defaults its
//     base's set with the slots its character file's <buttons unused=> names cleared.
// A player reads its character's own set: around uPlayer::setInterface 0x7A91E0 (and the camera's binding readers,
// for player 1) that set is put into both sSave blocks and taken out again, so the game's own mapping runs unchanged on
// it (style and grab from the character's own set too). For Nero and Dante a slot the game reads from the other
// block keeps that block's value while their own is 0 (unbound), so stock play and the mods on those slots (NeroStyle's
// style switches, GuardianDevil) are as before. The save's block builder 0x49F8F0 waits while a set is swapped in, so a
// save never stores one.
#include <cstdint>

namespace bindings {

constexpr int kPad = 17, kKeys = 25;

struct Set {
    uint32_t pad[kPad];     // sSave::kButtonData::mActBtn: pad bit masks (any of the bits)
    uint32_t keys[kKeys];   // mActBtnKB: Windows key codes, 0 = none
};
static_assert(sizeof(Set) == 0xA8);

// Hooks the readers and loads the file (once). False if a hook failed.
bool install();
bool installed();

// The set a character plays with (its live copy: the sSave block for Nero / Dante, ours for the rest); nullptr before
// sSave exists or past the registry. Defaults for a character without one in the file are made on first use.
Set* of_character(int character);
// What a player's input reads: its character's set, Nero's / Dante's with the cross-read fallbacks above.
bool effective(uintptr_t player, Set& out);

// Resets a character's set and actions to their defaults (Nero / Dante: their actions only; the key-config screens'
// Default resets their sets).
void reset(int character);
// Writes dmc4_hook_bindings.ini (the characters with their own store). Not in a test run (DMC4_CONFIG_FILE).
bool save();

// ---- character actions (R2) ----------------------------------------------------------------------------------------
// A character's own actions, beside the game's 17 + 25: its character file's <buttons><action id label pad key with/>,
// bindable (the file's [character] `action.<id> = pad key with` lines override the defaults). Each tick, at the input
// tick (sdk/Clones: right after the player's interface is built), a player's actions are worked out from his raw pad
// (cPeripheral, after co-op's remap), the keyboard (for the player who has it) and `with`, the game actions that must
// be held too (interface bits, so a chord follows their own bindings). Clones get none (they replay their owner).
constexpr int kMaxActions = 32;

struct Action {
    char id[32];
    char label[48];
    uint32_t pad;    // pad button mask (sSave mActBtn bits), 0 = none
    uint32_t key;    // Windows key code, 0 = none
    uint32_t with;   // interface bits (uPlayer +0x140C) that must be held, 0 = none
    bool bindable;   // false: bind="false" in the character file, fixed on its defaults, not on the key-config pages
};

int action_count(int character);
const Action* action(int character, int index);
int action_index(int character, const char* id);   // -1 = the character has no such action
// Rebinds an action (R3's screens); save() keeps it.
bool set_action(int character, int index, uint32_t pad, uint32_t key, uint32_t with);
// This tick's state of a player's action `index` (of his character's list): held / pressed this tick.
bool action_on(uintptr_t player, int index);
bool action_trg(uintptr_t player, int index);
// "lockon+style" <-> interface bits (melee gun jump taunt lockon target dt change_melee change_gun style grab)
uint32_t with_bits(const char* names);

} // namespace bindings
