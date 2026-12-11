#pragma once
// The record a session carries per player per frame: the live pad state (sDevil4Pad
// ::mpInstance 0xE559C4, the same read CoopPads.cpp:65 does). With the input prediction
// window at 0 these are confirmed inputs, so a re-simulation replays exactly what the
// player pressed.
//
// v3 (36 bytes: 4 button words + 4 stick floats + 2 trigger bytes + tail pad): buttons + sticks + the RAW TRIGGER values. mPress is NOT transmitted - it
// is a pure function of the on-bits and the triggers (fill_stand_in's rule, CoopPads.cpp:
// 205: 1.0 per held bit, L2/R2 from the trigger bytes), so write_input_to_pad derives it
// identically on every machine per tick. The 32-byte v1 record never carried the triggers,
// which is what split the machines the moment triggers (attack buttons) were used - and
// transmitting the live mPress instead (v2) desynced from frame 0, because each machine's
// pad update phases it differently. Everything else cPeripheral::update reads (on/trg/rel,
// sticks) is here; mpPad and mVibInfo stay off the wire (pointer / rumble presentation).
#include <cstdint>
#include "sdk/Pad.hpp"
#include "sdk/NetInput.hpp"

struct NetplayInputInfo {
    uint32_t mBtnOn;            // cPadInfo::mBtn.on  - buttons held
    uint32_t mBtnTrg;           // cPadInfo::mBtn.trg - buttons that just pressed
    uint32_t mBtnRel;           // cPadInfo::mBtn.rel - buttons that just released
    uint32_t mBtnRep;           // cPadInfo::mBtn.rep - repeat-held buttons
    float mAnlgX, mAnlgY;       // cPadInfo::mAnlg[0] - left stick
    float mAnlgRX, mAnlgRY;     // cPadInfo::mAnlg[1] - right stick
    uint8_t mTrgL;              // PAD_DATA::Lz - left trigger raw (0-255)
    uint8_t mTrgR;              // PAD_DATA::Rz - right trigger raw
    uint8_t mFlags;             // kInputPause: this player asks for a pause (Esc / Start, their trainer open, their pause hotkey)
    uint8_t mRules;             // player 1's: the host rules version in force (host_rules); 0 for the others
    // what mods read from this player's own keyboard and mouse, and his third-person aim (net_input::Record, flat: the
    // serializer counts plain members)
    uint32_t mModKeys;          // a bit per net_input key
    uint32_t mAimFlags;         // 1 aiming, 2 the gun (left mouse button) held
    float mAimYaw, mAimPitch;   // his aim
};
static_assert(sizeof(NetplayInputInfo) == 52, "input record layout (52 bytes, sent whole)");

constexpr uint8_t kInputPause = 1;
constexpr uint32_t kPadStart = 0x8;   // cPadInfo::mBtn: Start

void put_mod_input(NetplayInputInfo& out, const net_input::Record& r);
net_input::Record mod_input_of(const NetplayInputInfo& in);

sDevil4Pad* game_pad();
void fill_live_input(NetplayInputInfo& input, sDevil4Pad* pad);
sDevil4Pad* netplay_pad_for(int control);
void fill_live_input_control(NetplayInputInfo& input, int control);
void write_input_to_pad(const NetplayInputInfo& recorded, sDevil4Pad* pad);
void apply_recorded_input(const unsigned char* inputs);
void apply_recorded_input_control(const NetplayInputInfo& recorded, int control);
void random_online_input(NetplayInputInfo& input, int control);
void random_move_input(NetplayInputInfo& input, int control);
void quantize_stick(float& x, float& y);
