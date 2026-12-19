#include "DanteJdc.hpp"
#include "../sdk/PlayerExt.hpp"
#include "../sdk/BossMoves.hpp"
#include "../sdk/uCollisionMgr.hpp"

#include "Windows.h"
#undef WIN32_LEAN_AND_MEAN
#include <shellapi.h>
#define WIN32_LEAN_AND_MEAN

#if 1
bool DanteJdc::mod_enabled = false;
bool DanteJdc::alt_input_enabled = false;
bool DanteJdc::inertia_enabled  = false;
bool DanteJdc::hit_stop_enabled = true;

// The cut's own data, used only while the mod is on (2026-12-15). The old files replaced stock ones (Collision\wp002.atk /
// .col, effect\efl\com\ec002_00v0 / v1), so they changed Slash Dimension for anyone who had them, mod on or off, and two
// players with different files desynced online. Now:
//   - the hit (damage, levels, hit stop, the one capsule) is written into each hit group the shell makes (detour14),
//     from the values the old wp002.atk / wp002.col held: no file, nothing to differ between machines;
//   - the look is the old ec002_00v0 under its own name: effect list 2 entry 0x8E (the shell's effect, played only by
//     uPlDanteShl019::setup 0x81F786) points at it while the mod is on and the file is there. The old ec002_00v1 edit
//     acted only with the mod off (0x8F is stock Slash Dimension's effect at 0x7E183B, which the mod swaps for 0xA2).
constexpr const char* kEffectFile = ".\\nativePC\\effect\\efl\\com\\ec002_00v0_jdc.efl";
static char g_effect_path[] = "effect\\efl\\com\\ec002_00v0_jdc";   // the game's path, without the extension
constexpr uintptr_t kEffectPathTable = 0x00DEB8B8;   // sDevil4Effect's path arrays, one per list (effect_list_table.md)
constexpr int kEffectList = 2;
constexpr int kShellEffect = 0x8E;

// Each Dante's Judgement Cut state lives in his DanteExt (sdk/PlayerExt.hpp, its address at [Dante+14DF8h]):
// the flag and the spawn gate (+0 / +1), the cut's position (+4), and its shell's multi-hit (hits left +14h, next hit's
// timer +18h). The shell (uPlDanteShl019) reaches its Dante through its owner, [shell+17B0h], which the spawn sets.
uintptr_t DanteJdc::jmp_ret1 = NULL;
    constexpr uintptr_t detour1_push1 = 0x00486640;
    constexpr uintptr_t detour1_mov1  = 0x00E559D8;
    constexpr uintptr_t detour1_call1 = 0x00A47AA0;
uintptr_t DanteJdc::jmp_ret2 = NULL;
    constexpr uintptr_t detour2_call1 = 0x0081F970;
    constexpr uintptr_t detour2_jne   = 0x007E134D;
    float jdcTimer2 = 6.0f;
    float jdcTimer1 = 5.0f;
uintptr_t DanteJdc::jmp_ret4 = NULL;
    constexpr uintptr_t detour4_mov1 = 0x00C3C6EC;
    float jdcDelay = 0.0f;
uintptr_t DanteJdc::jmp_ret5 = NULL;
    float jdcOffsetAdd = 4.0f;
    int jdcHitcountDefault = 5;
uintptr_t DanteJdc::jmp_ret6 = NULL;
    constexpr uintptr_t detour6_call1 = 0x0050CB80;
uintptr_t DanteJdc::jmp_ret7 = NULL;
uintptr_t DanteJdc::jmp_ret8 = NULL;
uintptr_t DanteJdc::jmp_ret9 = NULL;
    float jdcSDprojectileDelay = 40.0f;
    constexpr uintptr_t detour9_comiss1 = 0x00E163C8;
uintptr_t DanteJdc::jmp_ret10 = NULL;
    float jdcBounce = 7.0f;
    float jdcEpsilon = 0.001f;
    constexpr uintptr_t detour10_call1 = 0x007BA210;
