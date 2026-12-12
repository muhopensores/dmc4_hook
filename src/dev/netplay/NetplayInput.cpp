#include "dev/netplay/NetplayInput.hpp"
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/coop/Coop.hpp"
#include "dev/coop/CoopPads.hpp"
#include "dev/netplay/BattleSnapshot.hpp"

void put_mod_input(NetplayInputInfo& out, const net_input::Record& r)
{
    out.mModKeys = r.keys;
    out.mAimFlags = (r.aim.aiming ? 1u : 0u) | (r.aim.fire ? 2u : 0u);
    out.mAimYaw = r.aim.yaw;
    out.mAimPitch = r.aim.pitch;
}

net_input::Record mod_input_of(const NetplayInputInfo& in)
{
    net_input::Record r;
    r.keys = in.mModKeys;
    r.aim.aiming = (in.mAimFlags & 1u) ? 1 : 0;
    r.aim.fire = (in.mAimFlags & 2u) ? 1 : 0;
    r.aim.yaw = in.mAimYaw;
    r.aim.pitch = in.mAimPitch;
    return r;
}

sDevil4Pad* game_pad()
{
    return *(sDevil4Pad**)netplay_snapshot::kGamePadAddress;
}

void fill_live_input(NetplayInputInfo& input, sDevil4Pad* pad)
{
    input = {};
    if (pad) {
        const cPadInfo& info = pad->mPadInfo[0];
        input.mBtnOn = info.mBtn.on;
        input.mBtnTrg = info.mBtn.trg;
        input.mBtnRel = info.mBtn.rel;
        input.mBtnRep = info.mBtn.rep;
        input.mAnlgX = info.mAnlg[0].x;
        input.mAnlgY = info.mAnlg[0].y;
        input.mAnlgRX = info.mAnlg[1].x;
        input.mAnlgRY = info.mAnlg[1].y;
        // the raw trigger bytes: mPress.L2/R2 are derived from these, and they must travel
        // because the recorded mPress is re-derived per tick on every machine (see v3 note)
        const PAD_DATA& raw = pad->mPad[0].field10_0x15c;
        input.mTrgL = raw.Lz;
        input.mTrgR = raw.Rz;
    }
}

// Control i's pad: CoopPads' stand-in for players 2-4 (and player 1 with an XInput pad
// picked), the game's pad for control 0. Without coop only control 0 exists.
sDevil4Pad* netplay_pad_for(int control)
{
    if (control == 0) {
        Coop* coop = get_coop_mod();
        if (coop && coop->mod_enabled && coop::players[0].xinput >= 0) {
            return coop_pads::pad_for(0);
        }
        return game_pad();
    }
    Coop* coop = get_coop_mod();
    return coop && coop->mod_enabled ? coop_pads::pad_for(control) : nullptr;
}

void fill_live_input_control(NetplayInputInfo& input, int control)
{
    fill_live_input(input, netplay_pad_for(control));
}

// The game reads sDevil4Pad inside the tick, so a re-simulated tick has to see the input
// that was recorded for its own frame (GekkoAdvanceEvent::inputs), not whatever the player
// happens to be holding while the session rolls back.
void write_input_to_pad(const NetplayInputInfo& recorded, sDevil4Pad* pad)
{
    if (!pad) {
        return;
    }
    cPadInfo& info = pad->mPadInfo[0];
    info.mBtn.on = recorded.mBtnOn;
    info.mBtn.trg = recorded.mBtnTrg;
    info.mBtn.rel = recorded.mBtnRel;
    info.mBtn.rep = recorded.mBtnRep;
    info.mAnlg[0].x = recorded.mAnlgX;
    info.mAnlg[0].y = recorded.mAnlgY;
    info.mAnlg[1].x = recorded.mAnlgRX;
    info.mAnlg[1].y = recorded.mAnlgRY;
    // mPress re-derived from the recorded bits + triggers with fill_stand_in's rule, so the
    // tick sees identical values on every machine no matter what each machine's own pad
    // update wrote here this frame (cPeripheral::update memcpy's this block per tick).
    kPressInfo& p = info.mPress;
    p.L2 = recorded.mTrgL * 0.0039215689f;
    p.R2 = recorded.mTrgR * 0.0039215689f;
    const auto on = [held = recorded.mBtnOn](uint32_t bit) { return (held & bit) ? 1.0f : 0.0f; };
    p.Lup = on(0x10);
    p.Lright = on(0x20);
    p.Ldown = on(0x40);
    p.Lleft = on(0x80);
    p.Rup = on(0x1000);
    p.Rright = on(0x2000);
    p.Rdown = on(0x4000);
    p.Rleft = on(0x8000);
    p.L1 = on(0x100);
    p.R1 = on(0x200);
    p.Select = on(0x1);
    p.L3 = on(0x2);
    p.R3 = on(0x4);
}

