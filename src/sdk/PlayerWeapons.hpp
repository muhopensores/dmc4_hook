#pragma once
#include <cstdint>

// Plugin weapon classes (Vibed/Vergil/v5_weapons.md): real DX9 uPlWeapon objects (ctor 0x831B50, 0x13A0 bytes, vtable
// 0xBE97B0) in a player's cWeaponCtrl (+0x1D88: mpWeapon[7] +0x1D90), so the game's own weapon switching
// (cWeaponCtrl::update 0x7B0F10: slot 83 setEnable, then the player's slots 141 / 140), attack rows with a weapon word
// (slot 111 against mShortId / mLongId), getHeldWeapon, the lock-on pose (a long weapon's mIsPose) and MoveDef's held
// weapon work for a custom character. The object itself draws nothing: a class shows its models through
// sdk/ModelAttach from its callbacks (SE's Beowulf and summoned-sword dummy have no model either).
//
// Object layout: uPlWeapon (+0x1370 mID, +0x1378 mpParent, +0x137C mIsEnable, +0x137D mIsPose), then +0x13A0 this
// module's tag and class, +0x13B0 the class's fields (zeroed). Each class has its own vtable copy (slots 0 destructor,
// 4 getDTI, 5 setup, 9 draw, 29 updateMaterial, 77 update, 79 updateMatrix, 83 setEnable) and a DTI node under
// uPlWeapon (0xE5ABB0) named after it, made on first use. Objects come from the unit allocator as the game's
// setup<T> makes them (player heap: rollback snapshots them); ~cWeaponCtrl deletes them through slot 0.
namespace player_weapons {

struct Class {
    const char* name = "";       // its DTI class name (MoveDef weapon_class)
    uint32_t fields_size = 0;
    void (*setup)(uintptr_t weapon, void* fields, uintptr_t player, void* user) = nullptr;            // made
    void (*update)(uintptr_t weapon, void* fields, uintptr_t player, void* user) = nullptr;           // each tick, enabled
    void (*enable)(uintptr_t weapon, void* fields, uintptr_t player, int on, void* user) = nullptr;   // switched to / away
    void (*destroy)(uintptr_t weapon, void* fields, uintptr_t player, void* user) = nullptr;          // its player deleted
    void* user = nullptr;
};

int register_class(const Class& c);           // the class index, -1 = refused (a class of that name exists)
int find_class(const char* name);             // -1 = none

// A weapon of class `cls` with id `id` in the player's first free cWeaponCtrl slot; its setup callback runs. `pose`
// (long weapons): mIsPose, the lock-on stance. 0 = no free slot / no memory.
uintptr_t create(uintptr_t player, int cls, int id, bool pose);

bool is_plugin_weapon(uintptr_t weapon);
void* fields(uintptr_t weapon);               // nullptr if not a plugin weapon
uintptr_t of(uintptr_t player, int id);       // the player's weapon with that mID, 0 = none
int id_of(uintptr_t weapon);

// +1 / -1 along the player's short change list (+0x1DAC): mShortId changes and the switch is requested
// (mIsChangeEnable): cWeaponCtrl::update swaps on its next run. 1 = changed.
int change_short(uintptr_t player, int step);
// at a player's setup (sdk/OwnObject): it asks for the weapons its player index held last with that character (a room
// change, a retry), at its first weapon update once the index is known. For the session only (SE: the save).
void restore_held(uintptr_t player);

} // namespace player_weapons