uintptr_t DanteJdc::jmp_ret11 = NULL;
uintptr_t DanteJdc::jmp_ret12 = NULL;
uintptr_t DanteJdc::jmp_ret14 = NULL;
    constexpr uintptr_t detour14_life = 0x00C0ECF4;   // the original instruction's operand (the group's life, -1)
uintptr_t DanteJdc::jmp_ret13 = NULL;
    constexpr uintptr_t detour13_jmp = 0x007E191A;
    constexpr uintptr_t detour13_call1 = 0x00821450;
    constexpr uintptr_t detour13_call2 = 0x008213B0;
    constexpr uintptr_t detour13_vfx_call = 0x480480;
    constexpr uintptr_t fld_addr = 0x00B9A238;
    float sheatheFrame = 91.0f;

static bool fileExists = false;   // the cut's effect file

#include <filesystem>
static void SeeIfFileExists() {
    fileExists = std::filesystem::exists(kEffectFile);
}

// Files the old Judgement Cut download put under stock names (another mod may ship them too): they change Slash
// Dimension whether this mod is on or not.
static bool g_old_files = false;
static void look_for_old_files() {
    g_old_files = std::filesystem::exists(".\\nativePC\\Collision\\wp002.atk") ||
                  std::filesystem::exists(".\\nativePC\\effect\\efl\\com\\ec002_00v0.efl");
}

void DanteJdc::toggle(bool enable) {
    if (enable) {
        install_patch_offset(0x3E15D1, patch1, "\x90\x90\x90\x90\x90\x90", 6);
        install_patch_offset(0x3E18A7, patch2, "\xBA\x92\x00\x00\x00", 5);
        SeeIfFileExists();
        const uintptr_t list = *reinterpret_cast<const uintptr_t*>(kEffectPathTable + 4 * kEffectList);
        if (fileExists && list) {
            const char* path = g_effect_path;
            install_patch_absolute(list + 4 * kShellEffect, patch_effect, reinterpret_cast<const char*>(&path), 4);
        } else {
            patch_effect.reset();
        }
    }
    else {
        patch1.reset();
        patch2.reset();
        patch_effect.reset();
    }
}

// set jdc vars
naked void detour1(void) {
    _asm {
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode

            pushad
            mov ebp, esi // the Dante doing the move (sMediator's mpPlayer is player 1 only)
            mov ebx, [ebp+0x14DF8] // his DanteExt (sdk/PlayerExt.hpp)
            test ebx, ebx
            je noext
            mov eax, [ebp+0x16D0]
            cmp byte ptr [DanteJdc::alt_input_enabled], 0
            je flagset
            mov eax, [ebp+0x2260]
        flagset:
            test eax, eax
            je handler
            mov byte ptr [ebx+0x00], 1 // jdc_flag
            mov eax, [ebp+0x3080]
            test eax,eax
            je handler
            fld [eax+0x40]
            fstp [ebx+0x04] // jdc_pos
            fld [eax+0x44]
            fstp [ebx+0x08]
            fld [eax+0x48]
            fstp [ebx+0x0C]
            push detour1_push1
            mov ecx, [ebp+0x00001D64]
            mov edx, [detour1_mov1] // 00E559D8
            mov edx, [edx] // added this so we don't mov our addr
            push 01
            push 01
            lea eax, [ebx+0x04]
            push eax
            push ebp
            push 0x000000D3 // sound id
            push ecx
            push edx
            call detour1_call1 // spawn sound // 00A47AA0
            popad
            jmp originalcode

        handler:
            mov byte ptr [ebx+0x00], 0
        noext:
            popad
		originalcode:
            mov ecx,esi
            fstp dword ptr [esp+0x04]
        // jmp_ret:
			jmp dword ptr [DanteJdc::jmp_ret1]
    }
}

