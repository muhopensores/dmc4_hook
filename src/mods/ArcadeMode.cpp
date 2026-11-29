#include "ArcadeMode.hpp"

#include "sdk/uMissionMenu.hpp"
#include "sdk/uMissionStart.hpp"
#include "sdk/Devil4.hpp"
#include "sdk/sArea.hpp"
#include "sdk/aGame.hpp"

#include "mods/FastStart.hpp"

#include "utility/CommandLineArgs.hpp"
#include "AreaJump.hpp"

#include <algorithm>

#define ARCADE_BP_DIFF 7

bool ArcadeMode::mod_enabled            = false;
bool ArcadeMode::launched_via_cmd       = false;
bool ArcadeMode::user_modified_settings = false;

uMissionMenu ArcadeMode::g_our_mission_menu{};
static int g_bp_floor = 1;
static ArcadeMode* g_arcade = nullptr;
static bool g_hooks_in = false;
static bool g_launch_armed = false;
static bool g_launch_taken = false;     // this arm's start was taken by a Mission Menu
static uint32_t g_launches_taken = 0;
static bool g_hold_own = false;
static ArcadeMode::Launch g_launch;

void uMissionMenu_our_set_mission_num(int mission) {
    if ((mission < 1) || (mission > 20)) {
        spdlog::warn("[ArcadeMode]: set_mission_num mission id outside of range");
        return;
    }
    ArcadeMode::g_our_mission_menu.hum = mission; 
    ArcadeMode::g_our_mission_menu.idk = mission; 
    ArcadeMode::g_our_mission_menu.dvh = mission; 
    ArcadeMode::g_our_mission_menu.sos = mission; 
    ArcadeMode::g_our_mission_menu.dmd = mission; 
    ArcadeMode::g_our_mission_menu.ldk = mission; 
    ArcadeMode::g_our_mission_menu.hoh = mission; 
    ArcadeMode::g_our_mission_menu.hah = mission; 
}

bool __fastcall uMissionStart_check_start_flag_sub_89F4C0(uMissionMenu* mission_struct) {
    if (g_launch_armed) {
        if (mission_struct->vtable == 0xBDFD88) {
            mission_struct->cursor = g_launch.bp_floor > 0 ? ARCADE_BP_DIFF : g_launch.difficulty;
            const int m = std::clamp(g_launch.mission, 1, 20);
            mission_struct->hum = m;
            mission_struct->idk = m;
            mission_struct->dvh = m;
            mission_struct->sos = m;
            mission_struct->dmd = m;
            mission_struct->ldk = m;
            mission_struct->hoh = m;
            mission_struct->hah = m;
            mission_struct->character = g_launch.character;
            if (!g_launch_taken) {
                g_launch_taken = true;
                ++g_launches_taken;
                // What the menu's own decide writes for the character, which a start skips (uMissionMenu::result
                // 0x778D51 / 0x778F77): sSave +0xB7 the automatic mode (odd characters), +0xB8 the Super costume (2-3,
                // 6-7). Left alone, each machine kept its own last pick (Super Nero has a full Devil Trigger for good).
                if (const uintptr_t save = *(const uintptr_t*)0x00E558C8) {
                    *(uint8_t*)(save + 0xB7) = (uint8_t)(g_launch.character & 1);
                    *(uint8_t*)(save + 0xB8) = (uint8_t)((g_launch.character & 3) >= 2);
                }
            }
            return true;
        }
        if (mission_struct->vtable == 0xBE0AC8) {
            g_launch_armed = false;
            return true;
        }
    }
    if ((ArcadeMode::mod_enabled || ArcadeMode::launched_via_cmd) && !g_hold_own) {
        // uMissionMenu check
        if (mission_struct->vtable == 0xBDFD88) {
            mission_struct->cursor = ArcadeMode::g_our_mission_menu.cursor;

            mission_struct->hum = ArcadeMode::g_our_mission_menu.hum; // 0x0070
            mission_struct->idk = ArcadeMode::g_our_mission_menu.idk; // 0x006C
            mission_struct->dvh = ArcadeMode::g_our_mission_menu.dvh; // 0x0074
            mission_struct->sos = ArcadeMode::g_our_mission_menu.sos; // 0x0078
            mission_struct->dmd = ArcadeMode::g_our_mission_menu.dmd; // 0x007C
            mission_struct->ldk = ArcadeMode::g_our_mission_menu.ldk; // 0x0080
            mission_struct->hoh = ArcadeMode::g_our_mission_menu.hoh; // 0x0084
            mission_struct->hah = ArcadeMode::g_our_mission_menu.hah; // 0x0088

            mission_struct->character = ArcadeMode::g_our_mission_menu.character;

            return true;
        }
        // uMissionStart check
        if (mission_struct->vtable == 0xBE0AC8) {
            ArcadeMode::launched_via_cmd = false;
            return true;
        }
    }
    return mission_struct->flags == 4;
}

