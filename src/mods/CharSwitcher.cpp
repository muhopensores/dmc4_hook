#include "../sdk/Clones.hpp"
#include "../sdk/OwnObject.hpp"
#include "CharSwitcher.hpp"
#include "sdk/Devil4.hpp"
#include "sdk/StringData.hpp"

bool CharSwitcher::mod_enabled = false;
bool CharSwitcher::blocked = false;
bool CharSwitcher::mod_pending = false;
bool CharSwitcher::inertia_enabled = true;
constexpr uintptr_t sArea               = 0x00E552C8;
constexpr uintptr_t sSave               = 0x00E558C8;
uintptr_t primaryActor                  = NULL;
uintptr_t secondaryActor                = NULL;
uintptr_t primaryHUD                    = NULL;
uintptr_t secondaryHUD                  = NULL;
float swapGrav                          = -1.0f;
float ySpawn                            = -9000.0f;
int16_t desiredInput1                   = 0;
int16_t desiredInput2                   = 0;
uint32_t kbInput                        = 70; // F
bool kbInputPressed                     = false;
int16_t prevInput                       = 0;
float SSwordRange                       = 26.0f;
uint32_t macroSwitchRequestTicks        = 0;
constexpr uint32_t MACRO_SWITCH_REQUEST_TICKS = 8;
uint32_t macroSwitchTargetRole          = CharSwitcher::CHARACTER_INVALID;
uint32_t macroSwitchSettleTicks         = 0;
uint32_t lastObservedCharacterRole      = CharSwitcher::CHARACTER_INVALID;
constexpr uint32_t MACRO_SWITCH_SETTLE_TICKS = 4;

uintptr_t CharSwitcher::jmp_ret2 = NULL;
    constexpr uintptr_t detour2_call1 = 0x008DF530;
uintptr_t CharSwitcher::jmp_ret3 = NULL;
uintptr_t CharSwitcher::jmp_ret4 = NULL;
    // Dante
    constexpr uintptr_t detour4_call1  = 0x00503240;
    constexpr uintptr_t detour4_call2  = 0x0076F200;
    constexpr uintptr_t detour4_call3  = 0x005079D0;
    constexpr uintptr_t detour4_call4  = 0x007B2150;
    // Nero                            
    constexpr uintptr_t detour4_call5  = 0x00507A90;
    constexpr uintptr_t detour4_call6  = 0x0076E790;
    constexpr uintptr_t detour4_call7  = 0x005079D0;
    constexpr uintptr_t detour4_call8  = 0x007E1B30;
    constexpr uintptr_t detour4_call9  = 0x008DC540;
    // Originalcode
    constexpr uintptr_t detour4_call10 = 0x004A5AA0;
uintptr_t CharSwitcher::jmp_ret5 = NULL;
uintptr_t CharSwitcher::jmp_ret6 = NULL;
    constexpr uintptr_t detour6_call1  = 0x007ACEE0;
uintptr_t CharSwitcher::jmp_ret7 = NULL;
uintptr_t CharSwitcher::jmp_ret8 = NULL;
uintptr_t CharSwitcher::jmp_ret9 = NULL;
uintptr_t CharSwitcher::jmp_ret10 = NULL;

bool CharSwitcher::external_spawn_requested = false;

void CharSwitcher::toggle(bool enable) {
    if (enable) {
        install_patch_offset(0x094B55, patch1, "\xEB\x19", 2); // Load Dante's Save

    } else {
        patch1.reset();
    }
}

void CharSwitcher::toggle2(bool enable) {
    if (enable) {
        install_patch_offset(0x3AA5D6, patch2, "\x90\x90\x90\x90\x90\x90\x90\x90", 8); // Disable transitioning inertia dampener 1
        install_patch_offset(0x3AA5E0, patch3, "\x90\x90\x90\x90\x90\x90\x90\x90", 8); // Disable transitioning inertia dampener 2
        install_patch_offset(0x3AA61E, patch4, "\x90\x90\x90\x90\x90\x90\x90\x90", 8); // Disable transitioning inertia dampener 3
    } else {
        patch2.reset();
        patch3.reset();
        patch4.reset();
    }
}

