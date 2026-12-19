#include "AerialDrive.hpp"
#include "BackForwardQuickDrive.hpp"
#include "../sdk/BossMoves.hpp"
#include "MoveTable.hpp"
#include "sdk/uPlayer.hpp"
#include "../sdk/Devil4.hpp"
#include "../sdk/MotionRegistry.hpp"
#include <cstdio>
#include <filesystem>

#include "Windows.h"
#undef WIN32_LEAN_AND_MEAN
#include <shellapi.h>
#define WIN32_LEAN_AND_MEAN

#if 1
bool AerialDrive::mod_enabled = false;

uintptr_t AerialDrive::jmp_ret1 = NULL;
uintptr_t AerialDrive::jmp_ret2 = NULL;
    float ADgrav = -0.5f; 
    float ADbounce = 8.0f; 
uintptr_t AerialDrive::jmp_ret3 = NULL;
uintptr_t AerialDrive::jmp_ret4 = NULL;
    constexpr uintptr_t detour4_jb_addr = 0x007D0BB1;
    constexpr uintptr_t detour4_jmp = 0x007D0A7B;
    float adTimer = 7.0f;
    float orgTimer = 18.0f;
uintptr_t AerialDrive::jmp_ret5 = NULL;
    float detour5_float1 = 20.0f;
    float detour5_float2 = 5.0f;
    float detour5_float3 = 0.98f;
    float detour5_float4 = 1000000.0f;
    constexpr uintptr_t detour5_call = 0x7AA410;
    constexpr uintptr_t detour5_jmp = 0x7D0BB1;
uintptr_t AerialDrive::jmp_ret6 = NULL;
    constexpr uintptr_t detour6_jmp = 0x007CE861;
uintptr_t AerialDrive::jmp_ret7 = NULL;
uintptr_t AerialDrive::jmp_ret8 = NULL;
    float ADRecoveryGrav = -1.0f;
    float AirDriveBufferF = 20.0f;
    float detour8_float1 = 52.0f;
    float detour8_float2 = 3.0f;
uintptr_t AerialDrive::jmp_ret9 = NULL;
    constexpr uintptr_t landing_cancel_call = 0x007AA6A0;

// The spin's motion (2026-12-15): its own LMT through the motion registry, registered only while the mod is on. The old
// download replaced the whole of Dante's bank 9 (nativePC\motion\pl006\pl006_10.lmt) to put the spin on block 0, which is
// stock Slash Dimension's motion 0x900: anyone with that file played the spin as Slash Dimension, mod on or off, and
// desynced online against a player without it. aerial_drive.lmt is that block alone (tracks and events unchanged).
constexpr const char* kLmtPath = "motion\\pl006\\aerial_drive";   // game path under nativePC, without .lmt
constexpr int kDriveMotion = 0x23B;            // the stock Drive's motion: the fallback when the spin isn't ready
constexpr uint32_t kCtnBank = 9, kCtnSlot = 0; // the .ctn script the spin played with as motion 0x900 (Slash Dimension's)
static motion_registry::Handle g_lmt_set = -1;

static bool lmt_file_exists() {
    return std::filesystem::exists(std::string(".\\nativePC\\") + kLmtPath + ".lmt");
}

static void register_lmt(bool enable) {
    if (enable && g_lmt_set < 0) {
        motion_registry::SetDesc desc;
        desc.owner = "AerialDrive";
        desc.body[motion_registry::DANTE] = kLmtPath;
        g_lmt_set = motion_registry::add(desc);
    } else if (!enable && g_lmt_set >= 0) {
        motion_registry::remove(g_lmt_set);
        g_lmt_set = -1;
    }
}

// The motion the air Drive plays (from the Drive's state function: the Dante's own tick). The spin's word, its .ctn
// borrowed for that request; the stock Drive motion while the registry hasn't placed the spin (or the file is missing).
static int __stdcall air_drive_motion(uintptr_t dante) {
    if (g_lmt_set >= 0 && motion_registry::ready(g_lmt_set, dante)) {
        const int word = motion_registry::word(g_lmt_set, dante, 0);
        if (word >= 0) {
            devil4_sdk::borrow_ctn((void*)dante, kCtnBank, kCtnSlot);
            return word;
        }
    }
    static bool reported = false;
    if (!reported) {
        reported = true;
        spdlog::warn("AerialDrive: the spin isn't ready ({}), playing the stock Drive motion",
                     g_lmt_set >= 0 ? motion_registry::describe(g_lmt_set, dante) : std::string("no set registered"));
    }
    return kDriveMotion;
}