bool __fastcall uBloodyPalaceStart_check_start_sub_854050(uBloodyPalaceStart* bp) {
    if (g_launch_armed || ((ArcadeMode::mod_enabled || ArcadeMode::launched_via_cmd) && !g_hold_own)) {
        const int floor = g_launch_armed ? std::clamp(g_launch.bp_floor, 1, 101) : g_bp_floor;
        g_launch_armed = false;
        if (floor != 1) {
            auto* stage = AreaJump::bp_stage(floor);
            sArea* sap  = devil4_sdk::get_sArea();
            assert(sap);
            aGame* agp = sap->aGamePtr;
            assert(agp);
            agp->room_id  = stage->id;
            agp->bp_floor = floor;
            agp->init_jump = 1;
        }

        ArcadeMode::launched_via_cmd = false;
        return true;
    }

    return bp->flags == 2;
}

std::optional<std::string> install_hooks(ArcadeMode* arcade) {
    uintptr_t ass;
    if (!arcade->install_hook_absolute(0x89F4C0, arcade->hook_msel_mstart, uMissionStart_check_start_flag_sub_89F4C0, &ass, 5)) {
        return "failed to install uMissionStart hook";
    }
    if (!arcade->install_hook_absolute(0x854050, arcade->hook_bpstart, uBloodyPalaceStart_check_start_sub_854050, &ass, 5)) {
        return "failed to install uBloodyPalaceStart hook";
    }

    return std::nullopt;
}

static constexpr std::array<const char*, 8> arcade_char_names{
    //_("Dante"), // 0
    // __("Dante - Auto"), // 1
    // __("Super Dante"), // 2
    // __("Super Dante - Auto"), // 3
    // __("Nero"), // 4
    // __("Nero - Auto"), // 5
    // __("Super Nero"), // 6
    // __("Super Nero - Auto"), // 7
    __("Dante##0"), // 0
    __("Dante##1"), // 1
    __("Dante##2"), // 2
    __("Dante##3"), // 3
    __("Nero##4"),  // 4
    __("Nero##5"),  // 5
    __("Nero##6"),  // 6
    __("Nero##7"),  // 7
};

static constexpr std::array<const char*, 9> arcade_difficulty_names{
    __("Human##Arcade"),                 // 0
    __("Devil Hunter##Arcade"),          // 1
    __("Son Of Sparda##Arcade"),         // 2
    __("Dante Must Die##Arcade"),        // 3
    __("Legendary Dark Knight##Arcade"), // 4
    __("Heaven Or Hell (SOS)##Arcade"),  // 5
    __("Hell And Hell (SOS)##Arcade"),   // 6
    __("Bloody Palace##Arcade"),         // 7
    __("Story Theater##Arcade"),         // 8
    // "I assume 10 would be training but they removed it, just black screens",
};