// Arc file load mk4
naked void detour2(void) {
    _asm {
            push eax
            mov al, [CharSwitcher::mod_pending]
            cmp byte ptr [CharSwitcher::blocked], 0
            je storeenabled
            xor al, al
        storeenabled:
            mov [CharSwitcher::mod_enabled], al
            cmp al, 1
            pop eax
            je ModCode
            jmp originalcode

        ModCode:
            push ecx
            mov ecx, [0x00E552C8]
            mov ecx, [ecx]
            mov ecx, [ecx+0x3834]
            mov ecx, [ecx+0x28]
            test cl, cl
            pop ecx
            je NeroArc
        // DanteArc:
            pushad
            push 0x00008002 
            push 0x00B90CE8 
            mov eax, [0x00E552D0]
            mov eax, [eax]
            push 0x00EAD4A0
            call dword ptr [detour2_call1]
            popad
            jmp originalcode

        NeroArc:
            pushad
            push 0x00008002
            push 0x00B90CD0
            mov eax, [0x00E552D0]
            mov eax, [eax]
            push 0x00EAD4A0
            call dword ptr [detour2_call1]
            popad
        originalcode:
            push ebx
            push esi
            push edi
            mov edi, [0x00E558B8]
            mov edi, [edi]
            jmp dword ptr [CharSwitcher::jmp_ret2]
    }
}

// Get primary actor
naked void detour3(void) {
    _asm {
            cmp byte ptr [CharSwitcher::mod_enabled], 0
			je originalcode

            mov [primaryActor], eax

        originalcode:
            mov eax, [0x00E552CC]
            mov eax, [eax]
            jmp dword ptr [CharSwitcher::jmp_ret3]
    }
}

// An own-object clone (sdk/Clones: Vergil's Doppelganger) never becomes sMediator's player, whoever's spawn the one-shot
// flag below was for: two clones made in one frame (two Vergils in co-op), or one re-made by a netplay rollback, left
// the second without it, and it took player 1's place (the camera and HUD followed the clone, 2026-12-13)
extern "C" bool __stdcall charswitcher_is_own_clone(uintptr_t unit) { return own_object::clone_owner(unit) != 0; }

// Spawn Secondary Actor and HUD (ecx = the unit setGameSystem makes sMediator's player, eax = sMediator)
naked void detour4(void) {
    _asm {
            push eax
            push ecx
            push edx
            push ecx
            call charswitcher_is_own_clone
            test al, al
            pop edx
            pop ecx
            pop eax
            jnz retcode
            cmp byte ptr [CharSwitcher::external_spawn_requested], 1
            je allow_doppel
            cmp byte ptr [CharSwitcher::mod_enabled], 0
			je originalcode

            pushad
            mov eax, [primaryActor]
            cmp eax, ecx
            jne handler
            mov ebp, [0x00E552CC]
            mov ebp, [ebp]
            mov ebp, [ebp+0x284]
            push dword ptr [ebp+0x18]
            pop [primaryHUD]
            mov ebp, [0x00E552C8]
            mov ebp, [ebp]
            mov ebp, [ebp+0x3834]
            mov ecx, [ebp+0x28]
            test ecx, ecx
            je NeroInit
        // DanteInit:
            // Create HUD
            mov ecx, [0x00E1434C]
            mov ecx, [ecx]
            mov edx, [ecx]
            mov eax, [edx+0x14]
            push 0x10
            push 0x0000025C
            call eax
            mov esi, eax
            call dword ptr [detour4_call1]
            // Lock-on
            mov [secondaryHUD], eax
            mov ecx, [0x00E1434C]
            mov ecx, [ecx]
            mov edx, [ecx]
            mov eax, [edx+0x14]
            push 0x10
            push 0x58
            call eax
            call dword ptr [detour4_call2]
            mov ecx, [secondaryHUD]
            mov [ecx+0x28], eax
            mov edx, [eax]
            mov ecx, eax
            mov eax, [edx+0x14]
            call eax
            call [detour4_call3]
            // Spawn character
            mov ecx, [0x00E1434C]
            mov ecx, [ecx]
            mov eax, [ecx]
            mov edx, [eax+0x14]
            push 0x10
            push 0x000152F0
            call edx
            call dword ptr [detour4_call4]
            push 0x0F
            jmp Spawn

        NeroInit:
            // Create HUD
            mov ecx, [0x00E1434C]
            mov ecx, [ecx]
            mov eax, [ecx]
            mov edx, [eax+0x14]
            push 0x10
            push 0x0000023C
            call edx
            mov esi, eax
            call dword ptr [detour4_call5]
            mov [secondaryHUD], eax
            // Lock-on
            mov ecx, [0x00E1434C]
            mov ecx, [ecx]
            mov edx, [ecx]
            mov eax, [edx+0x14]
            push 0x10
            push 0x70
            call eax
            call dword ptr [detour4_call6]
            mov ecx, [secondaryHUD]
            mov [ecx+0x28], eax
            mov edx, [eax]
            mov ecx, eax
            mov eax, [edx+0x14]
            call eax
            call dword ptr [detour4_call7]
            // Spawn character
            mov ecx, [0x00E1434C]
            mov ecx, [ecx]
            mov eax, [ecx]
            mov edx, [eax+0x14]
            push 0x10
            push 0x0000D680
            call edx
            mov esi, eax
            call dword ptr [detour4_call8]
            push 0x0D
        Spawn:
            mov esi, eax
            mov eax, [0x00E552CC]
            mov eax, [eax]
            call dword ptr [detour4_call9]
            mov [secondaryActor], esi
            popad
            jmp code

        allow_doppel:
            mov byte ptr [CharSwitcher::external_spawn_requested], 0
            jmp retcode

        handler:
            popad
        code:
            mov ecx, [primaryActor]
        originalcode:
            mov [eax+0x24], ecx
            call dword ptr [detour4_call10]
        // jmp_ret:
			jmp dword ptr [CharSwitcher::jmp_ret4]

        retcode:
            pop esi
            ret
    }                   
}