// The old download's bank 9 (10 blocks, block 0 the 51-frame spin) still in the game folder.
static bool g_old_file = false;
static void look_for_old_file() {
    g_old_file = false;
    FILE* file = nullptr;
    if (fopen_s(&file, ".\\nativePC\\motion\\pl006\\pl006_10.lmt", "rb") != 0 || !file) {
        return;
    }
    uint8_t header[12] = {};
    uint32_t frames = 0;
    if (fread(header, 1, sizeof(header), file) == sizeof(header)) {
        const uint16_t blocks = *reinterpret_cast<uint16_t*>(header + 6);
        const uint32_t first_block = *reinterpret_cast<uint32_t*>(header + 8);
        if (blocks == 10 && first_block && fseek(file, (long)first_block + 8, SEEK_SET) == 0 &&
            fread(&frames, sizeof(frames), 1, file) == 1) {
            g_old_file = frames == 51;
        }
    }
    fclose(file);
}

// Drive started in the air: a byte on the Dante (uPlayer padding 0x1498, see sdk/uPlayer.hpp player_mod_bytes), so two
// Dantes (the player and the boss Dante) keep their own. Every hook below has the Dante in ebp; the projectile one
// (uPlayerDante vtable slot 0x2FC) in ecx.
void AerialDrive::toggle(bool enable) {
    kAtckDefTbl* DriveEntry = (kAtckDefTbl*)HookDanteKADTbl + MoveTable::extra_dante_moves + 4;
    kAtckDefTbl* BackForwardDriveEntry = (kAtckDefTbl*)HookDanteKADTbl + MoveTable::extra_dante_moves - MoveTable::backForwardQuickDrive;
    if (enable) {
        // install_patch_absolute(0x00C3FFA0, patch1, "\x03", 2);//Move class aerial lock
        install_patch_offset(0x3D0E32, patch2, "\x90\x90\x90\x90\x90\x90",6);//unlock aerial permission
        install_patch_offset(0x3D0B5D, patch3, "\x90\x90\x90\x90\x90\x90",6);//extendable ground qd
        DriveEntry->atckAs = 3; // air condition
        BackForwardDriveEntry->atckAs = 3;
        register_lmt(true);
    }
    else {
        // patch1.reset();
        patch2.reset();
        patch3.reset();
        DriveEntry->atckAs = 1; // air condition
        BackForwardDriveEntry->atckAs = 1;
        register_lmt(false);
    }
}
//Check
naked void detour1(void) {
    _asm {
            mov byte ptr [ebp+0x1498],0
            push eax
            mov eax,[ebp+0x1E8C]
            cmp byte ptr [eax+0x1C],0 //if not grounded
            pop eax
            jne handler
            mov byte ptr [ebp+0x1498],1
        originalcode:
            jmp [AerialDrive::jmp_ret1]
        handler:
            or [ebp+0x1550],ebx
            jmp originalcode
    }
}

//PoM skip
naked void detour2 (void) {
    _asm {
            cmp byte ptr [ebp+0x1498],1
            jne handler

            add dword ptr [ebp+0x1504],03 //skip wind-up PoM
            fld [ADbounce]
            fstp [ebp+0xEC4]
            fld [ADgrav]
            fstp [ebp+0xED4]
        originalcode:
            jmp [AerialDrive::jmp_ret2]
        handler:
            add dword ptr [ebp+0x1504], 02
            jmp originalcode
    }
}