void apply_recorded_input(const unsigned char* inputs)
{
    if (!inputs) {
        return;
    }
    write_input_to_pad(*(const NetplayInputInfo*)inputs, game_pad());
    net_input::apply(0, mod_input_of(*(const NetplayInputInfo*)inputs));
}

// Online: every player's recorded input goes to their own control's pad. Control 0's also goes to the game's own pad when
// it plays on another: the game's menus read that one, and on each machine it otherwise holds whatever that machine's
// hardware or co-op settings put there.
void apply_recorded_input_control(const NetplayInputInfo& recorded, int control)
{
    sDevil4Pad* pad = netplay_pad_for(control);
    write_input_to_pad(recorded, pad);
    net_input::apply(control, mod_input_of(recorded));
    sDevil4Pad* const live = game_pad();   // read once: the pad pointer does not change inside the call
    if (control == 0 && live && live != pad) {
        write_input_to_pad(recorded, live);
    }
}

void random_online_input(NetplayInputInfo& input, int control)
{
    static uint32_t x = 0x9E3779B9u ^ (uint32_t)(control * 0x85EBCA6Bu + 1);
    static uint32_t previous_on = 0;
    auto next = [] {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return x;
    };
    // each pick is held 4-30 frames, as a player holds buttons and the stick: mispredictions stay near real play's (a
    // new pick every frame would make nearly every remote input one)
    static int hold = 0;
    static uint32_t on = 0;
    static float ax = 0.0f, ay = 0.0f, rx = 0.0f, ry = 0.0f;
    static uint8_t tl = 0, tr = 0;
    if (hold-- <= 0) {
        hold = 4 + (int)(next() % 27);
        on = next() & 0xFFF0u;
        ax = (float)((int)(next() % 2001) - 1000) / 1000.0f;
        ay = (float)((int)(next() % 2001) - 1000) / 1000.0f;
        tl = (uint8_t)next();
        tr = (uint8_t)next();
        // the right stick (the camera) half the time, as a player turns it now and then
        const bool turning = (next() & 1) != 0;
        rx = turning ? (float)((int)(next() % 2001) - 1000) / 1000.0f : 0.0f;
        ry = turning ? (float)((int)(next() % 2001) - 1000) / 1000.0f : 0.0f;
    }
    input.mBtnOn = on;
    input.mBtnTrg = input.mBtnOn & ~previous_on;
    input.mBtnRel = previous_on & ~input.mBtnOn;
    input.mBtnRep = input.mBtnTrg;
    previous_on = input.mBtnOn;
    input.mAnlgX = ax;
    input.mAnlgY = ay;
    input.mAnlgRX = rx;
    input.mAnlgRY = ry;
    input.mTrgL = tl;
    input.mTrgR = tr;
}