// Initial 2nd char conditions
naked void detour5(void) {
    _asm {
            cmp byte ptr [CharSwitcher::mod_enabled], 0
			je originalcode

            push ecx
            mov ecx, [secondaryActor]
            cmp ecx, esi
            jne handler
            push esi
            push eax
            push ebp
            mov eax, esi
            mov ebp, [0x00E558B8]
            mov ebp, [ebp]
            mov dword ptr [eax+0x1509], 0 // input
            mov esi, [eax+0x1E8C]
            mov dword ptr [esi+0xD4], 1 // collision
        // Position
            fld dword ptr [ebp+0x60]
            fstp dword ptr [eax+0x30]
            fld dword ptr [ySpawn]
            fstp dword ptr [eax+0x34]
            fld dword ptr [ebp+0x68]
            fstp dword ptr [eax+0x38]
            mov dword ptr [eax+0x1550], 1
            mov dword ptr [esi+0x1C], 0
            xorps xmm0, xmm0
            movss [eax+0x1E1C], xmm0
            movss [eax+0xEC4], xmm0
            movss [eax+0xED0], xmm0
            movss [eax+0xED4], xmm0
            movss [eax+0xED8], xmm0
            pop ebp
            pop eax
            pop esi
            pop ecx
            jmp originalcode

        handler:
            pop ecx
        originalcode:
            pop edi
            pop esi
            pop ebx
            mov esp, ebp
        // jmp_ret:
			jmp dword ptr [CharSwitcher::jmp_ret5]
    }
}

// Suspend inactive actor
// a clone (sdk/Clones: a Doppelganger) moves as a player too: detour6 must not suspend it
static bool __stdcall clone_unit(uintptr_t unit) { return clones::owner_of(unit) != 0; }

naked void detour6(void) {
    _asm {
            cmp byte ptr [CharSwitcher::mod_enabled], 0
			je originalcode

            push ebp
            mov ebp, [0x00E558B8]
            mov ebp, [ebp]
            cmp [ebp+0x24], edi
            jne handler1
            mov ebp, [ebp+0x24]
            mov byte ptr [ebp+0x150C], 1
            pop ebp
        originalcode:
            call dword ptr [detour6_call1]
            jmp jmp_ret

        handler1:
            cmp [ebp+0xB0], edi
            jne handler2
            pop ebp
            jmp originalcode

        handler2:
            pop ebp
            pushad
            push edi
            call clone_unit
            test al, al
            popad
            jnz originalcode
        jmp_ret:
			jmp dword ptr [CharSwitcher::jmp_ret6]
    }
}

// Prevent crash when switching to Dante during Neros SS
naked void detour7(void) {
    _asm {

            cmp byte ptr [CharSwitcher::mod_enabled], 0
			je originalcode

            cmp byte ptr [esi+0xCDF8], 0
            jne originalcode

            xor eax,eax
            jmp jmp_ret

        originalcode:
            mov eax, [edx+0x00002444]
        jmp_ret:
			jmp dword ptr [CharSwitcher::jmp_ret7]
    }
}