// spawn jdc
naked void detour2(void) {
    _asm {
        pushfd
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode
        
            pushad
            mov ebp, esi // the Dante doing the move
            mov ebx, [ebp+0x14DF8] // his DanteExt (sdk/PlayerExt.hpp)
            test ebx, ebx
            je handler
            cmp byte ptr [ebx+0x00], 0 // jdc_flag
            je handler
            mov eax, [ebp+0x000028A4]
            movss xmm0, [eax+0x18]
            comiss xmm0, [jdcTimer1]
            jb JdcGate
            cmp byte ptr [ebx+0x01],1 // jdc_ready
            jne handler
            // spawn the shell as Slash Dimension's spawn does (sub_7BC6D0): edi = the position, the owner pushed (cdecl)
            lea edi, [ebx+0x04]
            push ebp
            call detour2_call1 // Spawn effect + hitbox // sub_81F970
            add esp, 4
            mov byte ptr [ebx+0x01],0
            popad
            jmp originalcode

        JdcGate:
            mov byte ptr [ebx+0x01],1
        handler:
            popad
		originalcode:
            popfd
            sub eax, 01
            jne jmp_jne
        //jmp_return:
			jmp dword ptr [DanteJdc::jmp_ret2]
        jmp_jne:
            jmp dword ptr [detour2_jne] // DevilMayCry4_DX9.exe+3E134D
    }
}

// The cut's shell (uPlDanteShl019): its owner [shell+17B0h] is the Dante whose block holds the multi-hit state. One
// cut at a time per Dante, as one at a time for everyone before (Slash Dimension's shells share it, as they did).
template <class T> static inline T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

static player_ext::DanteExt* shell_ext(uintptr_t shell) {
    const uintptr_t owner = at<uintptr_t>(shell, 0x17B0);
    return owner ? player_ext::dante(owner) : nullptr;
}

// Multi-hit: each time the shell's timer passes the next hit's, count a hit and let it hit again.
static void __stdcall jdc_multi_hit(uintptr_t shell) {
    player_ext::DanteExt* e = shell_ext(shell);
    if (!e) return;
    if (at<float>(shell, 0x10) + at<float>(shell, 0x1790) < e->jdc_offset) return;
    const int before = e->jdc_hits_left;
    e->jdc_hits_left = before - 1;
    if (before == 1) {
        e->jdc_offset = 0.0f;
        return;
    }
    e->jdc_offset += jdcOffsetAdd;
    at<uint8_t>(shell, 0x15) = 0;
}

// At the shell's despawn point: stay (0) while hits are left, else go (2) and reset the count for the next cut.
static void __stdcall jdc_despawn_state(uintptr_t shell) {
    player_ext::DanteExt* e = shell_ext(shell);
    if (!e) {
        at<uint8_t>(shell, 0x14) = 1;
        return;
    }
    if (e->jdc_hits_left != 0) {
        at<uint8_t>(shell, 0x14) = 0;
        return;
    }
    e->jdc_hits_left = jdcHitcountDefault;
    at<uint8_t>(shell, 0x14) = 2;
}

// The screen shake stays for the last hit only.
static bool __stdcall jdc_shake(uintptr_t shell) {
    player_ext::DanteExt* e = shell_ext(shell);
    return !e || e->jdc_hits_left == 1;
}

// The cut's hit, from the old wp002.atk entry "kuukan" and wp002.col (one capsule of radius 300 from the shell to 150 cm
// ahead, where stock has 9 tall capsules of radius 150 over a wide area). setCollision_1 copied the stock entry into the
// group (+0xA4) and made its collisions on the stock shapes; the group keeps its own copy, so only this group changes.
static kCollPrim g_cut_capsule = [] {
    kCollPrim prim{};
    prim.mType = PRIM_TYPE_CAPSULE;
    prim.mBone0 = -1;
    prim.mBone1 = -1;
    prim.mRadius = 300.0f;
    prim.mPos1.z = 150.0f;   // mPos0 stays at the shell
    prim.mDummy = -1;
    return prim;
}();

