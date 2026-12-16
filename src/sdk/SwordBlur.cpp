#include "SwordBlur.hpp"
#include "Devil4.hpp"
#include <cstring>
#include <vector>

namespace sword_blur {

namespace {
// DX9 (uPlWpRevellion::setup 0x839220 / update 0x839340, uPlSwordBlur 0x831160..0x831B00)
constexpr uintptr_t fn_ctor         = 0x00831160;   // uPlSwordBlur(kParam@ecx, actor@eax, this@esi, model), retn 4
constexpr size_t    kBlurSize       = 124;          // what the weapons allocate (UnitAllocator, align 16)
constexpr int       kBlurLine       = 0x14;         // its handlers go on 0x15 at its setup
constexpr uintptr_t kLevelNum       = 0x64, kHandlers = 0x74;   // uPlSwordBlur::mLevelNum, mpHandler[2]
constexpr uintptr_t kKillSlot       = 12;           // vtable: uPlSwordBlur::kill 0x831240 (thiscall)
// a handler (uEfctBlurHandler): what update writes to start it / let it fade / setHide 0x8317B0 to hide it
constexpr uintptr_t kHFlags = 0x04, kHState = 0x16, kHSubState = 0x17, kHPosCount = 0x248, kHFadeFlag = 0x265;
constexpr uintptr_t kHPerge = 0x2D0, kHHide0 = 0x254;   // mPerge (byte); setHide clears 4 dwords from +0x254
constexpr uint32_t  kHDraw = 0x800;
// the owner's motion and its second event table's cached value (uModel::Motion::mSequence[1], 0xC8 + 4)
constexpr uintptr_t kMotion = 0x28A4, kSequence1 = 0xCC;
constexpr uint32_t  kTrailBit = 0x80000000u;        // kMotSeqParam 0xC77838 = {page 1, bit 31, 1}
// the player's weapons (cWeaponCtrl::mpWeapon[7] at uPlayer +0x1D90) with their own blurs
constexpr uintptr_t kWeapons = 0x1D90;
constexpr int       kWeaponCount = 7;
struct WeaponBlur { uintptr_t vtable, blur; };
constexpr WeaponBlur kWeaponBlurs[] = {
    { 0x00BEA898, 0x17A0 },   // uPlWpRevellion
    { 0x00BEA6C8, 0x13A0 },   // uPlWpRedQueen
    { 0x00BE6548, 0x13A0 },   // uPlWpCaliburn
};

template <class T> T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

// uPlSwordBlur::kParam (0x50) and the levels it points at: kept for good, one per distinct set-up (the blur reads them
// at its setup and keeps the pointer)
struct Params {
    char efl[64];
    uint32_t parent_type;   // 0: none of the weapons' blur-type switching
    uint32_t level_num;
    const Level* levels[2];
    Level data[2];
};
static_assert(offsetof(Params, levels) == 0x48);
std::vector<Params*> g_params;

const Params* params_for(const char* efl, const Level* levels, int count) {
    Params want{};
    strncpy_s(want.efl, efl, _TRUNCATE);
    want.level_num = (uint32_t)count;
    for (int i = 0; i < count; ++i) want.data[i] = levels[i];
    for (Params* p : g_params)
        if (std::memcmp(p->efl, want.efl, sizeof want.efl) == 0 && p->level_num == want.level_num &&
            std::memcmp(p->data, want.data, sizeof want.data) == 0)
            return p;
    auto* p = new Params(want);
    for (int i = 0; i < count; ++i) p->levels[i] = &p->data[i];
    g_params.push_back(p);
    return p;
}

uintptr_t construct(uintptr_t memory, const Params* params, uintptr_t actor, uintptr_t model) {
    uintptr_t result = 0;
    const uintptr_t fn = fn_ctor;
    __asm {
        pushad
        mov ecx, params
        mov eax, actor
        mov esi, memory
        push model
        call fn
        mov result, eax
        popad
    }
    return result;
}

void for_handlers(uintptr_t blur, void (*fn)(uintptr_t)) {
    const uint32_t n = at<uint32_t>(blur, kLevelNum);
    for (uint32_t i = 0; i < n && i < 2; ++i)
        if (const uintptr_t h = at<uintptr_t>(blur, kHandlers + 4 * i)) fn(h);
}

void handler_on(uintptr_t h) {      // update 0x83942D
    at<uint32_t>(h, kHFlags) |= kHDraw;
    at<uint8_t>(h, kHState) = 1;
    at<uint8_t>(h, kHSubState) = 0;
    at<uint32_t>(h, kHPosCount) = 0;
    at<uint8_t>(h, kHFadeFlag) = 0;
}
void handler_fade(uintptr_t h) {    // update's off branch (the sword still shown)
    if (at<uint8_t>(h, kHPerge) == 1) at<uint8_t>(h, kHFadeFlag) = 1;
    at<uint8_t>(h, kHState) = 3;
    at<uint8_t>(h, kHSubState) = 0;
}
void handler_hide(uintptr_t h) {    // setHide 0x8317B0
    at<uint32_t>(h, kHFlags) &= ~kHDraw;
    at<uint8_t>(h, kHState) = 0;
    at<uint8_t>(h, kHSubState) = 0;
    for (int i = 0; i < 4; ++i) at<uint32_t>(h, kHHide0 + 4 * i) = 0;
}

// the owner's own sword blurs out of sight (each frame: its weapon starts them again on the flag's rising edge only)
void hide_weapon_blurs(uintptr_t owner) {
    for (int w = 0; w < kWeaponCount; ++w) {
        const uintptr_t weapon = at<uintptr_t>(owner, kWeapons + 4 * w);
        if (!weapon) continue;
        for (const WeaponBlur& known : kWeaponBlurs) {
            if (at<uintptr_t>(weapon, 0) != known.vtable) continue;
            const uintptr_t blur = at<uintptr_t>(weapon, known.blur);
            if (!blur) continue;
            const uint32_t n = at<uint32_t>(blur, kLevelNum);
            for (uint32_t i = 0; i < n && i < 2; ++i) {
                const uintptr_t h = at<uintptr_t>(blur, kHandlers + 4 * i);
                if (h && (at<uint8_t>(h, kHState) != 0 || (at<uint32_t>(h, kHFlags) & kHDraw))) handler_hide(h);
            }
        }
    }
}
} // namespace

uintptr_t create(uintptr_t model, uintptr_t owner, const char* efl, const Level* levels, int level_count) {
    if (!model || !owner || !efl || !*efl || !levels || level_count < 1 || level_count > 2) return 0;
    if (std::strlen(efl) >= 64) return 0;
    const Params* params = params_for(efl, levels, level_count);
    const uintptr_t memory = (uintptr_t)devil4_sdk::mt_allocate_heap(kBlurSize, 16);
    if (!memory) return 0;
    std::memset((void*)memory, 0, kBlurSize);
    const uintptr_t blur = construct(memory, params, owner, model);
    if (!blur) return 0;
    devil4_sdk::sUnit_spawn((void*)blur, kBlurLine);
    return blur;
}

void update(uintptr_t blur, uintptr_t owner, uint32_t& was_on) {
    if (!blur || !owner) return;
    hide_weapon_blurs(owner);
    const uintptr_t motion = at<uintptr_t>(owner, kMotion);
    const bool on = motion && (at<uint32_t>(motion, kSequence1) & kTrailBit) != 0;
    if (on == (was_on != 0)) return;
    if (!at<uintptr_t>(blur, kHandlers)) return;   // its setup (first move) hasn't made the handlers yet
    for_handlers(blur, on ? handler_on : handler_fade);
    was_on = on ? 1 : 0;
}

void kill(uintptr_t blur) {
    if (!blur) return;
    const uintptr_t fn = at<uintptr_t>(at<uintptr_t>(blur, 0), kKillSlot * 4);
    ((void(__fastcall*)(uintptr_t, int))fn)(blur, 0);
}

} // namespace sword_blur