// Swap HUD
naked void SwapHUD(void) {
    _asm {
            pushad
            mov eax, [primaryHUD]
            mov ecx, [secondaryHUD]
            test eax, eax
            je retcode
            test ecx, ecx
            je retcode
            mov ebp, [0x00E552CC]
            test ebp, ebp
            je retcode
            mov ebp, [ebp]
            test ebp, ebp
            je retcode
            mov ebp, [ebp+0x284]
            test ebp, ebp
            je retcode
            mov [ebp+0x18], ecx
            mov [primaryHUD], ecx
            mov [secondaryHUD], eax
        retcode:
            popad
            ret
    }
}

naked void SaveWrite(void) {
    _asm{
            push eax
            mov eax, [sArea] // sArea
            mov eax, [eax]
            mov eax, [eax+0x3834]
            cmp byte ptr [eax+0x28], 01
            pop eax
            je NeroSave
            jmp DanteSave
        DanteSave:
            pushad
            mov eax, [sSave]
            mov eax, [eax]
            mov edx, [static_mediator_ptr]
            mov edx, [edx]
            lea esi, [eax+0xD8]
            mov ecx, 0x40
            lea edi, [edx+0x368]
            repe movsd
            popad
            ret
        NeroSave:
            pushad
            mov eax, [sSave]
            mov eax, [eax]
            mov edx, [static_mediator_ptr]
            mov edx, [edx]
            lea esi, [eax+0x1D8]
            mov ecx, 0x3A
            lea edi, [edx+0x368]
            repe movsd
            popad
            ret
    }
}

naked void ResetCam(void) {
    _asm {
            pushad
            mov eax, [static_mediator_ptr]
            test eax, eax
            je retcode
            mov eax, [eax]
            test eax, eax
            je retcode
            mov eax, [eax+0xD0] // uCameraCtrl
            test eax, eax
            je retcode
            cmp byte ptr [eax+0x490], 0
            je retcode
            mov ecx, [eax+0x490] // cCameraPlayer
            test ecx, ecx
            je retcode
            mov byte ptr [ecx+0x60], 0
        retcode:
            popad
            ret
    }
}