static void __stdcall jdc_hit_group(cCollisionGroup* group) {
    kAttackStatus& status = group->mAttackStatus;
    status.mDamageValue = 25.0f;
    status.mAttackLvI = 2;
    status.mAttackLvB = 0;
    status.mHitStopTimer = DanteJdc::hit_stop_enabled ? 40 : 1;   // the download's "no hit stop" copy had 1
    status.mDamageTypeB = 4;
    status.mHitmarkAngle = 31;
    status.mStylishPoint = 50.0f;
    status.mDTAdd = 50.0f;
    for (int index = 0; index < group->mNum; ++index) {
        if (group->mppCollision && group->mppCollision[index]) {
            group->mppCollision[index]->mpCollPrim = &g_cut_capsule;
        }
    }
}

// Each hit group the shell makes (uPlDanteShl019::update 0x81F901, eax = the group, past its null check)
naked void detour14(void) {
    _asm {
            cmp byte ptr [DanteJdc::mod_enabled], 0
            je originalcode

            pushad
            push eax
            call jdc_hit_group
            popad
        originalcode:
            mov ecx, [detour14_life]
            movss xmm0, [ecx] // movss xmm0, ds:flt_C0ECF4 (ecx is set again right after)
            jmp dword ptr [DanteJdc::jmp_ret14]
    }
}

// Reduce JDC hitbox delay
naked void detour4(void) {
    _asm {
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode

            movss xmm0, [jdcDelay]
            jmp jmp_return

		originalcode:
            push eax // movss xmm0, [detour_mov1] movs our addr rather than the value
            mov eax, [detour4_mov1]
            movss xmm0, [eax] // DevilMayCry4_DX9.exe+83C6EC
            pop eax
        jmp_return:
			jmp dword ptr [DanteJdc::jmp_ret4]
    }
}

// Multi-hit jdc (esi = the shell)
naked void detour5(void) {
    _asm {
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode

            pushad
            push esi
            call jdc_multi_hit
            popad
		originalcode:
            cmp byte ptr [esi+0x15], 00
            movss xmm0, [esi+0x10]
        // jmp_return:
			jmp dword ptr [DanteJdc::jmp_ret5]
    }
}

// Stop jdc despawn timer (esi = the shell)
naked void detour6(void) {
    _asm {
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode

            pushad
            push esi
            call jdc_despawn_state // writes the shell's state byte
            popad
            call detour6_call1
            jmp jmp_return

		originalcode:
            mov byte ptr [esi+0x14], 01
            call detour6_call1
        jmp_return:
			jmp dword ptr [DanteJdc::jmp_ret6]
    }
}

// Change SD effect
naked void detour7(void) {
    _asm {
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode

            mov edx, 0x000000A2
            jmp jmp_return

		originalcode:
            mov edx, 0x0000008F
        jmp_return:
			jmp dword ptr [DanteJdc::jmp_ret7]
    }
}

// Change SD anim
naked void detour8(void) {
    _asm {
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode

            push 0x00000905
            jmp jmp_return

		originalcode:
            push 0x00000900
        jmp_return:
			jmp dword ptr [DanteJdc::jmp_ret8]
    }
}

// Reduce SD projectile delay
naked void detour9(void) {
    _asm {
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode

            comiss xmm0, [jdcSDprojectileDelay]
            jmp jmp_return
		originalcode:
            push eax
            mov eax, [detour9_comiss1]
            comiss xmm0, [eax] // [DevilMayCry4_DX9.exe+A163C8]
            pop eax
        jmp_return:
			jmp dword ptr [DanteJdc::jmp_ret9]
    }
}