//Motion
naked void detour3(void) {
    _asm {
            cmp byte ptr [ebp+0x1498],1
            jne handler

            sub esp, 4 // the pushed motion: the spin's registry word (air_drive_motion)
            pushad
            push ebp
            call air_drive_motion
            mov [esp+0x20], eax
            popad
        originalcode:
            jmp [AerialDrive::jmp_ret3]
        handler:
            push 0x23B
            jmp originalcode
    }
}
//Timer
naked void detour4(void) {
    _asm {
            cmp byte ptr [ebp+0x1498],1
            jne originalcode

            comiss xmm0,[adTimer]
            jb detour4_jb
            jmp detour4_jmp
        originalcode:
            comiss xmm0,[orgTimer]
            jmp [AerialDrive::jmp_ret4]
        detour4_jb:
            jmp detour4_jb_addr
    }
}
//Recovery
naked void detour5(void) {
    uintptr_t esp_addr;
    //char buffer[1000];
    _asm {
            cmp byte ptr [ebp+0x1498],1
            jne originalcode

            mov [esp_addr],esp

            fld dword ptr [detour5_float3]
            movss xmm1,[detour5_float4]
            sub esp,30
            mov [esp+0xC],ebx
            fld dword ptr [ebp+0xEC4]
            fstp dword ptr [esp+0x20]
            fstp dword ptr [esp+0x8]
            mov edi, 8
            fld dword ptr [esp+0x20]
            mov eax,ebp
            fstp dword ptr[esp+0x4]
            fld dword ptr [detour5_float1]
            fstp dword ptr [esp]
            call detour5_call
            mov esp,[esp_addr]
            jmp detour5_jmp
        originalcode:
            fld dword ptr [detour5_float2]
            jmp [AerialDrive::jmp_ret5]
    }
}
//Projectile
naked void detour6(void) {
    _asm {
            cmp byte ptr [ecx+0x1498],1
            jne handler

            mov eax,1
        originalcode:
            push edi
            jmp [AerialDrive::jmp_ret6]
        handler:
            mov eax,[esp+0x4]
            jmp originalcode
    }
}
//Cancel
naked void detour7(void) {
    _asm {
            cmp byte ptr [ebp+0x1498],1
            jne originalcode

            fld [ADRecoveryGrav]
            fstp [ebp+0xED4]

            mov byte ptr [ebp+0x30C4],2
            mov byte ptr [ebp+0x3174],2//movement abilities cancel
            mov byte ptr [ebp+0x30C4],2//melee cancel
            mov byte ptr [ebp+0x31CC],2//gun cancel
            mov byte ptr [ebp+0x3148],2//directional melee cancel
            mov byte ptr [ebp+0x30F0],2//can melee cancel, again
        originalcode:
            push ebp
            push 65
            mov ecx,ebx
            jmp [AerialDrive::jmp_ret7]
    }
}
//Buffer
naked void detour8(void) {
    //uintptr_t esp_addr;
    _asm {
            movss xmm0,[ecx+0x18]
            cmp byte ptr [ebp+0x1498],1
            jne originalcode

            comiss xmm0,[AirDriveBufferF]
            jb originalcode

            mov byte ptr [ebp+0x30C4],1
            mov byte ptr [ebp+0x3174],1//movement abilities cancel
            mov byte ptr [ebp+0x30C4],1//melee cancel
            mov byte ptr [ebp+0x31CC],1//gun cancel
            mov byte ptr [ebp+0x3148],1//directional melee cancel
            mov byte ptr [ebp+0x30F0],1//can melee cancel, again
        originalcode:
            jmp [AerialDrive::jmp_ret8]
    }
}
//Landing cancel, wew
naked void detour9(void) {
    _asm {
            cmp byte ptr [ebp+0x1498],1
            jne originalcode

            push eax
            mov eax,[ebp+0x1E8C]
            cmp byte ptr [eax+0x1C],1
            pop eax
            jne originalcode
            or byte ptr [ebp+0x1550],1
            mov [ebp+0x1564],0
            mov byte ptr [ebp+0x1498],0
            mov ecx,ebp
            call landing_cancel_call
            mov [ebp+0x1504],6
        originalcode:
            lea ecx,[ebp+0x00001D90]
            jmp [AerialDrive::jmp_ret9]
    }
}

// The boss Dante's Air Drive (sdk/BossMoves.hpp): a ranged poke while airborne. Quick Drive (id 0x19) hands off to Drive.
// Without BackForwardQuickDrive it is native row 4 (melee + style, Rebellion, Swordmaster); with it, that row is off and
// the back-forward row takes over (lock-on, back, forward, melee; any style).
static bool drive_native_row(uintptr_t, uintptr_t) { return !BackForwardQuickDrive::mod_enabled; }
static bool drive_back_forward_row(uintptr_t, uintptr_t) { return BackForwardQuickDrive::mod_enabled; }

