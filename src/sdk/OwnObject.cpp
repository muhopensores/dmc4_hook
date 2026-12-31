#include "OwnObject.hpp"
#include "Bindings.hpp"
#include "../utility/FunctionHook.hpp"
#include "../utility/Patch.hpp"
#include "Devil4.hpp"
#include "PlayerTypes.hpp"
#include "PlayerClasses.hpp"
#include "CharacterFiles.hpp"
#include "ModelAttach.hpp"
#include "PlayerWeapons.hpp"
#include "FrameHooks.hpp"
#include "SpineAim.hpp"
#include <spdlog/spdlog.h>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#undef naked
#define naked __declspec(naked)

namespace own_object {
namespace {

// a player whose object isn't its role's class (an own-object class): the game's Dante / Nero code must skip it
bool __stdcall not_base(uintptr_t player) {
    return player && !player_types::has_base_object(player);
}
bool local_not_base() {
    return not_base((uintptr_t)devil4_sdk::get_local_player());
}

uintptr_t ret_damage, ret_weapon_tbl, ret_yamato_style, ret_save;

// uDamage::calcEmPlCorrect 0x51BB73 `cmp dword ptr [edi+1494h], 0` (edi = the player): the Royal Guard block (slots
// 182-184, Dante's mReleaseTimer +0x14CD0) is skipped for an own object, as for a non-Dante player
naked void detour_damage() {
    __asm {
        pushad
        push edi
        call not_base
        test al, al
        popad
        jnz skip
        jmp dword ptr [ret_damage]
    skip:
        push 0x0051BC03
        ret
    }
}

// script opcode 0x4E, 0x44CBBB (cases 3-5: setWeaponTbl) and 0x44CC0E (case 6: setYamatStyle), `cmp dword ptr
// [eax+1494h], 0` (eax = the player): an own object takes the interpreter's default path 0x44DCBC
naked void detour_weapon_tbl() {
    __asm {
        pushad
        push eax
        call not_base
        test al, al
        popad
        jnz skip
        jmp dword ptr [ret_weapon_tbl]
    skip:
        push 0x0044DCBC
        ret
    }
}
naked void detour_yamato_style() {
    __asm {
        pushad
        push eax
        call not_base
        test al, al
        popad
        jnz skip
        jmp dword ptr [ret_yamato_style]
    skip:
        push 0x0044DCBC
        ret
    }
}

// sMediator::savePlayerParam 0x494838 `fld dword ptr [esi+14DACh]` (esi = the player): an own object saves no Royal
// Guard / Pandora gauge (the function's end 0x49484A)
naked void detour_save() {
    __asm {
        pushad
        push esi
        call not_base
        test al, al
        popad
        jnz skip
        jmp dword ptr [ret_save]
    skip:
        push 0x0049484A
        ret
    }
}

// uCockpitDante's vtable 0xBC7448: slot 46 (+0xB8, retn 4) the Pandora gauge, 47 (+0xBC, retn 4) the Royal Guard gauge,
// 48 (+0xC0, retn) the style levels: they read Dante's members and call slot 181 on sMediator's player
constexpr uintptr_t kCockpitVtable = 0x00BC7448;
uintptr_t g_cockpit_orig[3];
void __fastcall cockpit_46(void* self, void*, int a) {
    if (local_not_base()) return;
    ((void(__fastcall*)(void*, void*, int))g_cockpit_orig[0])(self, nullptr, a);
}
void __fastcall cockpit_47(void* self, void*, int a) {
    if (local_not_base()) return;
    ((void(__fastcall*)(void*, void*, int))g_cockpit_orig[1])(self, nullptr, a);
}
void __fastcall cockpit_48(void* self, void*) {
    if (local_not_base()) return;
    ((void(__fastcall*)(void*, void*))g_cockpit_orig[2])(self, nullptr);
}

// Lock-on without a gun. The game ties lock-on to the long weapon: uPlayer::main's checkPose (0x7A82E7, `cmp
// [edi+1DB8h], ebp`: mLongId = -1 -> mPose.stat +0x16D0 never set, and updateLockOn (slot 175) needs it) and the stance
// actions checkPoseBegin / End / RunBegin / RunEnd (0x803994 / 0x8039F3 / 0x803A44 / 0x803B14, `cmp [reg+1DB8h], -1`)
// refuse a player without one, and setPoseWeapon 0x7AADE0 wants the weapon object enabled. SE does the same (Vergil
// passes with his summoned swords, ID_VERGIL_GEN_EI_SWORD). An own object passes the five checks (jumping past the
// compare with ZF clear: "has one") and setPoseWeapon succeeds without a weapon (its id +0x16D8 stays -1, which no
// uPlayer code reads).
uintptr_t ret_lock_main, ret_pose_begin, ret_pose_end, ret_pose_run_begin, ret_pose_run_end, ret_pose_weapon;
// ... and only with a lock-on stance table (+0x16DC, the motions uPlayer::setPoseMotion 0x7AB130 plays; slot 140
// setupLongWeaponChange sets it with the angle limits +0x16E8 / +0x16EC it divides by): without one, the stance read a
// null table (Vergil's lock-on crash, 2026-12-05, before setup ran slot 140)
bool __stdcall own_lockon(uintptr_t player) {
    return not_base(player) && *reinterpret_cast<const uintptr_t*>(player + 0x16DC) != 0;
}
// kLockOnNoStance (API 33: Ryu runs freely with lock-on held): main's checkPose keeps refusing it (own_lockon: no
// stance table), so mPose.stat +0x16D0 stays 0 and the shared code that turns lock-on into the stance never does
// (setActionFootwork 0x7AA2CC -> setPoseMotion + action 13, which read the null table: the first test crashed there;
// setActionFall, checkRunBegin / End). Only updateLockOn 0x820840 wants stat: at its compare (0x82089B) the class skips
// it, so the lock-on button alone (its next test, +0x140C & 0x10) picks the target.
bool __stdcall lockon_no_stance(uintptr_t player) {
    return not_base(player) && player_classes::has_flag(player, player_classes::kLockOnNoStance);
}
uintptr_t ret_lockon_stat;   // the original compare (cmp [edi+16D0h], ebx), then 0x8208A1's jz
naked void lockon_stat() {
    __asm {
        pushad
        push edi
        call lockon_no_stance
        test al, al
        popad
        jz original
        push 0x008208A7
        ret
    original:
        jmp dword ptr [ret_lockon_stat]
    }
}
#define OWN_HAS_GUN(name, reg, after, check)                                                                                    \
    naked void name() {                                                                                                \
        __asm { pushad }                                                                                               \
        __asm { push reg }                                                                                             \
        __asm { call check }                                                                                           \
        __asm { test al, al }                                                                                          \
        __asm { popad }                                                                                                \
        __asm { jnz own }                                                                                              \
        __asm { jmp dword ptr [ret_##name] }                                                                           \
        __asm { own: }                                                                                                 \
        __asm { push after }                                                                                           \
        __asm { test esp, esp }                                                                                        \
        __asm { ret }                                                                                                  \
    }
OWN_HAS_GUN(lock_main, edi, 0x007A82ED, own_lockon)
OWN_HAS_GUN(pose_begin, esi, 0x0080399B, own_lockon)
OWN_HAS_GUN(pose_end, edi, 0x008039FA, own_lockon)
OWN_HAS_GUN(pose_run_begin, esi, 0x00803A4B, own_lockon)
OWN_HAS_GUN(pose_run_end, esi, 0x00803B1B, own_lockon)
#undef OWN_HAS_GUN
// setPoseWeapon 0x7AADE0 (usercall, edi = the player, returns al)
naked void pose_weapon() {
    __asm {
        call dword ptr [ret_pose_weapon]
        test al, al
        jnz done
        pushad
        push edi
        call own_lockon
        test al, al
        popad
        jz done
        mov al, 1
    done:
        ret
    }
}

std::vector<std::unique_ptr<FunctionHook>> g_hooks;
std::vector<Patch::Ptr> g_patches;
int g_state = 0;   // 0 not tried, 1 in, -1 failed

bool hook(uintptr_t at, void* detour, uintptr_t* ret, const char* what) {
    auto h = std::make_unique<FunctionHook>(at, detour);
    if (!h->create()) {
        spdlog::error("OwnObject: no hook at {:x} ({})", at, what);
        return false;
    }
    *ret = h->get_original();
    g_hooks.push_back(std::move(h));
    return true;
}

Patch::Ptr slot_patch(uintptr_t slot_addr, uintptr_t fn) {
    std::vector<int16_t> bytes;
    for (int i = 0; i < 4; ++i) bytes.push_back((int16_t)((fn >> (8 * i)) & 0xFF));
    return Patch::create(slot_addr, bytes, true);
}

} // namespace

bool install() {
    if (g_state) {
        return g_state > 0;
    }
    bool ok = hook(0x51BB73, (void*)&detour_damage, &ret_damage, "uDamage::calcEmPlCorrect Royal Guard block") &&
              hook(0x44CBBB, (void*)&detour_weapon_tbl, &ret_weapon_tbl, "opcode 0x4E setWeaponTbl") &&
              hook(0x44CC0E, (void*)&detour_yamato_style, &ret_yamato_style, "opcode 0x4E setYamatStyle") &&
              hook(0x494838, (void*)&detour_save, &ret_save, "sMediator::savePlayerParam gauges") &&
              hook(0x7A82E7, (void*)&lock_main, &ret_lock_main, "uPlayer::main checkPose") &&
              hook(0x803994, (void*)&pose_begin, &ret_pose_begin, "uPlayer::checkPoseBegin") &&
              hook(0x8039F3, (void*)&pose_end, &ret_pose_end, "uPlayer::checkPoseEnd") &&
              hook(0x803A44, (void*)&pose_run_begin, &ret_pose_run_begin, "uPlayer::checkPoseRunBegin") &&
              hook(0x803B14, (void*)&pose_run_end, &ret_pose_run_end, "uPlayer::checkPoseRunEnd") &&
              hook(0x7AADE0, (void*)&pose_weapon, &ret_pose_weapon, "uPlayer::setPoseWeapon") &&
              hook(0x82089B, (void*)&lockon_stat, &ret_lockon_stat, "uPlayer::updateLockOn stance check");
    if (ok) {
        const uintptr_t fns[3] = {(uintptr_t)&cockpit_46, (uintptr_t)&cockpit_47, (uintptr_t)&cockpit_48};
        for (int i = 0; i < 3; ++i) {
            const uintptr_t slot = kCockpitVtable + (46 + i) * 4;
            g_cockpit_orig[i] = *(const uintptr_t*)slot;
            g_patches.push_back(slot_patch(slot, fns[i]));
        }
        spdlog::info("OwnObject: guards in (damage, opcode 0x4E, savePlayerParam, cockpit slots 46-48, lock-on without a gun)");
    } else {
        g_hooks.clear();   // all or none: half the guards (damage without the lock-on ones) would be worse than none
    }
    g_state = ok ? 1 : -1;
    return ok;
}

// ---- the object (Vibed/RE/own_player_class.md; recipe from Dante's constructor 0x7B2150, setup 0x7B3850,
// setupDanteModel 0x7B54D0, slot 188 0x7BCBB0, destructor 0x7B2910) ----
namespace {

constexpr uintptr_t kHead = 0x3270, kHair = 0x4340, kCoat = 0x52C0, kColl = 0xCFC0, kState = 0xD3B0;
constexpr int kChains = 6;
constexpr uintptr_t kChainBase = 0x1220, kChainStride = 0x11D0;   // in the coat: cloth controllers (chain = ctrl + 0x30)

constexpr uintptr_t kForms = 0xD400;
constexpr int kFormCount = 3;                      // 0 = human, 1 / 2 = <dt form=>
enum { kResBody, kResHead, kResCoat, kResCollision, kResChain0, kResCount = kResChain0 + 6 };

struct State {
    uint32_t tag;          // 'OWNP' once constructed
    uint32_t built;        // setup ran (teardown releases what it made)
    uintptr_t model[4];    // body, head, hair, coat rModel (setup's create references)
    uint8_t hit;           // this action's attack hit something (slot 37 sets it, slot 102 clears it: Dante's +0x14D95)
    uintptr_t blade;       // <weapon>: sdk/ModelAttach units (line 29), spawned by setup, despawned by teardown
    uintptr_t sheath;
    int32_t short_list[6];    // <weapons>: the change lists cWeaponCtrl reads (+0x1DAC / +0x1DB0): 4 short and 2 long
    int32_t long_list[4];     // weapons at most (the 0x50 bytes this block has), two -1s at the end
};
static_assert(kState + sizeof(State) <= kForms, "the module's state must fit before the forms' block");

// the Devil Trigger forms (set_form): the resources each form uses (form 0's body / head / coat are State::model; its
// chains and their collision are kept here so a form change can put them back), the coat's joint maps, the per-form
// face parts and hair, and what's shown now
struct Forms {
    uint32_t tag;                         // 'FRMS' once setup filled it
    int32_t form;                         // shown now
    uint8_t hide_hair, hide_coat, face_parts, has_tint;
    uintptr_t res[kFormCount][kResCount];
    uint8_t map[kFormCount][8];
    uint8_t map_n[kFormCount];
    uint8_t parts[kFormCount];            // parts a face on the head
    uint8_t hair_off[kFormCount];
    uint8_t present[kFormCount];
    float tint[3];
    // a clone (sdk/Clones): the player it copies, and where it goes on its first input tick (set before its setup ran)
    uintptr_t clone_owner;
    float clone_pos[3];
    float clone_yaw;
    uint8_t clone_place;
};
static_assert(kForms + sizeof(Forms) <= kObjectSize, "the forms' block must fit before the class's fields");

template <typename T> T& at(uintptr_t p, uintptr_t off) { return *reinterpret_cast<T*>(p + off); }
State& state(uintptr_t pl) { return at<State>(pl, kState); }
Forms& forms(uintptr_t pl) { return at<Forms>(pl, kForms); }
// an own object of a registered class (by its vtable): only then are the blocks at kState / kForms ours (callers ask
// for any player, and on Nero's or Dante's object those offsets are their members)
bool own_class_object(uintptr_t pl) {
    return pl && player_classes::class_of(pl) >= 0 && !player_types::has_base_object(pl) && state(pl).tag == 'OWNP';
}
bool forms_ok(uintptr_t pl) { return own_class_object(pl) && forms(pl).tag == 'FRMS'; }

// DTIs (sResource::create's class)
constexpr uintptr_t kDtiModel = 0xEADF48, kDtiMotionList = 0xEAE348, kDtiParam = 0xE578F8, kDtiShape = 0xE575F8,
                    kDtiChain = 0xE57538, kDtiCharTbl = 0xE57518, kDtiAtk = 0xE57498, kDtiIdx = 0xE57578,
                    kDtiDfd = 0xE57638;
uintptr_t resource_mgr() { return *reinterpret_cast<const uintptr_t*>(0xE552D0); }   // sDevil4Resource::mpInstance

// sResource::create 0x8DF530 (eax = the manager; stack DTI, path, flags; retn 0Ch): a new reference, 0 if it failed
uintptr_t create(uintptr_t dti, const char* path) {
    if (!path || !*path) return 0;
    uintptr_t r = 0;
    const uintptr_t mgr = resource_mgr(), fn = 0x8DF530;
    __asm {
        pushad
        push 1
        push path
        push dti
        mov eax, mgr
        call fn
        mov r, eax
        popad
    }
    if (!r) spdlog::warn("OwnObject: {} didn't load", path);
    return r;
}
void add_ref(uintptr_t res) {   // cResource::addRef 0x8E1F00 (edi = the resource)
    if (!res) return;
    const uintptr_t fn = 0x8E1F00;
    __asm {
        pushad
        mov edi, res
        call fn
        popad
    }
}
void release(uintptr_t res) {   // cResource::release 0x8DDA00 (eax = the manager, edi = the resource)
    if (!res) return;
    const uintptr_t mgr = resource_mgr(), fn = 0x8DDA00;
    __asm {
        pushad
        mov eax, mgr
        mov edi, res
        call fn
        popad
    }
}

// a model's joint by joint number (mJointTable +0x2E8, joints +0x2E4, 0x90 each), 0 if it has none
uintptr_t joint(uintptr_t model, int no) {
    const uint8_t* tbl = at<const uint8_t*>(model, 0x2E8);
    const uintptr_t joints = at<uintptr_t>(model, 0x2E4);
    if (!tbl || !joints || no < 0 || no > 255 || tbl[no] == 0xFF) return 0;
    return joints + tbl[no] * 0x90u;
}
void call_vslot(uintptr_t obj, int slot) {   // thiscall, no arguments
    using Fn = void(__fastcall*)(uintptr_t, void*);
    ((Fn)(at<const uintptr_t*>(obj, 0)[slot]))(obj, nullptr);
}
void call_vslot1(uintptr_t obj, int slot, uintptr_t a) {   // thiscall, one argument
    using Fn = void(__fastcall*)(uintptr_t, void*, uintptr_t);
    ((Fn)(at<const uintptr_t*>(obj, 0)[slot]))(obj, nullptr, a);
}
void eax_call(uintptr_t fn, uintptr_t eax_value) {   // usercall, the object in eax, no stack arguments
    __asm {
        pushad
        mov eax, eax_value
        call fn
        popad
    }
}

// shadow groups from sMediator +0x84..+0x87 (setupDanteModel), the render bias -100, the owner
void model_common(uintptr_t model, uintptr_t pl, bool sub) {
    const uint8_t* m = *reinterpret_cast<const uint8_t* const*>(0xE558B8);
    if (m) {
        at<uint32_t>(model, 0x138) = (m[0x85] == 0 ? 1u : 0u) | (m[0x87] == 0 ? 2u : 0u);
        at<uint32_t>(model, 0x134) = (m[0x84] == 0 ? 1u : 0u) | (m[0x86] == 0 ? 2u : 0u);
    }
    at<float>(model, 0x294) = -100.0f;
    if (sub) {
        at<uintptr_t>(model, 0x18) = pl;
        at<int32_t>(model, 0x1C) = -1;
    }
}
// a sub-model on its model file, its joint k following body joint src[k] (cCnsMatrix array +0xEA0, 0x70 each: mpMat
// +0x60 = the body joint's world matrix +0x50; the sub-model joint's +0x0C = the constraint)
void sub_model(uintptr_t pl, uintptr_t sub, uintptr_t rsrc, const int* src, int n) {
    if (!rsrc) return;
    call_vslot1(sub, 16, rsrc);   // uModel::setModel
    for (int k = 0; k < n; ++k) {
        const uintptr_t cns = sub + 0xEA0 + k * 0x70;
        if (const uintptr_t bj = joint(pl, src[k])) at<uintptr_t>(cns, 0x60) = bj + 0x50;
        if (const uintptr_t sj = joint(sub, k)) at<uintptr_t>(sj, 0x0C) = cns;
    }
    model_common(sub, pl, true);
}
// a sub-model's constraints pointed at the body's joints again (after the body's setModel freed the old ones)
void rebind(uintptr_t pl, uintptr_t sub, const int* src, int n) {
    if (!at<uintptr_t>(sub, 0x2E4)) return;   // no model
    for (int k = 0; k < n; ++k) {
        if (const uintptr_t bj = joint(pl, src[k])) at<uintptr_t>(sub + 0xEA0 + k * 0x70, 0x60) = bj + 0x50;
    }
}
// Dante's joint maps (the player skeleton's joint numbers; a character file field when a character needs others)
const int kHeadMap[5] = {2, 3, 4, 5, 9};
const int kHairMap[2] = {3, 4};
const int kCoatMap[8] = {2, 3, 5, 6, 200, 9, 10, 204};

// uPlayer::loadMotionData 0x821150 (eax = {code, path} table ended by -1; push the uModel; retn 4)
struct MotionEntry { int32_t code; const char* path; };
void load_motions(uintptr_t model, const MotionEntry* table) {
    const uintptr_t fn = 0x821150;
    __asm {
        pushad
        push model
        mov eax, table
        call fn
        popad
    }
}

uintptr_t coat_chain(uintptr_t pl, int i) { return pl + kCoat + kChainBase + i * kChainStride; }   // a cloth controller

// ---- the default slots ----
uintptr_t g_uplayer[181];   // uPlayer's vtable as the game has it (slots 0-180)

// 7 moveEx: the chains on, uPlayer's (leg IK, slot 78, slot 100 the coat chains, foot effects), the sub-models' matrices
void __fastcall s_move_ex(uintptr_t pl, void*) {
    for (int i = 0; i < kChains; ++i) at<uint8_t>(coat_chain(pl, i), 0x30 + 0x19) = 1;
    ((void(__fastcall*)(uintptr_t, void*))g_uplayer[7])(pl, nullptr);
    const bool hair = !(forms_ok(pl) && forms(pl).hide_hair);   // a hidden hair isn't updated (SE's DT)
    for (const uintptr_t off : {kHead, kHair, kCoat}) {
        if (off == kHair && !hair) continue;
        call_vslot(pl + off, 13);   // updateLocalMatrix
        call_vslot(pl + off, 14);   // updateWorldMatrix (the coat's chains solve here)
    }
}
// 8 sync: uPlayer's, then while locked to a unit (+0x20CC) the sub-models again (Nero's 0x7E42F0)
void __fastcall s_sync(uintptr_t pl, void*) {
    ((void(__fastcall*)(uintptr_t, void*))g_uplayer[8])(pl, nullptr);
    if (at<uintptr_t>(pl, 0x20CC)) {
        for (const uintptr_t off : {kHead, kHair, kCoat}) {
            call_vslot(pl + off, 13);
            call_vslot(pl + off, 14);
        }
    }
}
// 9 draw: uPlayer's (the body, the weapons), then each sub-model whose TransMode byte (+6) shares a bit with the draw
// context's mode (*(ctx + 0x2A90) + 0x1FC), while the body draws (mbActorTrans +0x12DC)
void __fastcall s_draw(uintptr_t pl, void*, uintptr_t ctx) {
    ((void(__fastcall*)(uintptr_t, void*, uintptr_t))g_uplayer[9])(pl, nullptr, ctx);
    if (at<uint8_t>(pl, 0x12DC) != 1 || !ctx) return;
    const uintptr_t view = at<uintptr_t>(ctx, 0x2A90);
    const uint8_t mode = view ? at<uint8_t>(view, 0x1FC) : 0xFF;
    const bool ok = forms_ok(pl);
    for (const uintptr_t off : {kHead, kHair, kCoat}) {
        if (ok && ((off == kHair && forms(pl).hide_hair) || (off == kCoat && forms(pl).hide_coat))) continue;   // part_hidden
        if (at<uint8_t>(pl + off, 6) & mode) call_vslot1(pl + off, 9, ctx);
    }
}
// 12 kill / 29 updateMaterial: uPlayer's, then the sub-models'
void __fastcall s_kill(uintptr_t pl, void*) {
    ((void(__fastcall*)(uintptr_t, void*))g_uplayer[12])(pl, nullptr);
    for (const uintptr_t off : {kHead, kHair, kCoat}) call_vslot(pl + off, 12);
}
void __fastcall s_update_material(uintptr_t pl, void*) {
    ((void(__fastcall*)(uintptr_t, void*))g_uplayer[29])(pl, nullptr);
    const bool hair = !(forms_ok(pl) && forms(pl).hide_hair);
    for (const uintptr_t off : {kHead, kHair, kCoat}) {
        if (off == kHair && !hair) continue;
        call_vslot(pl + off, 29);
    }
}
// 30 main (Dante's 0x7B4A40): the chains off until moveEx; the button mapping a script-driven player needs (+0x1509 /
// +0x150A); uPlayer::main; the face parts (setFacePartsDisp 0x7B83F0: edi = the player, the head at +0x33AC); the
// coat's material handlers
void __fastcall s_main(uintptr_t pl, void*) {
    for (int i = 0; i < kChains; ++i) {
        const uintptr_t unit = coat_chain(pl, i) + 0x10;
        const uintptr_t fn = 0x4FC520;   // uCnsChain::setEnable (al, edx = the unit)
        __asm {
            pushad
            xor eax, eax
            mov edx, unit
            call fn
            popad
        }
    }
    if (!at<uint8_t>(pl, 0x1509) && at<uint8_t>(pl, 0x150A) == 1) {
        const uintptr_t peripheral = pl + 0x1370, update = 0x7AFD10;   // cPeripheral::update (stdcall)
        __asm {
            pushad
            push peripheral
            call update
            popad
        }
        // the character's own set (sdk/Bindings; was Dante's always), mapped as uPlayerDante::main's exception input
        bindings::Set set;
        const bindings::Set* btn = bindings::effective(pl, set) ? &set : bindings::of_character(player_types::kDante);
        if (btn) {
            const uint32_t on = at<uint32_t>(pl, 0x1374), trg = at<uint32_t>(pl, 0x1378);
            const uint32_t* pad = btn->pad;   // sSave mActBtn: 1 melee, 2 gun, 7 style, 8-11 styles, 12 DT, 13 / 14 change
            uint32_t b = 0;
            if (on & pad[2]) b |= 0x2;
            if (on & pad[1]) b |= 0x1;
            if (on & pad[7]) b |= 0x200;
            at<uint32_t>(pl, 0x140C) = b;
            at<uint8_t>(pl, 0x143C) = 1;
            uint32_t t = 0;
            if (trg & pad[8]) t |= 0x1000;
            if (trg & pad[9]) t |= 0x4000;
            if (trg & pad[10]) t |= 0x8000;
            if (trg & pad[11]) t |= 0x2000;
            if (trg & pad[13]) t |= 0x100;
            if (trg & pad[14]) t |= 0x80;
            if (trg & pad[12]) t |= 0x40;
            at<uint32_t>(pl, 0x1410) = t;
            at<uint8_t>(pl, 0x143D) = 1;
        }
    }
    ((void(__fastcall*)(uintptr_t, void*))g_uplayer[30])(pl, nullptr);
    const uintptr_t face = 0x7B83F0;
    __asm {
        pushad
        mov edi, pl
        call face
        popad
    }
    // a head with other than 5 parts a face (SE's DT heads: 4, setFacePartsDisp 0x4E5230): the face Dante's function
    // showed (parts 5n..5n+4 of the first 29) as parts p.n..p.n+p-1; faces from 3 on show face 0, as SE's
    if (forms_ok(pl) && forms(pl).face_parts && forms(pl).face_parts != 5) {
        uint32_t& parts = at<uint32_t>(pl, kHead + 0x13C);
        unsigned n = 0;
        for (unsigned i = 0; i < 29; ++i)
            if (parts & (1u << i)) { n = i / 5; break; }
        if (n >= 3) n = 0;
        const unsigned p = forms(pl).face_parts;
        uint32_t mask = 0;
        for (unsigned i = n * p; i < n * p + p && i < 29; ++i) mask |= 1u << i;
        parts = (parts & ~0x1FFFFFFFu) | mask;
    }
    const uintptr_t coat = pl + kCoat;
    const uint32_t n = at<uint32_t>(coat, 0xE4C);
    const uintptr_t* handlers = at<const uintptr_t*>(coat, 0xE50);
    for (uint32_t i = 0; handlers && i < n; ++i) {
        if (const uintptr_t h = handlers[i]) ((void(__fastcall*)(uintptr_t, void*))0x452FE0)(h, nullptr);   // cMaterialHandler::move
    }
}
// 100 the coat chains (Dante's 0x7B4BE0), from uPlayer::moveEx: floor, time step, blend / wind from the motion
// events, the chain step (the solve runs in the coat's updateWorldMatrix)
void __fastcall s_coat_chains(uintptr_t pl, void*) {
    const float dt = at<uint8_t>(pl, 0x1201) == 1 ? 1e-6f : at<float>(pl, 0x10);
    for (int i = 0; i < kChains; ++i) {
        const uintptr_t ctl = coat_chain(pl, i), chn = ctl + 0x30;
        if (!at<uintptr_t>(chn, 0xFB0)) continue;   // no chain file
        at<float>(chn, 0x544) = at<float>(pl, 0x34) - 1.0f;
        at<float>(ctl, 0x11C4) = dt;
        const uintptr_t blend = 0x42C330, wind = 0x42C4C0;
        __asm {
            pushad
            push ctl
            call blend
            popad
        }
        __asm {
            pushad
            mov esi, ctl
            call wind
            popad
        }
        using Rate = void(__fastcall*)(uintptr_t, void*, float);
        ((Rate)(at<const uintptr_t*>(chn, 0)[10]))(chn, nullptr, dt);
        call_vslot(ctl + 0x10, 6);   // uCnsChain::move
    }
}
// 102 setActionUpperBdy: uPlayer's, then the body collision weight back to normal (5 WT_MIDDLE0, as Dante's / SE's)
// and the hit flag cleared (a new action)
void __fastcall s_set_action_upper(uintptr_t pl, void*, int action) {
    ((void(__fastcall*)(uintptr_t, void*, int))g_uplayer[102])(pl, nullptr, action);
    if (const uintptr_t mgr = at<uintptr_t>(pl, 0x1E8C)) at<int32_t>(mgr, 0xD0) = 5;
    state(pl).hit = 0;
}
// 37 hitMessage (thiscall(group, other), retn 8): the hit flag (Dante's 0x7BA2B0 sets +0x14D95 and plays sounds only
// for two of his own Trickster attacks)
void __fastcall s_hit_message(uintptr_t pl, void*, uintptr_t, uintptr_t) { state(pl).hit = 1; }
// 123 setDrawMode: the body's and the sub-models' TransMode byte (+6)
void __fastcall s_set_draw_mode(uintptr_t pl, void*, int mode) {
    at<uint8_t>(pl, 6) = (uint8_t)mode;
    for (const uintptr_t off : {kHead, kHair, kCoat}) at<uint8_t>(pl + off, 6) = (uint8_t)mode;
}
// 182 / 183 / 184 checkBlock / checkJustBlock / normal block (uDamage::calcEmPlCorrect): no Royal Guard
bool __fastcall s_no_block(uintptr_t, void*) { return false; }
// 184's own shape: one stack argument (Dante's 0x7BC1B0 is retn 4); its known callers ask it only after 182 said yes, but
// another caller of +0x2E0 reaching an own object would be left with an unbalanced stack by a no-argument stub
bool __fastcall s_no_block_arg(uintptr_t, void*, uintptr_t) { return false; }
// 131 getAnkleGroundOfst: -12 cm (Nero's 0x7E1990; uPlayer's 0.0 puts foot effects 12 cm high)
float __fastcall s_ankle_offset(uintptr_t, void*) { return -12.0f; }
// 81 / 82 setSaveDataShortWeapon / LongWeapon (0x7ACE60 / 0x7ACEA0): the main player's weapon ids go into the save
// (sSave +0xE0, the role's block) and sMediator, where Dante's setup reads them back as his own: an own class's ids
// (sdk/PlayerWeapons, 10 and up) must not land there
void __fastcall s_no_weapon_save(uintptr_t, void*, int) {}

} // namespace

// slot 150 checkJumpBegin: Dante's (uPlayer members only), and for a class with kNoLockOnRoll with the lock-on bit of the
// interface (+0x317C & 0x10) hidden from it: with it, the stick picked the pose jump (action 18: side roll, back flip)
// over the jump (uPlayerDante::checkJumpBegin 0x7B8570's switch on setPoseJumpDir's +0x16C4)
constexpr uintptr_t kDanteCheckJumpBegin = 0x7B8570;
constexpr uintptr_t kInterfaceFlags = 0x317C;
constexpr uint32_t  kInterfaceLockOn = 0x10;
bool __fastcall own_jump_begin(uintptr_t player, uintptr_t) {
    using Check = bool(__fastcall*)(uintptr_t, uintptr_t);   // thiscall, no stack arguments
    const auto check = reinterpret_cast<Check>(kDanteCheckJumpBegin);
    if (!player_classes::has_flag(player, player_classes::kNoLockOnRoll)) return check(player, 0);
    uint32_t& interface_flags = *reinterpret_cast<uint32_t*>(player + kInterfaceFlags);
    const uint32_t lock_on = interface_flags & kInterfaceLockOn;
    interface_flags &= ~kInterfaceLockOn;
    const bool jumped = check(player, 0);
    interface_flags |= lock_on;
    return jumped;
}

// slot 13, the local pass (uModel::updateLocalMatrix): SpineAim's once its hooks are in (its pokes and their undo at
// moveMotion's entry need both), so its providers reach own objects too (body_tilt: Ryu's warp slashes leaning, which
// showed nothing on him, 2026-12-16: SpineAim patches Nero's / Dante's vtables only, an own object runs uPlayer's)
void __fastcall s_local_pass(uintptr_t model, uintptr_t edx) {
    if (spine_aim::installed()) spine_aim::local_pass(model, edx);
    else ((void(__thiscall*)(uintptr_t))0x9E87E0)(model);
}

// slot 164, moveActFlipped (actions 28 / 29: an attack flipped back off a shield or a guard), and slot 166, moveActFlip
// (action 31: his attack broke the guard, reverseMessage's GT_DEFEND_FAIL; Dante's and Nero's are the same steps with
// another motion; Ryu froze in it, the user, 2026-12-25): uPlayer's is an empty
// function, so an own object stood frozen in it for good (Ryu on a Bianco Angelo's shield, 2026-12-17). Dante's stops
// him, plays a repel motion by his grip and goes back to footwork when it ends; this one stops him on its first tick
// (a plugin plays its own motion from its tick: Ryu's attack bounce) and, when the motion ends, footwork on the
// ground, the fall in the air
void __fastcall s_flipped(uintptr_t pl, uintptr_t) {
    int& phase = *reinterpret_cast<int*>(pl + 0x1504);               // mBdyAction[1].phase
    float* velocity = reinterpret_cast<float*>(pl + 0xEC0);           // mVel, then mAcc at +0x10
    if (phase == 0) {
        for (int axis = 0; axis < 3; ++axis) velocity[axis] = velocity[4 + axis] = 0.0f;
        phase = 1;
        return;
    }
    if (!*reinterpret_cast<const bool*>(pl + 0x2A54)) return;         // mMotionFrameEnd[0]: the motion played out
    phase = 2;
    bool land = false;
    const uintptr_t is_land = 0x7BF8E0, footwork = 0x7AA2C0, fall = 0x7AA410;
    __asm {
        mov eax, pl
        call is_land
        mov land, al
    }
    if (land) {
        const float interp = 9.0f;
        __asm {
            pushad
            mov esi, pl
            push 1
            push interp
            call footwork
            popad
        }
    } else {
        const float interp = 9.0f, speed_y = velocity[1], gravity = 1000000.0f, drag = 0.98f;
        __asm {
            pushad
            push 1
            push drag
            push speed_y
            push interp
            mov eax, pl
            mov edi, 8
            movss xmm1, gravity
            call fall
            popad
        }
    }
}

// slot 165, moveActFlippedAir (action 30: an air attack flipped back): uPlayer's is empty too. Dante's stops him,
// plays motion 29 and hops him back along a jump; this one stops him on its first tick (the plugin plays its motion
// and moves him: Ryu's wall backflip), then lands him when he comes down onto the floor, or the fall when the motion
// ends in the air
void __fastcall s_flipped_air(uintptr_t pl, uintptr_t) {
    int& phase = *reinterpret_cast<int*>(pl + 0x1504);
    float* velocity = reinterpret_cast<float*>(pl + 0xEC0);
    if (phase == 0) {
        for (int axis = 0; axis < 3; ++axis) velocity[axis] = velocity[4 + axis] = 0.0f;
        phase = 1;
        return;
    }
    if (phase != 1) return;
    bool land = false;
    const uintptr_t is_land = 0x7BF8E0, fall = 0x7AA410;
    __asm {
        mov eax, pl
        call is_land
        mov land, al
    }
    if (velocity[1] <= 0.0f && land) {
        phase = 2;
        reinterpret_cast<void(__fastcall*)(uintptr_t, uintptr_t)>(0x7AA6A0)(pl, 0);   // setActionLand
        return;
    }
    if (!*reinterpret_cast<const bool*>(pl + 0x2A54)) return;   // mMotionFrameEnd[0]
    phase = 2;
    const float interp = 9.0f, speed_y = velocity[1], gravity = 1000000.0f, drag = 0.98f;
    __asm {
        pushad
        push 1
        push drag
        push speed_y
        push interp
        mov eax, pl
        mov edi, 8
        movss xmm1, gravity
        call fall
        popad
    }
}

void fill_vtable(uintptr_t* t, bool dante) {
    const auto* up = reinterpret_cast<const uintptr_t*>(kUPlayerVtable);
    for (int i = 0; i < 181; ++i) g_uplayer[i] = t[i] = up[i];
    // Dante's functions that touch only uPlayer members (Vibed/RE/own_player_class.md): what uPlayer lacks
    t[107] = 0x7B84F0;                                   // getPoseMoveSpd (lock-on walk)
    t[120] = 0x7E2AF0;                                   // getCommonSaveData (the active save block: unlocks)
    // slot 85 isEnableDevilTrg stays uPlayer's "no": Dante's / Nero's 0x7E92D0 (getCommonSaveData into a 56-byte stack
    // buffer through slot 120) broke the caller's frame on this object (Vergil's Trick Up stopped, 2026-12-06; likely the
    // plugin reading checkAtck's char flag with its stack garbage instead, found 2026-12-07); a class with a Devil
    // Trigger answers it itself
    t[125] = 0x7B2060; t[126] = 0x7E1980; t[127] = 0x7B2060;
    t[128] = 0x8ABBE0; t[129] = 0x7B2070; t[130] = 0x507A20;   // joint numbers 1 13 1 2 16 20
    t[131] = (uintptr_t)&s_ankle_offset;
    t[150] = (uintptr_t)&own_jump_begin;                 // checkJumpBegin (uPlayer's returns false; Dante's, uPlayer
                                                         // members only, own_jump_begin)
    (void)dante;   // Dante's role only (player_classes::add refuses a Nero-role own object: these are Dante's)
    t[81] = t[82] = (uintptr_t)&s_no_weapon_save;       // the weapon ids stay out of the role's save
    t[181] = 0x7B3700;                                   // getProperSaveData (copies the active save block's bytes)
    t[182] = t[183] = (uintptr_t)&s_no_block;
    t[184] = (uintptr_t)&s_no_block_arg;
    // the sub-model slots
    t[37] = (uintptr_t)&s_hit_message;
    t[7] = (uintptr_t)&s_move_ex;
    t[13] = (uintptr_t)&s_local_pass;
    t[164] = (uintptr_t)&s_flipped;
    t[165] = (uintptr_t)&s_flipped_air;
    t[166] = (uintptr_t)&s_flipped;                      // moveActFlip (action 31: his hit broke a guard): empty too
    t[8] = (uintptr_t)&s_sync;
    t[9] = (uintptr_t)&s_draw;
    t[12] = (uintptr_t)&s_kill;
    t[29] = (uintptr_t)&s_update_material;
    t[30] = (uintptr_t)&s_main;
    t[100] = (uintptr_t)&s_coat_chains;
    t[102] = (uintptr_t)&s_set_action_upper;
    t[123] = (uintptr_t)&s_set_draw_mode;
}

void construct(uintptr_t pl, bool dante) {
    // the sub-objects in place (Dante's constructor's calls)
    const uintptr_t head = pl + kHead, hair = pl + kHair, coat = pl + kCoat, mgr = pl + kColl;
    using Stdcall = void(__stdcall*)(uintptr_t);
    ((Stdcall)0x7B2570)(head);   // kMdlHead
    ((Stdcall)0x7E1EA0)(hair);   // kMdlHair
    ((Stdcall)0x7B26F0)(coat);   // kMdlCoat (with its 6 cloth controllers)
    ((void(__fastcall*)(uintptr_t, void*))0x50B080)(mgr, nullptr);   // uCollisionMgr
    State& s = state(pl);
    s = State{};
    s.tag = 'OWNP';
    forms(pl) = Forms{};
    // the role's fields (Dante's constructor's values)
    at<int32_t>(pl, 0x1494) = dante ? 0 : 1;                 // mPlayerID: bindings, save block, enemy reactions
    at<uintptr_t>(pl, 0x1DD0) = dante ? 0xC3FE9C : 0xC3EE3C; // kActionData {air hikes, wall jumps, wall hikes}
    // weapon change lists: none. cWeaponCtrl::changeShortWeapon / changeLongWeapon 0x7B1240 / 0x7B1200 read the entry
    // after the current id's (-1 here) before testing for the end, so the list needs two -1s: with one, the sword /
    // gun change button picked whatever followed it as the weapon id and cWeaponCtrl::update called a null weapon.
    static const int32_t kNoWeapons[2] = {-1, -1};
    at<uintptr_t>(pl, 0x1DAC) = (uintptr_t)kNoWeapons;
    at<uintptr_t>(pl, 0x1DB0) = (uintptr_t)kNoWeapons;
    at<int32_t>(pl, 0x3060) = dante ? 1 : 0;                  // effect group (the .efl GroupFlag variant)
    // mJump.type / mode, the jump table's column and row: uPlayer's constructor leaves them as the memory was, and a
    // move that enters the jump without the game's own start read far outside the table (a crash at 0x7ACD34)
    at<int32_t>(pl, 0x16B8) = at<int32_t>(pl, 0x16BC) = 0;
}

void setup(uintptr_t pl, const character_files::Files& f, bool dante) {
    State& s = state(pl);
    auto path = [&](const std::string& field) { return character_files::path_of(f, field, dante); };
    // 1. models (kept: teardown releases them); a clone (sdk/Clones, marked before its setup) takes the <clone> set
    const bool clone = forms(pl).clone_owner != 0;
    const char* model_fields[4] = {"model.body", "model.head", "model.hair", "model.coat"};
    const std::string* clone_paths[4] = {&f.clone.body, &f.clone.head, &f.clone.hair, &f.clone.coat};
    for (int i = 0; i < 4; ++i) {
        const std::string p = clone && !clone_paths[i]->empty() ? *clone_paths[i] : path(model_fields[i]);
        s.model[i] = create(kDtiModel, p.c_str());
    }
    // 2. the body and its sub-models
    if (s.model[0]) call_vslot1(pl, 16, s.model[0]);
    model_common(pl, pl, false);
    sub_model(pl, pl + kHead, s.model[1], kHeadMap, 5);
    at<uintptr_t>(pl, 0x20C0) = pl + kHead;
    eax_call(0x7AC1D0, pl);   // setFaceModel: motion entry 3
    sub_model(pl, pl + kHair, s.model[2], kHairMap, 2);
    sub_model(pl, pl + kCoat, s.model[3], kCoatMap, 8);
    at<uintptr_t>(pl, 0x20C4) = pl + kCoat;
    eax_call(0x7AC270, pl);   // setCoatModel: motion entries 4-6
    eax_call(0x7AF480, pl);   // setVibJointCnst (slots 125 / 126)
    call_vslot1(pl, 123, 0x0F);
    // 3. motion banks 0-9, body and coat
    {
        std::string bodies[10], coats[10];
        MotionEntry body_tbl[11], coat_tbl[11];
        int nb = 0, nc = 0;
        for (int b = 0; b < 10; ++b) {
            bodies[b] = path("motion[" + std::to_string(b) + "].body");
            coats[b] = path("motion[" + std::to_string(b) + "].coat");
            if (!bodies[b].empty()) body_tbl[nb++] = {b << 8, bodies[b].c_str()};
            if (!coats[b].empty()) coat_tbl[nc++] = {b << 8, coats[b].c_str()};
        }
        body_tbl[nb] = {-1, nullptr};
        coat_tbl[nc] = {-1, nullptr};
        load_motions(pl, body_tbl);
        load_motions(pl + kCoat, coat_tbl);
    }
    // 4. cloth parameters (+0x1EB0 the resource, +0x1EB4 its data)
    if (const uintptr_t cp = create(kDtiParam, "chartbl\\pl_cloth_param")) {
        at<uintptr_t>(pl, 0x1EB0) = cp;
        add_ref(cp);
        at<uintptr_t>(pl, 0x1EB4) = at<uintptr_t>(cp, 0x64);
        release(cp);
    }
    // 5. the coat's chains and their collision shapes
    {
        const uintptr_t cs = create(kDtiShape, path("coat_chains.collision").c_str());
        const uintptr_t coat = pl + kCoat;
        for (int i = 0; i < kChains; ++i) {
            const std::string p = path("coat_chains.chain[" + std::to_string(i) + "]");
            const uintptr_t rc = create(kDtiChain, p.c_str());
            if (!rc) continue;
            const uintptr_t ctl = coat_chain(pl, i), chn = ctl + 0x30;
            release(at<uintptr_t>(chn, 0xFB0));
            at<uintptr_t>(chn, 0xFB0) = rc;
            const uintptr_t copy = 0x42D160;   // cCnsChain::copyResource (esi = the chain): its own reference
            __asm {
                pushad
                mov esi, chn
                call copy
                popad
            }
            at<uintptr_t>(chn, 0xFB4) = coat;   // mpModel
            call_vslot1(chn, 12, 1);            // fixed step
            release(at<uintptr_t>(chn, 0xFBC));
            at<uintptr_t>(chn, 0xFBC) = cs;     // collision shape
            add_ref(cs);
            at<uintptr_t>(chn, 0xFB8) = pl;     // mpCollisionModel = the body
            at<uintptr_t>(ctl, 0x04) = pl;
            at<uintptr_t>(ctl, 0x10F0) = at<uintptr_t>(pl, 0x1EB4);
            at<int32_t>(ctl, 0x10F4) = 16;
            const int32_t sel[9] = {0, 18, 1, 0, 19, 4, 0, 14, 4};   // (page, top bit, bits): reset?, blend, wind
            std::memcpy((void*)(ctl + 0x10FC), sel, sizeof sel);
            forms(pl).res[0][kResChain0 + i] = rc;   // kept for a form change back (released by teardown)
        }
        forms(pl).res[0][kResCollision] = cs;
    }
    // 5b. the Devil Trigger forms (<dt>): their models, chains and collision now, so a change doesn't load mid-fight
    {
        Forms& F = forms(pl);
        F.form = 0;
        F.present[0] = 1;
        for (int k = 0; k < 8; ++k) F.map[0][k] = (uint8_t)kCoatMap[k];
        F.map_n[0] = 8;
        F.parts[0] = 5;
        for (const character_files::DevilForm& d : f.devil) {
            const int i = d.form;
            if (i < 1 || i >= kFormCount || F.present[i]) continue;
            uintptr_t* r = F.res[i];
            const std::string& body = clone && !d.clone_body.empty() ? d.clone_body : d.body;
            const std::string& head = clone && !d.clone_head.empty() ? d.clone_head : d.head;
            const std::string& coat = clone && !d.clone_coat.empty() ? d.clone_coat : d.coat;
            r[kResBody] = create(kDtiModel, body.c_str());
            if (!r[kResBody]) continue;
            r[kResHead] = head.empty() ? 0 : create(kDtiModel, head.c_str());
            r[kResCoat] = coat.empty() ? 0 : create(kDtiModel, coat.c_str());
            if (d.chains.empty()) {   // the human coat's chains and collision
                for (int c = kResCollision; c < kResCount; ++c) {
                    r[c] = F.res[0][c];
                    add_ref(r[c]);
                }
            } else {
                r[kResCollision] = create(kDtiShape, d.collision.c_str());
                for (size_t c = 0; c < d.chains.size() && c < 6; ++c) r[kResChain0 + c] = create(kDtiChain, d.chains[c].c_str());
            }
            const size_t n = d.coat_joints.empty() ? 8 : d.coat_joints.size();
            for (size_t k = 0; k < n && k < 8; ++k) F.map[i][k] = (uint8_t)(d.coat_joints.empty() ? kCoatMap[k] : d.coat_joints[k]);
            F.map_n[i] = (uint8_t)(n < 8 ? n : 8);
            F.parts[i] = (uint8_t)(d.face_parts > 0 && d.face_parts <= 29 ? d.face_parts : 5);
            F.hair_off[i] = d.hide_hair ? 1 : 0;
            F.present[i] = 1;
            spdlog::info("OwnObject: {:x}: Devil Trigger form {} ({})", pl, i, d.body);
        }
        F.tint[0] = F.tint[1] = F.tint[2] = 1.0f;
        F.tag = 'FRMS';
    }
    // 6. body collision (Dante's slot 188): its own uCollisionMgr in this block, the push capsule, mCollMgr
    {
        const uintptr_t mgr = pl + kColl;
        const uintptr_t atk = create(kDtiAtk, path("collision.atk").c_str());
        const uintptr_t col = create(kDtiShape, path("collision.col").c_str());
        const uintptr_t idx = create(kDtiIdx, path("collision.idx").c_str());
        const uintptr_t init = 0x50BAA0;   // uCollisionMgr::init (eax = ecx = actor, esi = mgr; push model, idx, col, atk, dfd)
        __asm {
            pushad
            push 0
            push atk
            push col
            push idx
            push pl
            mov esi, mgr
            mov ecx, pl
            mov eax, pl
            call init
            popad
        }
        at<uintptr_t>(mgr, 0x130) = pl;        // mpPushModel
        at<uint32_t>(mgr, 0x12C) = 0;          // mPushType
        at<uint8_t>(mgr, 0x2A6) = 0;           // mPushMode
        at<int32_t>(mgr, 0xD0) = 5;            // mWeightType WT_MIDDLE0
        at<uint32_t>(mgr, 0xD4) = 0;           // mModelID
        at<uint8_t>(mgr, 0x1C) = 1;            // mLand
        const float cap[9] = {0.0f, 50.0f, 0.0f, 0.0f, 0.0f, 150.0f, 0.0f, 0.0f, 50.0f};   // p0, p1, radius (+0x140)
        at<float>(mgr, 0x140) = cap[0]; at<float>(mgr, 0x144) = cap[1]; at<float>(mgr, 0x148) = cap[2];
        at<float>(mgr, 0x150) = cap[4]; at<float>(mgr, 0x154) = cap[5]; at<float>(mgr, 0x158) = cap[6];
        at<float>(mgr, 0x160) = cap[8];
        if (const uintptr_t old = at<uintptr_t>(pl, 0x1E8C)) at<uint8_t>(old, 0x18) = 0;
        at<uintptr_t>(pl, 0x1E8C) = mgr;
        at<uint8_t>(mgr, 0x18) = 1;            // mEnable
        release(atk); release(col); release(idx);
        if (const uintptr_t dfd = create(kDtiDfd, path("collision.dfd").c_str())) {
            release(at<uintptr_t>(pl, 0x1684));
            at<uintptr_t>(pl, 0x1684) = dfd;
            add_ref(dfd);
            const uintptr_t* entries = at<const uintptr_t*>(dfd, 0x64);
            // the defend status: the dword at entry 0 + 0xC (Dante's / Nero's setup 0x7E304C `mov edx, [eax+0Ch]`); it
            // held that dword's address until 2026-12-06
            at<uintptr_t>(pl, 0x166C) = entries && entries[0] ? at<uintptr_t>(entries[0], 0xC) : 0;
            release(dfd);
        }
    }
    // 7. sounds (cSECtrl::setup 0x7B1730: eax = the normal set, ecx = the DT set; push the controller, push the player)
    {
        static const char* kSet[6] = {"mtn", "attr", "common", "proper", "seif", "attr_wp"};
        std::string normal_paths[6], dt_paths[6];
        const char* normal[6];
        const char* dtset[6];
        for (int i = 0; i < 6; ++i) {
            normal_paths[i] = path(std::string("sound.") + kSet[i]);
            dt_paths[i] = path(std::string("sound_dt.") + kSet[i]);
            normal[i] = normal_paths[i].empty() ? nullptr : normal_paths[i].c_str();
            dtset[i] = dt_paths[i].empty() ? nullptr : dt_paths[i].c_str();
        }
        const uintptr_t ctrl = pl + 0x1C00, fn = 0x7B1730;
        const char** pn = normal;
        const char** pd = dtset;
        __asm {
            pushad
            push pl
            push ctrl
            mov ecx, pd
            mov eax, pn
            call fn
            popad
        }
        at<uintptr_t>(pl, 0x1678) = pl;
        release(at<uintptr_t>(pl, 0x1644));
        at<uintptr_t>(pl, 0x1644) = at<uintptr_t>(pl, 0x1D60);   // the core sound request (damage sounds)
        add_ref(at<uintptr_t>(pl, 0x1644));
    }
    // 8. cancel scripts into both managers (mpMtn = the body layers initMotion made)
    if (const uintptr_t r = create(kDtiCharTbl, path("chartbl.path").c_str())) {
        at<uintptr_t>(pl, 0x1DFC) = r; add_ref(r); at<uintptr_t>(pl, 0x1E00) = at<uintptr_t>(pl, 0x28A4);
        at<uintptr_t>(pl, 0x1DD8) = r; add_ref(r); at<uintptr_t>(pl, 0x1DDC) = at<uintptr_t>(pl, 0x28E0);
        release(r);
    }
    // 9. parameter tables: the character's (+0x1EA4 / +0x1EA8), the jump table (mJump +0x16B0 / +0x16B4)
    if (const uintptr_t p = create(kDtiParam, path("params.character").c_str())) {
        at<uintptr_t>(pl, 0x1EA4) = p; add_ref(p); at<uintptr_t>(pl, 0x1EA8) = at<uintptr_t>(p, 0x64); release(p);
    }
    if (const uintptr_t j = create(kDtiParam, path("params.jump").c_str())) {
        at<uintptr_t>(pl, 0x16B0) = j; add_ref(j); at<uintptr_t>(pl, 0x16B4) = at<uintptr_t>(j, 0x64); release(j);
    }
    // 10. leg IK (cLegIkCtrl::init 0x7B0AD0: eax = the joint triple, ecx = the player, esi = the controller; push leg)
    {
        static const int32_t kLegs[6] = {14, 15, 16, 18, 19, 20};
        const uintptr_t fn = 0x7B0AD0;
        for (int k = 0; k < 2; ++k) {
            const int32_t* tri = kLegs + k * 3;
            const uintptr_t ctrl = pl + 0x17A0 + k * 0x210;
            __asm {
                pushad
                push k
                mov eax, tri
                mov ecx, pl
                mov esi, ctrl
                call fn
                popad
            }
        }
    }
    // 11. uPlayer::setup 0x7A7A00: pl_param, vibration, shadow groups, HP / position, footwork
    ((void(__fastcall*)(uintptr_t, void*))0x7A7A00)(pl, nullptr);
    // 12. the chains start over (Dante sets the reset byte after setup)
    for (int i = 0; i < kChains; ++i) at<uint8_t>(coat_chain(pl, i) + 0x30, 0xFD0) = 1;
    // 13. footprints (joints 16 / 20, 12 cm below; Dante's ids 4 / 3)
    at<uint8_t>(pl, 0x1BC4) = 1; at<uintptr_t>(pl, 0x1BC8) = pl; at<int32_t>(pl, 0x1BCC) = 16;
    at<float>(pl, 0x1BD0) = -12.0f; at<uint32_t>(pl, 0x1BD4) = 0x40400; at<int32_t>(pl, 0x1BD8) = 4;
    at<uint8_t>(pl, 0x1BE4) = 1; at<uintptr_t>(pl, 0x1BE8) = pl; at<int32_t>(pl, 0x1BEC) = 20;
    at<float>(pl, 0x1BF0) = -12.0f; at<uint32_t>(pl, 0x1BF4) = 0x40400; at<int32_t>(pl, 0x1BF8) = 3;
    // 14. Dante's closing floats (meaning not traced; Nero's setup writes the same fields)
    at<float>(pl, 0x324C) = 60.0f; at<float>(pl, 0x3250) = -1.0f; at<float>(pl, 0x3254) = -1.0f;
    at<float>(pl, 0x3258) = 60.0f; at<float>(pl, 0x325C) = 0.0f; at<float>(pl, 0x3260) = 180.0f;
    // 15. the sword (<weapon>, SE uPlWpVergilYamato::setup 0x5254A0): the sheath on its joint, then the blade in it (its
    // root; the class moves it to the hand with place_weapon). Spawned in that order so the sheath updates first.
    s.blade = s.sheath = 0;
    const std::string& sheath_path = clone && !f.clone.sheath.empty() ? f.clone.sheath : f.weapon.sheath;
    const std::string& blade_path = clone && !f.clone.weapon.empty() ? f.clone.weapon : f.weapon.model;
    if (!f.weapon.sheath.empty()) {
        s.sheath = model_attach::spawn(pl, sheath_path.c_str(), model_attach::RIGID, f.weapon.sheath_joint);
        if (!s.sheath) spdlog::warn("OwnObject: no sheath model {}", sheath_path);
    }
    if (!f.weapon.model.empty()) {
        s.blade = model_attach::spawn(pl, blade_path.c_str(), model_attach::RIGID, s.sheath ? -1 : f.weapon.hand_joint);
        if (s.blade && s.sheath) model_attach::set_parent(s.blade, s.sheath, -1);
        if (s.blade) at<uint32_t>(s.blade, 0x13C) &= ~f.weapon.blade_hide;   // uModel::mPartsDisp[0]
        if (!s.blade) spdlog::warn("OwnObject: no weapon model {}", f.weapon.model);
    }
    // 15b. <weapons>: plugin weapon classes (sdk/PlayerWeapons) as real uPlWeapon objects in cWeaponCtrl, as SE's
    // setupWeapon (0x4F44C0) makes Vergil's four. Then the change lists (two -1s: changeShortWeapon reads past the
    // current id before testing the end), the starting ids, and a switch request: cWeaponCtrl::update enables them
    // (slot 83) and runs slots 141 / 140 on its next run. A class no plugin registered is skipped (its id isn't listed).
    {
        int shorts = 0, longs = 0;
        int32_t first_short = -1, first_long = -1, start_short = -1, start_long = -1;
        for (int32_t& v : s.short_list) v = -1;
        for (int32_t& v : s.long_list) v = -1;
        for (const character_files::WeaponDef& w : f.weapons) {
            const int k = player_weapons::find_class(w.cls.c_str());
            if (k < 0) { spdlog::warn("OwnObject: weapon class {} (id {}) isn't registered; left out", w.cls, w.id); continue; }
            if (w.long_weapon ? longs >= 2 : shorts >= 4) { spdlog::warn("OwnObject: over 4 short / 2 long weapons; {} left out", w.cls); continue; }
            if (!player_weapons::create(pl, k, w.id, w.long_weapon && w.pose)) continue;
            if (w.long_weapon) {
                s.long_list[longs++] = w.id;
                if (first_long < 0) first_long = w.id;
                if (w.start && start_long < 0) start_long = w.id;
            } else {
                s.short_list[shorts++] = w.id;
                if (first_short < 0) first_short = w.id;
                if (w.start && start_short < 0) start_short = w.id;
            }
        }
        if (shorts) at<uintptr_t>(pl, 0x1DAC) = (uintptr_t)s.short_list;
        if (longs) at<uintptr_t>(pl, 0x1DB0) = (uintptr_t)s.long_list;
        if (shorts || longs) {
            at<int32_t>(pl, 0x1DB4) = shorts ? (start_short >= 0 ? start_short : first_short) : -1;   // mShortId
            at<int32_t>(pl, 0x1DB8) = longs ? (start_long >= 0 ? start_long : first_long) : -1;       // mLongId
            at<int32_t>(pl, 0x1DBC) = at<int32_t>(pl, 0x1DB4);                                         // mGripId
            at<int32_t>(pl, 0x1DC0) = -1;                                                              // mEnableShortId
            at<int32_t>(pl, 0x1DC4) = -1;                                                              // mEnableLongId
            at<uint8_t>(pl, 0x1DC8) = 1;                                                               // mIsChangeEnable
            spdlog::info("OwnObject: {:x}: {} short and {} long weapons (holding {} / {})", pl, shorts, longs,
                         at<int32_t>(pl, 0x1DB4), at<int32_t>(pl, 0x1DB8));
            player_weapons::restore_held(pl);   // then the weapons held before the room change (SE: the save)
        }
    }
    // 16. the weapon-change setups, as SE's setupWeapon (0x4F44C0) ends and Dante's setup runs them through its weapon
    // tables: slot 141 setupShortWeaponChange, slot 140 setupLongWeaponChange (thiscall, no arguments, as
    // cWeaponCtrl::update calls them). 140 is where a class sets its lock-on stance table and angle limits.
    {
        const uintptr_t* vt = *reinterpret_cast<const uintptr_t* const*>(pl);
        ((void(__fastcall*)(uintptr_t, void*))vt[141])(pl, nullptr);
        ((void(__fastcall*)(uintptr_t, void*))vt[140])(pl, nullptr);
    }
    s.built = 1;
    spdlog::info("OwnObject: {:x} set up (models {:x} {:x} {:x} {:x})", pl, s.model[0], s.model[1], s.model[2], s.model[3]);
}

void teardown(uintptr_t pl) {
    State& s = state(pl);
    if (s.tag != 'OWNP') return;
    for (uintptr_t* m : {&s.blade, &s.sheath}) {   // already gone after a room change (line 29 is cleared)
        if (*m && model_attach::owner_of(*m) == pl) model_attach::despawn(*m);
        *m = 0;
    }
    // the chains die with the coat (its destructor runs ~cCnsChain on each), before the coat's model goes
    ((void(__stdcall*)(uintptr_t))0x7B2890)(pl + kCoat);
    ((void(__fastcall*)(uintptr_t, void*))0x5229B0)(pl + kHair, nullptr);   // uDevil4Model::~
    ((void(__fastcall*)(uintptr_t, void*))0x5229B0)(pl + kHead, nullptr);
    if (at<uintptr_t>(pl, 0x1E8C) == pl + kColl) at<uintptr_t>(pl, 0x1E8C) = 0;
    ((void(__fastcall*)(uintptr_t, void*))0x50B480)(pl + kColl, nullptr);   // uCollisionMgr::~ (idx / col / atk / dfd)
    for (uintptr_t& m : s.model) {
        release(m);
        m = 0;
    }
    if (forms(pl).tag == 'FRMS') {
        for (auto& r : forms(pl).res)
            for (uintptr_t& m : r) {
                release(m);
                m = 0;
            }
        forms(pl).tag = 0;
    }
    s.tag = 0;
}

bool attack_hit(uintptr_t pl) {
    return pl && state(pl).tag == 'OWNP' && state(pl).hit != 0;
}

uintptr_t weapon_model(uintptr_t pl, int which) {
    if (!pl || state(pl).tag != 'OWNP') return 0;
    const uintptr_t m = which == 0 ? state(pl).blade : which == 1 ? state(pl).sheath : 0;
    return m && model_attach::owner_of(m) == pl ? m : 0;
}

namespace {

// the coat's chains for a form (setup's step 5 with the kept references): each cloth controller gets the form's chain
// (none = off: s_coat_chains skips a chain without a file) and collision, and starts over (the reset byte)
void bind_chains(uintptr_t pl, int form) {
    const uintptr_t* r = forms(pl).res[form];
    const uintptr_t coat = pl + kCoat, cs = r[kResCollision];
    for (int i = 0; i < kChains; ++i) {
        const uintptr_t ctl = coat_chain(pl, i), chn = ctl + 0x30, rc = r[kResChain0 + i];
        release(at<uintptr_t>(chn, 0xFB0));
        at<uintptr_t>(chn, 0xFB0) = 0;
        if (!rc) continue;
        at<uintptr_t>(chn, 0xFB0) = rc;
        const uintptr_t copy = 0x42D160;   // cCnsChain::copyResource (esi = the chain): the chain's own reference
        __asm {
            pushad
            mov esi, chn
            call copy
            popad
        }
        at<uintptr_t>(chn, 0xFB4) = coat;
        call_vslot1(chn, 12, 1);
        release(at<uintptr_t>(chn, 0xFBC));
        at<uintptr_t>(chn, 0xFBC) = cs;
        add_ref(cs);
        at<uintptr_t>(chn, 0xFB8) = pl;
        at<uint8_t>(chn, 0xFD0) = 1;       // reset: the next frames copy the animated pose
    }
}

void apply_tint(uintptr_t pl) {
    using Bmf = void(__fastcall*)(uintptr_t, void*, const float*);
    const float* t = forms(pl).tint;
    for (const uintptr_t m : {pl, pl + kHead, pl + kHair, pl + kCoat})
        if (at<uintptr_t>(m, 0x2E4)) reinterpret_cast<Bmf>(0x9F7A80)(m, nullptr, t);   // uDevil4Model::setBaseMapFactor
}

} // namespace

bool set_form(uintptr_t pl, int form) {
    if (!forms_ok(pl) || form < 0 || form >= kFormCount) return false;
    Forms& F = forms(pl);
    if (!F.present[form]) return false;
    if (F.form == form) return true;
    // f = the netplay session tick (-1 offline): lines up with netplay's save / load lines
    spdlog::info("OwnObject: set_form {:x} {} -> {} f{}", pl, F.form, form, frame_hooks::tick_frame());
    const State& s = state(pl);
    const uintptr_t* r = F.res[form];
    const uintptr_t body = form ? r[kResBody] : s.model[0];
    const uintptr_t head = form && r[kResHead] ? r[kResHead] : s.model[1];
    const uintptr_t coat = form && r[kResCoat] ? r[kResCoat] : s.model[3];
    // the body (DX9 Dante's setupMajinModel: setModel on the same uModel, motion banks kept), then everything that held
    // its old joints: the head (and as the face model again), the hair's constraints, the coat (its form's joints)
    call_vslot1(pl, 16, body);
    model_common(pl, pl, false);
    sub_model(pl, pl + kHead, head, kHeadMap, 5);
    eax_call(0x7AC1D0, pl);   // setFaceModel: motion entry 3
    rebind(pl, pl + kHair, kHairMap, 2);
    int map[8];
    for (int k = 0; k < F.map_n[form]; ++k) map[k] = F.map[form][k];
    sub_model(pl, pl + kCoat, coat, map, F.map_n[form]);
    eax_call(0x7AC270, pl);   // setCoatModel: motion entries 4-6
    eax_call(0x7AF480, pl);   // setVibJointCnst
    bind_chains(pl, form);
    // the motions go on from where they were on the new models (Dante's: start frame = the motion's frame, its own
    // attribute, the interpolation as it was, a set request): body 0-2, face 3, coat 4-6
    for (int c = 0; c < 7; ++c) {
        const uintptr_t mc = pl + 0x2894 + c * 0x3C;
        const uintptr_t mot = at<uintptr_t>(mc, 0x10);
        if (!mot) continue;
        at<float>(mc, 0x20) = at<float>(mot, 0x18);
        at<int16_t>(mc, 0x2A) = at<int16_t>(mc, 0x28);
        at<int16_t>(mc, 0x2C) = 0;
        at<float>(mc, 0x1C) = at<float>(mc, 0x38);
        at<uint8_t>(mc, 0x4) = 1;
        at<uint8_t>(mc, 0x5) = 1;
    }
    call_vslot1(pl, 123, at<uint8_t>(pl, 6));   // setDrawMode: the new models take the body's TransMode
    F.hide_hair = F.hair_off[form];
    F.face_parts = F.parts[form];
    F.form = form;
    if (F.has_tint) apply_tint(pl);
    return true;
}

int form(uintptr_t pl) { return forms_ok(pl) ? forms(pl).form : -1; }

bool mark_clone(uintptr_t pl, uintptr_t owner, const float* pos3, float yaw) {
    if (!pl || state(pl).tag != 'OWNP') return false;
    Forms& F = forms(pl);
    F.clone_owner = owner;
    for (int i = 0; i < 3; ++i) F.clone_pos[i] = pos3 ? pos3[i] : 0.0f;
    F.clone_yaw = yaw;
    F.clone_place = pos3 ? 1 : 0;
    return true;
}

uintptr_t clone_owner(uintptr_t pl) {
    return own_class_object(pl) ? forms(pl).clone_owner : 0;
}

bool take_clone_place(uintptr_t pl, float* pos3, float* yaw) {
    if (!clone_owner(pl) || !forms(pl).clone_place || !forms_ok(pl)) return false;   // after its setup only
    Forms& F = forms(pl);
    for (int i = 0; i < 3; ++i) pos3[i] = F.clone_pos[i];
    *yaw = F.clone_yaw;
    F.clone_place = 0;
    return true;
}

bool has_form(uintptr_t pl, int form) {
    return forms_ok(pl) && form >= 0 && form < kFormCount && forms(pl).present[form];
}

void set_coat_hidden(uintptr_t pl, bool hidden) {
    if (forms_ok(pl)) forms(pl).hide_coat = hidden ? 1 : 0;
}

bool part_hidden(uintptr_t pl, int part) {
    return forms_ok(pl) && ((part == 1 && forms(pl).hide_hair) || (part == 2 && forms(pl).hide_coat));
}

void tint_of(uintptr_t pl, float rgb[3]) {
    const bool own = forms_ok(pl) && forms(pl).has_tint;
    for (int channel = 0; channel < 3; ++channel) rgb[channel] = own ? forms(pl).tint[channel] : 1.0f;
}

void set_tint(uintptr_t pl, const float rgb[3]) {
    if (!forms_ok(pl) || !rgb) return;
    Forms& F = forms(pl);
    for (int i = 0; i < 3; ++i) F.tint[i] = rgb[i];
    F.has_tint = (rgb[0] != 1.0f || rgb[1] != 1.0f || rgb[2] != 1.0f) ? 1 : 0;
    apply_tint(pl);
}

bool place_weapon(uintptr_t pl, int blade_joint, int sheath_joint) {
    if (!pl || state(pl).tag != 'OWNP') return false;
    State& s = state(pl);
    const bool sheath = s.sheath && model_attach::owner_of(s.sheath) == pl;
    const bool blade = s.blade && model_attach::owner_of(s.blade) == pl;
    // a joint the model shown lacks (the SE DT bodies have no left hand 153) keeps the weapon where it is: parented to
    // a missing joint it went to the model's origin (the Yamato at his feet in the DT air Stinger, 2026-12-07)
    if (sheath_joint >= 0 && !joint(pl, sheath_joint)) sheath_joint = -1;
    if (blade_joint >= 0 && !joint(pl, blade_joint)) blade_joint = -1;
    if (sheath && sheath_joint >= 0) model_attach::set_parent(s.sheath, pl, sheath_joint);
    if (blade) {
        if (blade_joint >= 0) model_attach::set_parent(s.blade, pl, blade_joint);
        else if (sheath) model_attach::set_parent(s.blade, s.sheath, -1);
    }
    return sheath || blade;
}

} // namespace own_object
