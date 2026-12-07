#pragma once
#include <cstddef>

typedef signed char schar;
typedef unsigned char uchar, undefined;
typedef unsigned int uint;
typedef unsigned short ushort;

struct kSaveDataCommon {
    bool mIsMajin;
    bool mHaveWJump;
    bool mHaveEmJump;
    bool mHaveDash;
    bool mHaveOrbDraw;
    bool mHaveDtgGuageDown;
    uint mShortWeaponId;
    uint mLongWeaponId;
    int mHaveSkillNum;
    int mProudSoulCnt;
    uint mAtckFlag[8];
};
static_assert(sizeof(kSaveDataCommon) == 0x38);

struct kSaveDataDante {
    bool mHaveGmJump;
    bool mHaveEmHike;
    bool mHaveAirEsc;
    bool mIsStyleTs;
    bool mIsStyleRg;
    bool mIsStyleGs;
    bool mIsStyleSm;
    bool mIsStyleYt;
    bool mIsWeaponGm;
    bool mIsWeaponPd;
    bool mIsWeaponLf;
    int mStyleTsLv;
    int mStlyeRgLv;
    int mStyleGsLv;
    int mStyleSmLv;
    int mStyle;
};

struct kSaveDataNero {
    bool mHaveJustEscape;
    bool mHaveSearchSecretMission;
    bool mHaveEnemyBlock;
    bool mHaveJustFollowThrough;
    schar mLongGrabLv;
    schar mExceedLv;
    schar mJustEscapeLv;
};

struct kButtonData {
    uint mActBtn[17];
    uint mActBtnKB[25];
};

struct kDanteData {
    kSaveDataCommon mCommon;
    kSaveDataDante mProper;
    kButtonData mBtn;
};

struct kNeroData {
    kSaveDataCommon mCommon;
    kSaveDataNero mProper;
    kButtonData mBtn;
};
static_assert(sizeof(kButtonData) == 0xA8);
static_assert(sizeof(kDanteData) == 0x100);
static_assert(sizeof(kNeroData) == 0xE8);

// sSave (DX9, sSave::mpInstance 0xE558C8): the live save data. Only what the hook reads is laid out; the rest is
// padding. Bindings: Vibed/RE/key_config.md section 4 (mBtn = mActBtn[17] pad masks, mActBtnKB[25] VK codes).
struct sSave {
    uchar pad_0[0xD8];
    kDanteData mDante;   // 0xD8 (mBtn 0x130)
    kNeroData mNero;     // 0x1D8 (mBtn 0x218)
    static sSave* instance() { return *reinterpret_cast<sSave**>(0xE558C8); }
};
static_assert(offsetof(sSave, mDante) == 0xD8);
static_assert(offsetof(sSave, mNero) == 0x1D8);
static_assert(offsetof(sSave, mDante.mBtn) == 0x130);
static_assert(offsetof(sSave, mNero.mBtn) == 0x218);