static void register_boss_move() {
    using namespace boss_moves;
    Move m;
    m.name = "Air Drive";
    m.enabled = &AerialDrive::mod_enabled;
    m.sword = SWORD_REBELLION;
    m.style = STYLE_SWORDMASTER;
    m.cancel = CANCEL_MELEE;
    m.input(BTN_MELEE | BTN_STYLE, STICK_CENTRE, 1);
    m.atck_id = 0x19;
    m.min_run = 20.0f;
    m.where = WHERE_AIR;
    m.min_dist = 600.0f; m.max_dist = 2500.0f;
    m.min_rise = -400.0f; m.max_rise = 300.0f;
    m.stands_in = AIR_ATTACKS;
    m.chance = 0.3f; m.cooldown = 480.0f;
    m.check = &drive_native_row;
    add(m);

    Move b = m;
    b.name = "Air Drive (back-forward)";
    b.style = -1;
    b.cancel = CANCEL_COMMAND;
    b.num_inputs = 0;
    b.input(BTN_LOCK_ON, STICK_CENTRE, 2).input(BTN_LOCK_ON, STICK_AWAY, 3).input(BTN_LOCK_ON, STICK_TOWARD, 3)
     .input(BTN_LOCK_ON | BTN_MELEE, STICK_TOWARD, 1);
    b.check = &drive_back_forward_row;
    add(b);
}

std::optional<std::string> AerialDrive::on_initialize() {
    if (!install_hook_offset(0x3D0742, hook1, &detour1, &jmp_ret1, 6)) {
		spdlog::error("Failed to init AerialDrive mod\n");
		return "Failed to init AerialDrive mod";
	}
    if (!install_hook_offset(0x3D0779, hook2, &detour2, &jmp_ret2, 7)) {
		spdlog::error("Failed to init AerialDrive mod\n");
		return "Failed to init AerialDrive mod2";
	}
    if (!install_hook_offset(0x3D0A08, hook3, &detour3, &jmp_ret3, 5)) {
		spdlog::error("Failed to init AerialDrive mod\n");
		return "Failed to init AerialDrive mod3";
	}
    if (!install_hook_offset(0x3D0A6E, hook4, &detour4, &jmp_ret4, 7)) {
		spdlog::error("Failed to init AerialDrive mod\n");
		return "Failed to init AerialDrive mod4";
	}
    if (!install_hook_offset(0x3D0B9F, hook5, &detour5, &jmp_ret5, 6)) {
		spdlog::error("Failed to init AerialDrive mod\n");
		return "Failed to init AerialDrive mod5";
	}
    if (!install_hook_offset(0x3BC260, hook6, &detour6, &jmp_ret6, 5)) {
		spdlog::error("Failed to init AerialDrive mod\n");
		return "Failed to init AerialDrive mod6";
	}
    if (!install_hook_offset(0x3D0B4A, hook7, &detour7, &jmp_ret7, 5)) {
		spdlog::error("Failed to init AerialDrive mod\n");
		return "Failed to init AerialDrive mod7";
	}
    if (!install_hook_offset(0x3D0B32, hook8, &detour8, &jmp_ret8, 5)) {
		spdlog::error("Failed to init AerialDrive mod\n");
		return "Failed to init AerialDrive mod8";
	}
    if (!install_hook_offset(0x3D06FA, hook9, &detour9, &jmp_ret9, 6)) {
		spdlog::error("Failed to init AerialDrive mod\n");
		return "Failed to init AerialDrive mod9";
	}
    register_boss_move();
    return Mod::on_initialize();
}

void AerialDrive::on_gui_frame(int display) {
    if (display == DISPLAY_DANTE_A) {
        if (ImGui::Checkbox(_("Aerial Drive"), &mod_enabled)) {
            toggle(mod_enabled);
        }
        ImGui::SameLine();
        help_marker(_("Allow Dante to use Drive in the air\n"
                      "Its spin is nativePC\\motion\\pl006\\aerial_drive.lmt (Download Air Drive Files); without it the "
                      "air Drive plays the ground Drive's motion"));
        if (mod_enabled && !lmt_file_exists()) {
            ImGui::TextWrapped(_("aerial_drive.lmt is missing: the air Drive plays the ground Drive's motion."));
            if (ImGui::Button(_("Download Air Drive Files"))) {
                ShellExecuteA(NULL, "open", "https://github.com/muhopensores/dmc4_hook/releases", NULL, NULL, SW_SHOWNORMAL);
            }
        }
        if (g_old_file) {
            ImGui::TextWrapped(_("The old Air Drive file is in the game folder (nativePC\\motion\\pl006\\pl006_10.lmt): it "
                                 "turns Slash Dimension into the spin even with this off. Remove it; the mod no longer uses it."));
        }
    }
}

void AerialDrive::on_config_load(const utility::Config& cfg) {
	mod_enabled = cfg.get<bool>("aerial_drive").value_or(false);
	look_for_old_file();
	toggle(mod_enabled);   // also off: a session leaving the host's settings switches it back
};

void AerialDrive::on_config_save(utility::Config& cfg) {
	cfg.set<bool>("aerial_drive", mod_enabled);
};

#endif