naked void Switch(void) {
    _asm {
            pushad
            mov eax, [primaryActor]
            mov ecx, [secondaryActor]
            test eax, eax
            je switch_abort
            test ecx, ecx
            je switch_abort
            mov edx, [eax+0x1E8C]
            test edx, edx
            je switch_abort
            mov edx, [ecx+0x1E8C]
            test edx, edx
            je switch_abort
            mov ebp, [0x00E552C8]
            test ebp, ebp
            je switch_abort
            mov ebp, [ebp]
            test ebp, ebp
            je switch_abort
            mov edx, [ebp+0x3830]
            test edx, edx
            je switch_abort
            mov ebp, [ebp+0x3834]
            test ebp, ebp
            je switch_abort
            xor dword ptr [ebp+0x28], 1
            // To-be main actor
            mov ebp, [0x00E558B8]
            test ebp, ebp
            je switch_abort
            mov ebp, [ebp]
            test ebp, ebp
            je switch_abort
            mov ebp, [ebp+0x24]
            test ebp, ebp
            je switch_abort
            mov dword ptr [ecx+0x1509], 1 // input
            // Position, rotation
            fld dword ptr [ebp+0x1350] //X pos
            fstp dword ptr [ecx+0x30]
            fld dword ptr [ebp+0x1354] // Y pos
            fstp dword ptr [ecx+0x34]
            fld dword ptr [ebp+0x1358] // Z pos
            fstp dword ptr [ecx+0x38]
            fld dword ptr [ecx+0x30]
            fstp dword ptr [ecx+0x000014A0]
            fld dword ptr [ecx+0x34]
            fstp dword ptr [ecx+0x000014A4]
            fld dword ptr [ecx+0x38]
            fstp dword ptr [ecx+0x000014A8]
            fld dword ptr [ecx+0x30]
            fstp dword ptr [ecx+0x00002170]
            fld dword ptr [ecx+0x34]
            fstp dword ptr [ecx+0x00002174]
            fld dword ptr [ecx+0x38]
            fstp dword ptr [ecx+0x00002178]
            fld [eax+0x44] // facing direction
            fstp [ecx+0x44]
            fld [eax+0x4C]
            fstp [ecx+0x4C]
            fld [eax+0x1710]
            fstp [ecx+0x1710]
            // Collision
            mov byte ptr [ecx+0x150C], 0
            mov byte ptr [ecx+0x150D], 1
            mov edi, [eax+0x1E8C]
            mov esi, [ecx+0x1E8C]
            mov dword ptr [esi+0xD4], 0
            push dword ptr [edi+0x1C]
            pop dword ptr [esi+0x1C]
            // mov dword ptr [esi+0x1C], 1
            // Inertia, gravity
            xorps xmm0, xmm0
            movss [ecx+0xEC4], xmm0
            movss xmm0, [swapGrav]
            movss [ecx+0xED4], xmm0
            // fld [eax+0xED4]
            // fstp [ecx+0xED4]
            mov byte ptr [ecx+0x2A57], 00
            fld [eax+0x1E1C] // inertia
            fstp [ecx+0x1E1C]
            fld [eax+0x1E30] // X-axis inertia
            fstp [ecx+0x1E30]
            fld [eax+0x1E38] // Z-axis inertia
            fstp [ecx+0x1E38]
            fld [eax+0x1E50]
            fstp [ecx+0x1E50]
            fld [eax+0x1E54]
            fstp [ecx+0x1E54]
            fld [eax+0x1E58]
            fstp [ecx+0x1E58]
            fld [eax+0x1E60]
            fstp [ecx+0x1E60]
            fld [eax+0x1E64]
            fstp [ecx+0x1E64]
            fld [eax+0x16C0]
            fstp [ecx+0x16C0]
            fld [eax+0x170C]
            fstp [ecx+0x170C]
            //Lockon
            push dword ptr [eax+0x3080]
            pop dword ptr [ecx+0x3080]
            //Motion
            // mov dword ptr [ecx+0x1550], 1
            // mov dword ptr [ecx+0x2008], 1
            // mov dword ptr [ecx+0x1500], 1
            
            //Previous main actor
            mov [secondaryActor], eax
            mov dword ptr [eax+0x1509], 0 // input
            mov esi, [eax+0x1E8C]
            test esi, esi
            je switch_abort
            mov dword ptr [esi+0xD4], 1 // collision
            //Position
            mov ebp, [0x00E552C8]
            test ebp, ebp
            je switch_abort
            mov ebp, [ebp]
            test ebp, ebp
            je switch_abort
            mov ebp, [ebp+0x3830]
            test ebp, ebp
            je switch_abort
            // fld dword ptr [ebp+0x50]
            // fstp dword ptr [eax+0x30]
            movss xmm0, [eax+0x34]
            addss xmm0, [ySpawn]
            movss dword ptr [eax+0x34], xmm0
            // fld dword ptr [ebp+0x58]
            // fstp dword ptr [eax+0x38]
            mov dword ptr [eax+0x1550], 1
            mov dword ptr [esi+0x1C], 1
            // mov dword ptr [eax+0x1500], 0
            // mov dword ptr [eax+0x1504], 5
            // mov dword ptr [eax+0x1505], 0
            mov byte ptr [eax+0x150C], 0
            mov byte ptr [eax+0x150D], 0
            xorps xmm0, xmm0
            movss [eax+0x1E1C],xmm0
            movss [eax+0xEC4], xmm0
            movss [eax+0xED0], xmm0
            movss [eax+0xED4], xmm0
            movss [eax+0xED8], xmm0
            mov ebp, [0x00E558B8]
            test ebp, ebp
            je switch_abort
            mov ebp, [ebp] //
            test ebp, ebp
            je switch_abort
            mov [ebp+0x24], ecx
            mov [primaryActor], ecx
            call SwapHUD
            call ResetCam
        switch_abort:
            popad
            ret
    }
}

uint32_t CharSwitcher::current_character_role() {
    __try {
        auto* player = devil4_sdk::get_local_player();
        if (!player) {
            return CHARACTER_INVALID;
        }

        if (player->controllerID == 1) {
            return CHARACTER_NERO;
        }
        if (player->controllerID == 0) {
            return CHARACTER_DANTE;
        }
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
    }

    return CHARACTER_INVALID;
}

uintptr_t CharSwitcher::current_actor_address() {
    __try {
        return reinterpret_cast<uintptr_t>(devil4_sdk::get_local_player());
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return 0;
    }
}

uintptr_t CharSwitcher::primary_actor_address() {
    return primaryActor;
}

