#pragma once
// net_input - what mods read from this machine's own devices (keyboard keys, mouse buttons, the third-person aim), carried
// in netplay's input record (CoopOnline's NetplayInputInfo::mMod) so every machine simulates the same for the player who
// pressed them. Off netplay a key is read live, for the player with the keyboard (player_info::has_keyboard).
//
// Under netplay CoopOnline samples them once per presented frame at the input capture, outside the tick, for this
// machine's player, and before every tick (re-simulated ones too) puts each player's recorded values back here, so a
// mod asks inside the tick and gets the answer of that player's machine for that frame.
#include <cstdint>

namespace net_input {

constexpr int kPlayers = 4;

// The third-person aim (ThirdPersonAim): this machine's player's aim button and the turn his mouse and right stick gave
// it; the ticks aim from it (the camera line runs in them under netplay).
struct Aim {
    uint8_t aiming = 0;          // he aims
    uint8_t fire = 0;            // the gun held (the left mouse button)
    uint8_t pad[2] = {};
    float yaw = 0.0f;            // the aim's yaw (the game's convention: dir = (sin, 0, cos))
    float pitch = 0.0f;          // up positive
};
struct Record {
    uint32_t keys = 0;           // a bit per add_key
    Aim aim;
};
static_assert(sizeof(Aim) == 12 && sizeof(Record) == 16, "net_input::Record travels in the input record");

// A key the mod reads itself. `sample(index)` reads this machine's device now, with the mod's own rules (the game window
// in front, the menu closed); `index` is the mod's (Gerb's row ...). Returns the bit, -1 when all 32 are taken.
using KeyFn = bool (*)(int index);
int add_key(const char* owner, KeyFn sample, int index = 0);
bool held(uintptr_t player, int bit);   // in the tick: that player's key is down

// The aim: `sample` fills this machine's player's aim from his camera (ThirdPersonAim registers it).
using AimFn = void (*)(uintptr_t player, Aim& out);
void set_aim_source(AimFn sample);
bool aim(uintptr_t player, Aim& out);   // under netplay that player's recorded aim (true); off netplay false: the live state

// This machine's keyboard and mouse belong to `player`: off netplay the player with the keyboard, under netplay this
// machine's player (for what only this machine shows or samples: the camera, the capture).
bool devices(uintptr_t player);

// CoopOnline
void capture(int local_control, uintptr_t local_player, Record& out);   // this machine's player, at the input capture
void apply(int control, const Record& in);                              // before a tick: that player's recorded values

} // namespace net_input
