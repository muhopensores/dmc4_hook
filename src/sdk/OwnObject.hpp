#pragma once
// own_object - a player class on a plain uPlayer object (player_types::Character::own_object; Vibed/Vergil/README.md
// decision 1's end state), playing a base's role (mPlayerID 0 = Dante's: bindings, save block, area byte) without the
// base's members or code. RE: Vibed/RE/own_player_class.md.
//
// The object: uPlayer (uPlayer::uPlayer 0x7A5B30, 0x3270 bytes), then this module's block, then the class's fields:
//   +0x3270 head (kMdlHead, 0x10D0)   +0x4340 hair (kMdlHair, 0xF80)   +0x52C0 coat (kMdlCoat, 0x7D00, 6 cloth chains)
//   +0xCFC0 body uCollisionMgr (0x3F0)   +0xD3B0 this module's state      +kObjectSize the class's fields
// The head / hair / coat sit where Dante's do, so the game's routines that hard-code them (setFacePartsDisp's head
// +0x33AC) work. setup() does Dante's setup (0x7B3850) with every path from the character file (Dante's when a field is
// missing); the default vtable (fill_vtable) holds uPlayer's slots, the Dante functions that only touch uPlayer members
// (jump, joints, unlocks, save getter), this module's sub-model slots (moveEx, sync, draw, kill, updateMaterial, main,
// the coat chains, setActionUpperBdy, setDrawMode) and "no block" stubs for slots 182-184.
//
// It also guards what the game reaches on player 0 outside the class (install()):
// - uDamage::calcEmPlCorrect's Royal Guard block (0x51BB73: slots 182-184, +0x14CD0): skipped;
// - script opcode 0x4E's Devil Arm cases (setWeaponTbl 0x44CBBB, setYamatStyle 0x44CC0E): skipped;
// - sMediator::savePlayerParam's Royal Guard / Pandora gauges (0x494838): not saved;
// - uCockpitDante's Pandora, Royal Guard and style-level slots (vtable 0xBC7448 slots 46 / 47 / 48): do nothing while
//   sMediator's player is such an object (the rest of the cockpit reads uPlayer members: the HUD stays).
// - lock-on: uPlayer's lock-on state and stance need a long weapon (gun; SE Vergil's summoned swords): an own object
//   without one passes those checks (uPlayer::main 0x7A82E7, checkPoseBegin / End / RunBegin / RunEnd, setPoseWeapon).
// Every guard asks player_types::has_base_object, so the base characters and classes on a base's object run unchanged.
#include <cstdint>

namespace character_files { struct Files; }

namespace own_object {

constexpr uint32_t kObjectSize = 0xD400;   // uPlayer + this module's block: the class's fields start here
constexpr int kSlots = 185;                // the default vtable's slots (0-184); a class's own new slots start at 185
constexpr uintptr_t kUPlayerCtor = 0x7A5B30, kUPlayerVtable = 0xBE30E0;

// Installs the guards (once; player_classes calls it when an own-object class registers). True when they're in.
bool install();

// The default vtable of an own object playing `dante` (true) or Nero's role: kSlots entries.
void fill_vtable(uintptr_t* table, bool dante);
// Right after uPlayer's constructor: builds the head, hair, coat and collision manager in place and sets the role's
// fields (mPlayerID, action data, empty weapon lists, effect group).
void construct(uintptr_t player, bool dante);
// Slot 5's work: loads and sets up everything from the character file, then uPlayer::setup.
void setup(uintptr_t player, const character_files::Files& files, bool dante);
// Before uPlayer's deleting destructor: destroys the coat (and its chains), hair, head and collision manager and drops
// the kept model resources.
void teardown(uintptr_t player);
// This action's attack hit something (slot 37 / 102: Dante's +0x14D95 for an own object; MoveDef's <next hit=>).
bool attack_hit(uintptr_t player);
// The sword's models (character file <weapon>, attached at setup): the blade on the player's joint `blade_joint`
// (-1 = in the sheath, at its root), the sheath on joint `sheath_joint` (-1 = where it is). False = no such models.
bool place_weapon(uintptr_t player, int blade_joint, int sheath_joint);
// The sword's models (0 = the blade, 1 = the sheath), 0 = none / gone.
uintptr_t weapon_model(uintptr_t player, int which);

} // namespace own_object