uintptr_t CharSwitcher::secondary_actor_address() {
    return secondaryActor;
}

uintptr_t CharSwitcher::inactive_actor_address() {
    const uintptr_t current_actor = current_actor_address();
    if (current_actor == primaryActor) {
        return secondaryActor;
    }
    if (current_actor == secondaryActor) {
        return primaryActor;
    }
    return 0;
}

bool actor_has_collision_manager(uintptr_t actor) {
    if (actor == 0) {
        return false;
    }

    __try {
        return *reinterpret_cast<uintptr_t*>(actor + 0x1E8C) != 0;
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool CharSwitcher::is_ready() {
    if (!mod_enabled || primaryActor == 0 || secondaryActor == 0) {
        return false;
    }

    const uintptr_t current_actor = current_actor_address();
    return current_actor != 0 && current_actor == primaryActor &&
        actor_has_collision_manager(primaryActor) &&
        actor_has_collision_manager(secondaryActor) &&
        current_character_role() != CHARACTER_INVALID;
}

bool CharSwitcher::is_switch_settled() {
    return is_ready() && macroSwitchTargetRole == CHARACTER_INVALID &&
        macroSwitchRequestTicks == 0 && macroSwitchSettleTicks == 0;
}

uint32_t CharSwitcher::requested_character_role() {
    return macroSwitchTargetRole;
}

bool CharSwitcher::request_macro_switch() {
    if (!mod_enabled) {
        return false;
    }

    macroSwitchTargetRole = CHARACTER_INVALID;
    macroSwitchRequestTicks = std::max(macroSwitchRequestTicks, MACRO_SWITCH_REQUEST_TICKS);
    return true;
}

bool CharSwitcher::request_switch_to_role(uint32_t character_role) {
    if (character_role != CHARACTER_NERO && character_role != CHARACTER_DANTE) {
        return false;
    }
    if (!is_ready()) {
        return false;
    }

    const uint32_t current_role = current_character_role();
    if (current_role == character_role) {
        macroSwitchTargetRole = CHARACTER_INVALID;
        macroSwitchRequestTicks = 0;
        return true;
    }
    if (current_role == CHARACTER_INVALID) {
        return false;
    }

    macroSwitchTargetRole = character_role;
    macroSwitchRequestTicks = std::max(macroSwitchRequestTicks, MACRO_SWITCH_REQUEST_TICKS);
    return true;
}

void CharSwitcher::clear_macro_switch_request() {
    macroSwitchRequestTicks = 0;
    macroSwitchTargetRole = CHARACTER_INVALID;
}

// Swap actor
naked void SwapActor_Controller(void) {
    _asm {
        // loop1:
            pushad
            mov ebp, [0x00E558B8]
            mov ebp, [ebp]
            mov ebp, [ebp+0x24]
            test ebp,ebp
            je loopend
            call SaveWrite
            cmp byte ptr [ebp+0xCDF8], 00
            je loop3
            mov ebp, [ebp+0xCDF8]
            mov edx, [ebp+0x22A8]
            cmp edx, 07 // DT hold
            je loopend
            cmp edx, 03
            je loopend
            jmp loop3

        loop3:
            mov ebx, [0x00E559C4]
            mov ebx, [ebx]
            mov ecx, [ebx+0x5E4] // inputs
            xor edx, edx
            mov dx, [desiredInput1]
            add dx, [desiredInput2]
            and ecx, edx
            cmp ecx, edx
            je loop2
            mov [prevInput], cx
            jmp loopend

        loop2:
            xor esi, esi
            mov si, [prevInput]
            xor esi, ecx
            test esi, esi
            je loopend
            mov [prevInput], dx
            call Switch
        loopend:
            popad
            ret
    }
}

naked void SwapActor_KB(void) {
    _asm {
        //Restrictions
            pushad
            mov ebp, [0x00E558B8]
            mov ebp, [ebp]
            mov ebp, [ebp+0x24]
            test ebp, ebp
            je loopend
            call SaveWrite
            cmp byte ptr [ebp+0xCDF8], 0
            je inputCheck
            mov ebp, [ebp+0xCDF8]
            mov edx, [ebp+0x22A8]
            cmp edx, 7 // DT hold
            je loopend
            cmp edx, 3
            je loopend
            jmp inputCheck
        inputCheck:
            push [kbInput]
            xor eax,eax
            call devil4_sdk::internal_kb_check
            test al,al
            jne keyboardInputPass
            cmp dword ptr [macroSwitchRequestTicks], 0
            je inputFail
            mov dword ptr [macroSwitchRequestTicks], 0
            call Switch
            jmp loopend
        keyboardInputPass:
            cmp byte ptr [kbInputPressed], 1
            je loopend
            mov byte ptr [kbInputPressed], 1
            call Switch
            jmp loopend
        inputFail:
            mov byte ptr [kbInputPressed], 0
        loopend:
            popad
            ret
    }
}

// Reload Dante Save
naked void detour8(void){
    _asm {
            cmp byte ptr [CharSwitcher::mod_enabled], 0
            je originalcode
            pushad
            mov eax, [sSave]
            mov eax, [eax]
            mov edx, [static_mediator_ptr]
            mov edx, [edx]
            lea esi, [eax+0xD8]
            mov ecx, 0x40
            lea edi, [edx+0x368]
            repe movsd
            popad
        originalcode:
            mov ecx, [esi+0x000000E8]
            jmp [CharSwitcher::jmp_ret8]
    }
}
//Nero's summoned sword carryover
naked void detour9(void){
    _asm {
            push eax
            mov eax, [static_mediator_ptr]
            mov eax, [eax]
            mov eax, [eax+0x24]
            mov [esi+0x18],eax
            pop eax
        // originalcode:
            mov ebx, [ebp+0x08]
            mov eax, [ebx+0x17E4]
            jmp [CharSwitcher::jmp_ret9]
    }
}

naked void detour10(void){
    _asm {
            fld dword ptr [SSwordRange]
            jmp [CharSwitcher::jmp_ret10]
    }
}

std::optional<std::string> CharSwitcher::on_initialize() {
    if (!install_hook_offset(0x007580, hook2, &detour2, &jmp_ret2, 9)) { // Arc file load mk4
        spdlog::error("Failed to init CharSwitcher2 mod\n");
        return "Failed to init CharSwitcher2 mod";
    }
    if (!install_hook_offset(0x00D90E, hook3, &detour3, &jmp_ret3, 5)) { // Get primary actor
        spdlog::error("Failed to init CharSwitcher3 mod\n");
        return "Failed to init CharSwitcher3 mod";
    }
    if (!install_hook_offset(0x3A91CC, hook4, &detour4, &jmp_ret4, 8)) { // Spawn Secondary Actor and HUD
        spdlog::error("Failed to init CharSwitcher4 mod\n");
        return "Failed to init CharSwitcher4 mod";
    }
    if (!install_hook_offset(0x3A7C12, hook5, &detour5, &jmp_ret5, 5)) { // Initial 2nd char conditions
        spdlog::error("Failed to init CharSwitcher5 mod\n");
        return "Failed to init CharSwitcher5 mod";
    }
    if (!install_hook_offset(0x3A853F, hook6, &detour6, &jmp_ret6, 5)) { // Suspend inactive actor
        spdlog::error("Failed to init CharSwitcher6 mod\n");
        return "Failed to init CharSwitcher6 mod";
    }
    if (!install_hook_offset(0x42F0A6, hook7, &detour7, &jmp_ret7, 6)) { // Prevent crash when switching to Dante during Neros SS
        spdlog::error("Failed to init CharSwitcher6 mod\n");
        return "Failed to init CharSwitcher6 mod";
    }
    if (!install_hook_offset(0x00DCE0, hook8, &detour8, &jmp_ret8, 6)) { // Reload Dante Save
        spdlog::error("Failed to init CharSwitcher7 mod\n");
        return "Failed to init CharSwitcher7 mod";
    }
    if (!install_hook_offset(0x42EB13, hook9, &detour9, &jmp_ret9, 9)) { // SSword carryover fix
        spdlog::error("Failed to init CharSwitcher8 mod\n");
        return "Failed to init CharSwitcher8 mod";
    }
    if (!install_hook_offset(0x42EB84, hook10, &detour10, &jmp_ret10, 6)) { // Increase SSword range
        spdlog::error("Failed to init CharSwitcher9 mod\n");
        return "Failed to init CharSwitcher9 mod";
    }
    return Mod::on_initialize();
}

void CharSwitcher::on_frame(fmilliseconds& dt) {
    (void)dt;
    if (blocked && (mod_enabled || patch1)) {
        mod_enabled = false;
        toggle(false);
    }
    if (mod_enabled) {
        if (macroSwitchTargetRole != CHARACTER_INVALID) {
            const uint32_t current_role = current_character_role();
            if (current_role == macroSwitchTargetRole) {
                macroSwitchTargetRole = CHARACTER_INVALID;
                macroSwitchRequestTicks = 0;
            } else if (current_role != CHARACTER_INVALID && macroSwitchRequestTicks == 0) {
                macroSwitchRequestTicks = MACRO_SWITCH_REQUEST_TICKS;
            }
        }

        SwapActor_Controller();
        SwapActor_KB();
    }

    const uint32_t observed_role = current_character_role();
    if (observed_role != CHARACTER_INVALID && observed_role != lastObservedCharacterRole) {
        lastObservedCharacterRole = observed_role;
        macroSwitchSettleTicks = MACRO_SWITCH_SETTLE_TICKS;
    } else if (macroSwitchSettleTicks > 0) {
        --macroSwitchSettleTicks;
    }

    if (macroSwitchTargetRole != CHARACTER_INVALID && observed_role == macroSwitchTargetRole) {
        macroSwitchTargetRole = CHARACTER_INVALID;
        macroSwitchRequestTicks = 0;
    }
    if (macroSwitchRequestTicks > 0) {
        --macroSwitchRequestTicks;
    }
}

void CharSwitcher::on_gui_frame(int display) {
    if (display == DISPLAY_SYSTEM_A) {
        ImGui::BeginGroup();

        ImGui::BeginDisabled(blocked);
        if (PendingCheckbox(_("Character Switcher"), mod_pending, mod_enabled)) {
            toggle(mod_enabled);
        }
        ImGui::EndDisabled();

        ImGui::SameLine();
        help_marker(blocked ? _("Off while Coop mode is on: both swap the game's player and would crash together")
                            : _("Enable before loading into a stage\n"
                                "On keyboard this is currently locked to F\n"
                                "This has a few unintentional side effects:\n"
                                "- Lock on is a little less accurate\n"
                                "- Style drains twice as fast\n"));
        if (mod_enabled || mod_pending) {
            ImGui::Indent(lineIndent);
            ImGui::PushItemWidth(sameLineItemWidth);
            if (ImGui::BeginCombo(_("Input 1"), utility::text_lookup((char*)devil4_sdk::getButtonInfo(desiredInput1).second))) {
                for (const auto& buttonPair : buttonPairs) {
                    bool is_selected = (desiredInput1 == buttonPair.first);
                    if (ImGui::Selectable(utility::text_lookup((char*)buttonPair.second), is_selected)) {
                        desiredInput1 = buttonPair.first;
                    }
                    if (is_selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            help_marker(_("Set a button combo to trigger the switch"));
            if (ImGui::BeginCombo(_("Input 2"), utility::text_lookup((char*)devil4_sdk::getButtonInfo(desiredInput2).second))) {
                for (const auto& buttonPair : buttonPairs) {
                    bool is_selected = (desiredInput2 == buttonPair.first);
                    if (ImGui::Selectable(utility::text_lookup((char*)buttonPair.second), is_selected)) {
                        desiredInput2 = buttonPair.first;
                    }
                    if (is_selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::PopItemWidth();
            ImGui::PushItemWidth(sameLineItemWidth);
            if (ImGui::Checkbox(_("Inertia carryover"), &inertia_enabled)) {
                toggle2(inertia_enabled);
            }
            ImGui::SameLine();
            help_marker(_("Enable inertia carryover on switching"));
            ImGui::PopItemWidth();
            ImGui::Unindent(lineIndent);
        }
        ImGui::EndGroup();
    }
}

void CharSwitcher::on_config_load(const utility::Config& cfg) {
    mod_pending = cfg.get<bool>("char_switcher").value_or(false);
    mod_enabled = mod_pending && !blocked;
    if (mod_enabled) toggle(mod_enabled);
    desiredInput1 = cfg.get<int16_t>("char_swap_input1").value_or(0x8000);
    desiredInput2 = cfg.get<int16_t>("char_swap_input2").value_or(0x1000);
}

void CharSwitcher::on_config_save(utility::Config& cfg) {
    if (mod_enabled || (mod_pending && !mod_enabled))
        cfg.set<bool>("char_switcher", true);
    cfg.set<int16_t>("char_swap_input1", desiredInput1);
    cfg.set<int16_t>("char_swap_input2", desiredInput2);
}