// Test switch DMC4_RANDOM_LIVE=moves: input shaped like move commands, so the mods' commands (MoveDef moves, Gerb,
// Gunslinger, Guardian Devil, the styles ...) come up far more often than in random_online_input's mashing. Each pick
// (8-31 frames): lock-on (R1) held 7 times in 10, one stick direction (or none), one button tapped (2-8 frames) or held
// to the pick's end, now and then a second one with it; a quarter of the picks with a direction first push the
// opposite way for 5 frames and press the button at frame 10 (back -> forward + button). Start is never pressed.
void random_move_input(NetplayInputInfo& input, int control)
{
    static uint32_t x = 0x7F4A7C15u ^ (uint32_t)(control * 0x85EBCA6Bu + 1);
    auto next = [] {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return x;
    };
    static const uint32_t kButtons[] = {0x1000, 0x8000, 0x4000, 0x2000, 0x0100, 0x0400, 0x0800, 0x0010, 0x0020,
                                        0x0040, 0x0080, 0x0001, 0x0002, 0x0004};
    constexpr uint32_t kCount = (uint32_t)(sizeof kButtons / sizeof *kButtons);
    constexpr uint32_t kLockOn = 0x0200;
    static uint32_t previous_on = 0, button = 0, second = 0;
    static int left = 0, length = 0, dir = -1, tap_at = 0, tap_len = 0;
    static bool lock = false, rush = false, held = false;
    static float rx = 0.0f, ry = 0.0f;
    if (left <= 0) {
        length = 8 + (int)(next() % 24);
        lock = next() % 10 < 7;
        dir = (int)(next() % 9) - 1;
        rush = dir >= 0 && next() % 4 == 0;
        button = next() % 8 == 0 ? 0 : kButtons[next() % kCount];
        second = next() % 10 == 0 ? kButtons[next() % kCount] : 0;
        held = next() % 5 == 0;
        tap_len = 2 + (int)(next() % 7);
        if (rush) {
            length = std::max(length, 10 + tap_len + 2);
            tap_at = 10;
        } else {
            tap_at = (int)(next() % (uint32_t)std::max(1, length - tap_len));
        }
        const bool turning = next() % 4 == 0;
        rx = turning ? (float)((int)(next() % 2001) - 1000) / 1000.0f : 0.0f;
        ry = turning ? (float)((int)(next() % 2001) - 1000) / 1000.0f : 0.0f;
        left = length;
    }
    const int t = length - left;
    --left;
    const int d = rush && t < 5 ? (dir + 4) % 8 : dir;
    float ax = 0.0f, ay = 0.0f;
    if (d >= 0) {
        ax = std::cos(d * 0.78539816f);
        ay = std::sin(d * 0.78539816f);
    }
    uint32_t on = lock ? kLockOn : 0u;
    if (button && t >= tap_at && (held || t < tap_at + tap_len)) {
        on |= button | second;
    }
    input.mBtnOn = on;
    input.mBtnTrg = on & ~previous_on;
    input.mBtnRel = previous_on & ~on;
    input.mBtnRep = input.mBtnTrg;
    previous_on = on;
    input.mAnlgX = ax;
    input.mAnlgY = ay;
    input.mAnlgRX = rx;
    input.mAnlgRY = ry;
    input.mTrgL = (on & 0x0400) ? 255 : 0;
    input.mTrgR = (on & 0x0800) ? 255 : 0;
}

// A stick as the game reads it: both axes 0 when neither reaches 0.24 (cPeripheral::update 0x7AFD10 and the camera's
// moveRightStickAxis do the same), else each axis in the middle of its 1/127 step (the game reads x * 127 as an int).
// Sent this way, a stick that rests or wobbles within a step no longer changes the input every frame: the other machines
// predict the last input, and each change was a misprediction, a rollback and a jolt of the remote player.
void quantize_stick(float& x, float& y)
{
    if (std::fabs(x) < 0.24f && std::fabs(y) < 0.24f) {
        x = y = 0.0f;
        return;
    }
    const auto step = [](float v) {
        const float s = std::trunc(std::clamp(v, -1.0f, 1.0f) * 127.0f);
        return s == 0.0f ? 0.0f : (s + (s > 0.0f ? 0.5f : -0.5f)) / 127.0f;
    };
    x = step(x);
    y = step(y);
}