void ArcadeMode::on_gui_frame(int display) {
    if (display == DISPLAY_SYSTEM_A) {
        ImGui::BeginGroup();
        ImGui::PushItemWidth(sameLineItemWidth);
        if (ImGui::Checkbox(_("Arcade"), &mod_enabled)) {
            user_modified_settings = true;

            if (mod_enabled) {
                auto res = install_hooks(this);
                if (res.has_value()) {
                    spdlog::error("error initializing arcade mode {}", res.value());
                }
            } else {
                hook_bpstart.reset();
                hook_msel_mstart.reset();
            }
        }
        ImGui::SameLine();
        help_marker(_("When opening the game or returning to the mission select screen, the game will load these settings.\n"
            "You can also start dmc4 with steam launch options, using something like\n"
            "-arcade -difficulty 3 -mission 12 (DMD, M12), or\n"
            "-arcade -character 6 -bp 4 (Nero, BP floor 4).\n"
            "If you do not use a Steam copy, you can use cmd or a bat file beginning with DevilMayCry4_DX9.exe.\n"
            "Using custom launch options will auto-tick \"Fast Game Load\" in the System tab"));

        if (mod_enabled) {
            ImGui::Indent(lineIndent);

            utility::ImGooListboxTranslated translated_names(arcade_char_names.data(), arcade_char_names.size());
            ImGui::PushItemWidth(sameLineItemWidth);
            if (ImGui::BeginCombo(_("Character##Arcade Mode Combo"), translated_names.data()[g_our_mission_menu.character])) {
                for (size_t i = 0; i < arcade_char_names.size(); i++) {
                    bool is_selected = (g_our_mission_menu.character == i);
                    if (ImGui::Selectable(translated_names.data()[i], is_selected)) {
                        g_our_mission_menu.character = i;
                        user_modified_settings = true;
                    }
                    if (is_selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }

            if (g_our_mission_menu.cursor == ARCADE_BP_DIFF) {
                if (ImGui::InputInt(_("Floor"), &g_bp_floor, 1, 10)) {
                    user_modified_settings = true;
                    if (g_bp_floor < 1) {
                        g_bp_floor = 1;
                    }\
                    if (g_bp_floor > 101) {
                        g_bp_floor = 101;
                    }
                }
            } else {
                if (ImGui::SliderInt(_("Mission"), (int*)&g_our_mission_menu.hum, 1, 20)) {
                    user_modified_settings = true;
                    uMissionMenu_our_set_mission_num(g_our_mission_menu.hum);
                }
            }

            utility::ImGooListboxTranslated translated_difficulties(arcade_difficulty_names.data(), arcade_difficulty_names.size());
            ImGui::PushItemWidth(sameLineItemWidth);
            if (ImGui::BeginCombo(_("Difficulty##Arcade Mode Combo"), translated_difficulties.data()[g_our_mission_menu.cursor])) {
                for (size_t i = 0; i < arcade_difficulty_names.size(); i++) {
                    bool is_selected = (g_our_mission_menu.cursor == i);
                    if (ImGui::Selectable(translated_difficulties.data()[i], is_selected)) {
                        g_our_mission_menu.cursor = i;
                        user_modified_settings    = true;
                    }
                    if (is_selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }

            ImGui::Unindent(lineIndent);
        }
        ImGui::PopItemWidth();
        ImGui::EndGroup();
    }
}

std::optional<std::string> ArcadeMode::on_initialize() {
    g_arcade = this;
    return Mod::on_initialize();
}

void ArcadeMode::hold_own_start(bool hold) {
    g_hold_own = hold;
}

bool ArcadeMode::arm_launch(const Launch& launch) {
    if (!g_hooks_in) {
        if (!g_arcade || install_hooks(g_arcade).has_value()) {
            return false;
        }
        g_hooks_in = true;
    }
    g_launch = launch;
    g_launch_armed = true;
    g_launch_taken = false;
    return true;
}

uint32_t ArcadeMode::launches_taken() {
    return g_launches_taken;
}


void ArcadeMode::on_config_load(const utility::Config& cfg) {
    mod_enabled                  = cfg.get<bool>("ArcadeMode").value_or(false);
    g_our_mission_menu.cursor    = cfg.get<int>("ArcadeMode.difficulty").value_or(7);
    g_our_mission_menu.character = cfg.get<int>("ArcadeMode.character").value_or(6);
    g_our_mission_menu.hum       = cfg.get<int>("ArcadeMode.mission").value_or(12);
    uMissionMenu_our_set_mission_num(g_our_mission_menu.hum);

    if (utility::check_argument("-arcade")) {
        FastStart::set_bools(true);

        launched_via_cmd  = true;
        // mod_enabled       = true;

        int arg_char = utility::get_argument("-character");
        if (arg_char > -1) {
            g_our_mission_menu.character = arg_char;
        }

        g_our_mission_menu.cursor = 3;
        int difficulty = utility::get_argument("-difficulty");
        if (difficulty > -1) {
            g_our_mission_menu.cursor = difficulty;
        }

        if (utility::check_argument("-bp")) {
            g_our_mission_menu.cursor = ARCADE_BP_DIFF;
            int floor = utility::get_argument("-bp");
            if (floor > 1) {
                g_bp_floor = floor;
            }
        }

        int mission = utility::get_argument("-mission");
        if (mission > 0) {
            uMissionMenu_our_set_mission_num(mission);
        }
    }

    if ((mod_enabled || launched_via_cmd) && !g_hooks_in) {
        auto res = install_hooks(this);
        if (res.has_value()) {
            spdlog::error("error initializing arcade mode {}", res.value());
        } else {
            g_hooks_in = true;
        }
    }
}

void ArcadeMode::on_config_save(utility::Config& cfg) {
    if (launched_via_cmd && !user_modified_settings) {
        return;
    }
    cfg.set<bool>("ArcadeMode", mod_enabled);
    cfg.set<int>("ArcadeMode.difficulty", g_our_mission_menu.cursor);
    cfg.set<int>("ArcadeMode.character", g_our_mission_menu.character);
    cfg.set<int>("ArcadeMode.mission", g_our_mission_menu.hum);
}
