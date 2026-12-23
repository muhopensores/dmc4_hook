#include "PlayerCalls.hpp"

namespace player_calls {
namespace {

template <typename T> T& at(uintptr_t base, uintptr_t offset) { return *reinterpret_cast<T*>(base + offset); }

constexpr uintptr_t kPos = 0x30, kRotNow = 0x1710;
constexpr uintptr_t kCollMgr = 0x1E8C;
// mSJumpParam
constexpr uintptr_t kSJumpValid = 0x1520, kSJumpEvent = 0x1521, kSJumpSpeedXz = 0x1524, kSJumpSpeedY = 0x1528,
                    kSJumpAddY = 0x152C, kSJumpAngle = 0x1530, kSJumpFrom = 0x1540;
constexpr int kActStingerJump = 9;
// the mash
constexpr uintptr_t kRendaMin = 0x1F10, kRendaMaxLow = 0x1F14, kRendaMaxMid = 0x1F18, kRendaMaxHigh = 0x1F1C,
                    kRendaLevel = 0x1F20, kRendaCommand = 0x1F21;
// the Devil Trigger stats
constexpr uintptr_t kMgrDevilFlag = 0x3E, kMgrDamageMode = 0x40;   // uCollisionMgr: the DT flag, the damage mode (1 DT_DANTE)
constexpr uintptr_t kMgrDamageScale = 0x44;                        // ... mDamageValueCorrect
constexpr uintptr_t kActionData = 0x1DD0;   // mpActDataTbl: kActionData* {air hikes, wall jumps, wall hikes}
constexpr uintptr_t kActionDataDevil = 0xC41678, kActionDataHuman = 0xC3FE9C;   // Dante's: 2 air hikes in DT
// the .dfd (rDefendStatus): its entry table, an entry's data; the entry in use (2 = DT's super armour, 0 = human)
constexpr uintptr_t kDefendData = 0x1684, kDefendEntries = 0x64, kDefendEntryData = 0xC, kDefendNow = 0x166C;
// rDefendStatusData: +0x6C the file's buffer (u16 entry count at +6), +0x64 the cDefendStatus* per entry (loader
// 0x4693D0); the player's entry in use (+0x166C) is written only by setup (entry 0), reqDante / reqMajin (0 / 2),
// setAreaTransfer and the boss's setDefendStatus
constexpr uintptr_t kDefendFile = 0x6C, kDefendFileCount = 6;
// mProcSpdCtrl: mParam[0] (move flag, now, target), mParam[1].mNow, mpWorkRate (cWorkRate*, +4 its rate)
constexpr uintptr_t kSpeedMove = 0x1460, kSpeedNow = 0x1464, kSpeedTarget = 0x1468, kSpeedOtherNow = 0x1474;
constexpr uintptr_t kSpeedWorkRate = 0x145C, kWorkRateRate = 4;
constexpr float kDevilSpeed = 1.1f;

void set_action(uintptr_t player, int action) {   // uPlayer::setAction, vtable slot 101
    using SetAction = void(__fastcall*)(uintptr_t, void*, int);
    reinterpret_cast<SetAction>((*reinterpret_cast<const uintptr_t* const*>(player))[101])(player, nullptr, action);
}

} // namespace

bool stinger_wall(uintptr_t player) {
    uint8_t found = 0;
    const uintptr_t check_wall = 0x00804C90;   // eax = the player; al
    __asm {
        pushad
        mov eax, player
        call check_wall
        mov found, al
        popad
    }
    return found != 0;
}

// The yaw is his facing (mRotate.mNow), read from memory again after the call: a float local can live in an xmm
// register across an __asm block, and checkStingerJump uses them (the jump took garbage angles until 2026-12-05).
bool stinger_jump(uintptr_t player, float speed_xz, float speed_y, float add_y) {
    const uint32_t yaw_bits = at<uint32_t>(player, kRotNow);
    uint8_t ledge = 0;
    const uintptr_t check_jump = 0x00804020;   // eax = the player, push the yaw; al
    __asm {
        pushad
        mov eax, player
        push yaw_bits
        call check_jump
        mov ledge, al
        popad
    }
    if (ledge != 1) {
        return false;
    }
    at<uint32_t>(player, kSJumpAngle) = at<uint32_t>(player, kRotNow);
    at<float>(player, kSJumpSpeedXz) = speed_xz;
    at<float>(player, kSJumpSpeedY) = speed_y;
    at<float>(player, kSJumpAddY) = add_y;
    at<uint8_t>(player, kSJumpValid) = 1;
    at<uint8_t>(player, kSJumpEvent) = 0;
    for (uintptr_t axis = 0; axis < 3; ++axis) {
        at<float>(player, kSJumpFrom + 4 * axis) = at<float>(player, kPos + 4 * axis);
    }
    set_action(player, kActStingerJump);
    const uintptr_t move_jump = 0x008227E0;   // eax = the player
    __asm {
        pushad
        mov eax, player
        call move_jump
        popad
    }
    return true;
}

void renda_set(uintptr_t player, int level, float min_time, float max_low, float max_mid, float max_high) {
    at<float>(player, kRendaMin) = min_time;
    at<float>(player, kRendaMaxLow) = max_low;
    at<float>(player, kRendaMaxMid) = max_mid;
    at<float>(player, kRendaMaxHigh) = max_high;
    at<uint8_t>(player, kRendaLevel) = (uint8_t)level;
    at<uint8_t>(player, kRendaCommand) = (uint8_t)level;
}

bool renda_check(uintptr_t player) {
    uint8_t result = 0;
    const uintptr_t check_renda = 0x00803E80;   // esi = the player; al
    __asm {
        pushad
        mov esi, player
        call check_renda
        mov result, al
        popad
    }
    return result != 0;
}

void clear_motion_attr(uintptr_t player, uint32_t bits) {
    const uintptr_t clear_attr = 0x00821400;   // eax = the player, dx = the bits
    __asm {
        pushad
        mov eax, player
        mov edx, bits
        call clear_attr
        popad
    }
}

void devil_stats(uintptr_t player, bool devil) {
    if (const uintptr_t manager = at<uintptr_t>(player, kCollMgr)) {
        at<uint8_t>(manager, kMgrDevilFlag) = devil ? 1 : 0;
        at<uint32_t>(manager, kMgrDamageMode) = devil ? 1 : 0;
    }
    at<uintptr_t>(player, kActionData) = devil ? kActionDataDevil : kActionDataHuman;
    if (const uintptr_t defend = at<uintptr_t>(player, kDefendData)) {
        const uintptr_t* entries = at<const uintptr_t*>(defend, kDefendEntries);
        const uintptr_t entry = entries ? entries[devil ? 2 : 0] : 0;
        at<uintptr_t>(player, kDefendNow) = entry ? at<uintptr_t>(entry, kDefendEntryData) : 0;
    }
    at<uint8_t>(player, kSpeedMove) = 0;
    const float rate = devil ? kDevilSpeed : 1.0f;
    at<float>(player, kSpeedTarget) = rate;
    at<float>(player, kSpeedNow) = rate;
    if (const uintptr_t work_rate = at<uintptr_t>(player, kSpeedWorkRate)) {
        at<float>(work_rate, kWorkRateRate) = rate * at<float>(player, kSpeedOtherNow);
    }
}

bool defend_entry(uintptr_t player, int index) {
    const uintptr_t defend = at<uintptr_t>(player, kDefendData);
    if (!defend || index < 0) return false;
    const uintptr_t file = at<uintptr_t>(defend, kDefendFile);
    const uintptr_t* entries = at<const uintptr_t*>(defend, kDefendEntries);
    if (!file || !entries || index >= (int)at<uint16_t>(file, kDefendFileCount)) return false;
    const uintptr_t entry = entries[index];
    if (!entry || !at<uintptr_t>(entry, kDefendEntryData)) return false;
    at<uintptr_t>(player, kDefendNow) = at<uintptr_t>(entry, kDefendEntryData);
    return true;
}

void set_damage_scale(uintptr_t player, float scale) {
    if (const uintptr_t manager = at<uintptr_t>(player, kCollMgr)) {
        at<float>(manager, kMgrDamageScale) = scale;
    }
}

} // namespace player_calls