// JDC inertia carry
naked void detour10(void) {
    _asm {
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode
            cmp byte ptr [DanteJdc::inertia_enabled], 0
            je originalcode

            push eax
            mov eax, [esi+0x14DF8] // DanteExt (sdk/PlayerExt.hpp)
            test eax, eax
            je handler
            mov al, [eax+0x00] // jdc_flag
            test al, al
            je handler
            movss xmm6, [esi+0x1E1C]
            comiss xmm6, [jdcEpsilon]
            jb handler
            mov eax,esi
            call detour10_call1
            pop eax
            fld [esi+0x1E30]
            fstp [esi+0x00000EC0]
            fld [esi+0x1E38]
            fstp [esi+0xEC8]
            fld [jdcBounce]
            fstp [esi+0xEC4]
            jmp jmp_return

        handler:
            pop eax
		originalcode:
            movss [esi+0x00000EC4], xmm0
        jmp_return:
			jmp dword ptr [DanteJdc::jmp_ret10]
    }
}

// JDC inertia enable
naked void detour11(void) {
    _asm {
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode
            cmp byte ptr [DanteJdc::inertia_enabled], 0
            je originalcode

            push eax
            mov eax, [esi+0x14DF8] // DanteExt (sdk/PlayerExt.hpp)
            test eax, eax
            je handler
            mov al, [eax+0x00] // jdc_flag
            test al,al
            je handler
            pop eax
            jmp jmp_return
        handler:
            pop eax
		originalcode:
            movss [esi+0x00001E1C], xmm0
            movss [esi+0x00001E20], xmm0
        jmp_return:
			jmp dword ptr [DanteJdc::jmp_ret11]
    }
}

// Reduce screenshake
naked void detour12(void) {
    _asm {
            mov eax, [edx+0x000000D0] // org code
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je originalcode

            pushad
            push esi // the shell
            call jdc_shake
            test al, al
            popad // flags survive popad
            jnz originalcode

            xor eax, eax

        originalcode:
            jmp [DanteJdc::jmp_ret12]
    }
}

naked void detour13() {
    _asm {
			cmp byte ptr [DanteJdc::mod_enabled], 0
			je code

            cmp byte ptr [esi+0x00002A54], 01
            je retcode

            cmp word ptr [esi+0x334],0x0908
            je conditional_jump

            movss xmm0, [esi+0x348]
            comiss xmm0, [sheatheFrame]
            jb conditional_jump

            fld1
            sub esp,0x0C
            fstp dword ptr [esp+0x08]
            mov al,0x01
            fldz
            mov ecx,esi
            fstp dword ptr [esp+0x04]
            fld dword ptr [fld_addr]
            fstp dword ptr [esp]
            push 0x00
            push 0x00000908
            call [detour13_call1]
            push esi
            push edi
            mov esi,0x00000004
            xor edi,edi
            call [detour13_call2]
            pop edi
            pop esi
            push esi
            push 0x14
            push -0x01
            push 0x08
            push esi
            mov edx,0xA2
            mov eax,2
            call [detour13_vfx_call]
            jmp [detour13_jmp]

        code:
            cmp byte ptr [esi+0x00002A54],01
        retcode:
            jmp [DanteJdc::jmp_ret13] // jumps to jne detour13_jmp
        conditional_jump:
            jmp [detour13_jmp]
    }
}

// The boss Dante's Judgement Cut (sdk/BossMoves.hpp): the Yamato aerial rave (Darkslayer, style button in the air) with
// lock-on held and the stick back, which makes the cut whichever input setting is on (lock-on, or lock-on + back).
// Picked only while he is in Darkslayer.
static void register_boss_move() {
    using namespace boss_moves;
    Move m;
    m.name = "Judgement Cut";
    m.enabled = &DanteJdc::mod_enabled;
    m.style = STYLE_DARKSLAYER;
    m.input(BTN_LOCK_ON, STICK_AWAY, 3).input(BTN_LOCK_ON | BTN_STYLE, STICK_AWAY, 1);
    m.min_run = 45.0f;
    m.where = WHERE_AIR;
    m.min_dist = 300.0f; m.max_dist = 2000.0f;
    m.stands_in = AIR_ATTACKS;
    m.chance = 0.3f; m.cooldown = 600.0f;
    add(m);
}

std::optional<std::string> DanteJdc::on_initialize() {
    if (!install_hook_offset(0x3E1189, hook1, &detour1, &jmp_ret1, 6)) { // set jdc vars
        spdlog::error("Failed to init DanteJdc mod\n");
        return "Failed to init DanteJdc mod";
    }
    if (!install_hook_offset(0x3E110C, hook2, &detour2, &jmp_ret2, 9)) { // spawn jdc
        spdlog::error("Failed to init DanteJdc mod2\n");
        return "Failed to init DanteJdc mod2";
    }
    // (the cut's position: the spawn now passes it, as Slash Dimension's does, so the spawner needs no hook)
    if (!player_ext::hook_installed) {   // one installer: whichever mod needs per-player state first
        if (!install_hook_absolute(player_ext::kSetupSite, hook_ext_setup, &player_ext::detour_setup, &player_ext::jmp_ret_setup, 6) ||
            !install_hook_absolute(player_ext::kDtorSite, hook_ext_dtor, &player_ext::detour_dtor, &player_ext::jmp_ret_dtor, 6)) {
            spdlog::error("Failed to init DanteJdc (player_ext)\n");
            return "Failed to init DanteJdc (player_ext)";
        }
        player_ext::hook_installed = true;
    }
    register_boss_move();
    if (!install_hook_offset(0x41F78B, hook4, &detour4, &jmp_ret4, 8)) { // Reduce JDC hitbox delay
        spdlog::error("Failed to init DanteJdc mod4\n");
        return "Failed to init DanteJdc mod4";
    }
    if (!install_hook_offset(0x41F8A3, hook5, &detour5, &jmp_ret5, 9)) { // Multi-hit jdc
        spdlog::error("Failed to init DanteJdc mod5\n");
        return "Failed to init DanteJdc mod5";
    }
    if (!install_hook_offset(0x41F95D, hook6, &detour6, &jmp_ret6, 9)) { // Stop jdc despawn timer
        spdlog::error("Failed to init DanteJdc mod6\n");
        return "Failed to init DanteJdc mod6";
    }
    if (!install_hook_offset(0x3E183B, hook7, &detour7, &jmp_ret7, 5)) { // Change SD effect
        spdlog::error("Failed to init DanteJdc mod7\n");
        return "Failed to init DanteJdc mod7";
    }
    if (!install_hook_offset(0x3E17C3, hook8, &detour8, &jmp_ret8, 5)) { // Change SD anim
        spdlog::error("Failed to init DanteJdc mod8\n");
        return "Failed to init DanteJdc mod8";
    }
    if (!install_hook_offset(0x3E15F9, hook9, &detour9, &jmp_ret9, 7)) { // Reduce SD projectile delay
        spdlog::error("Failed to init DanteJdc mod9\n");
        return "Failed to init DanteJdc mod9";
    }
    if (!install_hook_offset(0x3E12FE, hook10, &detour10, &jmp_ret10, 8)) { // JDC inertia carry
        spdlog::error("Failed to init DanteJdc mod10\n");
        return "Failed to init DanteJdc mod10";
    }
    if (!install_hook_offset(0x3E12AD, hook11, &detour11, &jmp_ret11, 16)) { // JDC inertia enable
        spdlog::error("Failed to init DanteJdc mod11\n");
        return "Failed to init DanteJdc mod11";
    }
    if (!install_hook_offset(0x41F932, hook12, &detour12, &jmp_ret12, 6)) { // Reduce screenshake
        spdlog::error("Failed to init DanteJdc mod12\n");
        return "Failed to init DanteJdc mod12";
    }
    if (!install_hook_offset(0x3E15CA, hook13, &detour13, &jmp_ret13, 7)) {
        spdlog::error("Failed to init DanteJdc mod13\n");
        return "Failed to init DanteJdc mod13";
    }
    if (!install_hook_offset(0x41F901, hook14, &detour14, &jmp_ret14, 8)) { // the cut's hit values
        spdlog::error("Failed to init DanteJdc mod14\n");
        return "Failed to init DanteJdc mod14";
    }
    return Mod::on_initialize();
}

void DanteJdc::on_gui_frame(int display) {
    if (display == DISPLAY_DANTE_A) {
        ImGui::BeginGroup();
        if (ImGui::Checkbox(_("Judgement Cut"), &mod_enabled))
            toggle(mod_enabled);
        ImGui::SameLine();
        help_marker(_("Activate judgement cut when performing Yamato aerial rave with lock-on."
                      "Perform normal inertia-less Yamato rave on lock-off\n"
                      "The cut's look needs its effect file (Download Judgement Cut Files) and \"HDD File Priority\" at the top "
                      "of the Debug page; without it the cut plays with Slash Dimension's effect"));
        if (mod_enabled) {
            ImGui::Indent(lineIndent);
            ImGui::Checkbox(_("Lock-on + back input"), &alt_input_enabled);
            ImGui::SameLine();
            help_marker(_("Bind jdc activation to lock-on + back"));
            ImGui::Checkbox(_("Inertia enable"), &DanteJdc::inertia_enabled);
            ImGui::Checkbox(_("Hit stop"), &DanteJdc::hit_stop_enabled);
            ImGui::SameLine();
            help_marker(_("Each hit of the cut freezes the target for a moment. Off: barely at all"));
            ImGui::Unindent(lineIndent);
        }
        if (g_old_files) {
            ImGui::TextWrapped(_("Old Judgement Cut files found (nativePC\\Collision\\wp002.atk / .col, "
                                 "effect\\efl\\com\\ec002_00v0 / v1): they change Slash Dimension even with this off. "
                                 "Remove them; the cut no longer uses them."));
        }
        if (!fileExists) {
            if (ImGui::Button(_("Download Judgement Cut Files"))) {
                ShellExecuteA(NULL, "open", "https://github.com/muhopensores/dmc4_hook/releases", NULL, NULL, SW_SHOWNORMAL);
            }
            ImGui::SameLine();
            help_marker(_("Clicking this button will open https://github.com/muhopensores/dmc4_hook/releases\n"
                          "From here you can download optional files for mods that require them, found in the Assets section of each "
                          "dmc4_hook release\n"
                          "Once you've downloadeded and installed these files (I recommend using Fluffy Mod Manager), "
                          "restart the game and tick \"HDD File Priority\" in the Debug tab before you load into a stage\n"
                          "This mod gives Dante Judgement Cut; this file is its look (effect\\efl\\com\\ec002_00v0_jdc)"));
        }
        ImGui::EndGroup();
    }
}

void DanteJdc::on_config_load(const utility::Config& cfg) {
    mod_enabled = cfg.get<bool>("dante_jdc").value_or(false);
    SeeIfFileExists();     // the look only: the cut runs without its effect file (same hits on every machine)
    look_for_old_files();
    toggle(mod_enabled);   // also off: a session leaving the host's settings switches it back
    alt_input_enabled = cfg.get<bool>("jdc_alt_input").value_or(true);
    DanteJdc::inertia_enabled = cfg.get<bool>("jdc_inertia").value_or(true);
    DanteJdc::hit_stop_enabled = cfg.get<bool>("jdc_hit_stop").value_or(true);
}

void DanteJdc::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("dante_jdc", mod_enabled);
    cfg.set<bool>("jdc_alt_input", alt_input_enabled);
    cfg.set<bool>("jdc_inertia", DanteJdc::inertia_enabled);
    cfg.set<bool>("jdc_hit_stop", DanteJdc::hit_stop_enabled);
}
#endif
