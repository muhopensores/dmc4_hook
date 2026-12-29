#include "CharacterPrompt.hpp"
#include "CharacterSelect.hpp"
#include "CharacterFiles.hpp"
#include "Devil4.hpp"
#include "MissionMenu.hpp"
#include "Menus.hpp"
#include "PlayerTypes.hpp"
#include "StageSelect.hpp"
#include "../mods/ArcadeMode.hpp"
#include "../mods/CharacterSwap.hpp"
#include "../mods/NoAutomaticCharacters.hpp"
#include "../utility/FunctionHook.hpp"
#include "../utility/Patch.hpp"
#include <spdlog/spdlog.h>
#include <cstring>
#include <memory>
#include <vector>

#undef naked
#define naked __declspec(naked)

namespace character_prompt {
namespace {

constexpr uintptr_t kInputSite = 0x778E2B, kInputResume = 0x778E97;   // mov eax, 1010101h (5): the input block
constexpr uintptr_t kDecideSite = 0x778D36, kDecideResume = 0x778D3B; // mov eax, sArea::mpInstance (5)
constexpr uintptr_t kPortraitSite = 0x778EA9, kPortraitResume = 0x778EAF;   // mov eax, [ebp+8Ch] (6): the portrait switch
constexpr uintptr_t kPortraitDone = 0x77917C;   // the step's epilogue (pop edi / esi / ebx / ebp, add esp 8, retn)
constexpr uintptr_t kTextureDti = 0xEAD680;     // rTexture's DTI
constexpr uintptr_t kPortrait = 0x11C;          // uMissionMenu mpTex: the full-screen portrait (never released by the game)
constexpr uintptr_t kSAreaPointer = 0xE552C8;
constexpr uintptr_t kRowCases = 0x77955C;   // byte per row: 0 difficulty, 1 Bloody Palace, ... (result's switch)
constexpr uintptr_t kClearCount = 0x778ECB; // mov ecx, 7 (5): what CharacterSwap NOPs so the step clears every row
constexpr uintptr_t kGetCursor2 = 0x4BBD80; // ecx = the stick / button set, stdcall (menu, max, cur, enable*, 0)
constexpr uintptr_t kSave = 0xE558C8;       // sSave*: +0xD0 & 0x400 = the Super costumes unlocked
constexpr int kStockEntries = 8, kNeroFirst = 4, kBloodyPalaceRow = 7;
constexpr uintptr_t kState = 0x14, kStep = 0x17, kRow = 0x40, kPick = 0x8C, kMissions = 0x70;

template <typename T> T& at(uintptr_t base, uintptr_t offset) { return *reinterpret_cast<T*>(base + offset); }

std::unique_ptr<FunctionHook> g_input_hook, g_decide_hook, g_portrait_hook;
uintptr_t g_portrait_resume = kPortraitResume, g_portrait_done = kPortraitDone;
Patch::Ptr g_route_patch, g_clear_patch;
uintptr_t g_input_resume = kInputResume, g_decide_resume = kDecideResume;
uintptr_t g_input_original_after = kInputSite + 5;   // the stock block after the replaced instruction
uintptr_t g_sarea_pointer = kSAreaPointer;          // (inline asm reads variables, not constexprs)

uintptr_t g_menu = 0;          // the prompt shown (the menu), and the menu frame it last ran on
uint32_t g_last_frame = 0;
int g_cursor = 0;              // its entry: 0-7 the game's, 8 + n the n-th plugin character
void draw_label();
std::vector<int> g_extras;     // the plugin characters offered, in registry order

void list_extras() {
    g_extras.clear();
    for (int character = 0; character < player_types::count(); ++character)
        if (character != player_types::kNero && character != player_types::kDante) g_extras.push_back(character);
}

bool supers_unlocked() {
    const uintptr_t save = *reinterpret_cast<const uintptr_t*>(kSave);
    return save && (at<uint32_t>(save, 0xD0) & 0x400) != 0;
}

// the mission's own character on a difficulty row (aMission01-11, 19, 20 Nero; 12-18 Dante: Vibed\RE\
// character_assumptions.md A6)
bool dante_mission(uintptr_t menu) {
    const int row = at<int>(menu, kRow);
    const int mission = at<int>(menu, kMissions + 4 * row);
    return mission >= 12 && mission <= 18;
}

void enable_table(uintptr_t menu, uint8_t* table, int total) {
    for (int entry = 0; entry < total; ++entry) table[entry] = 1;
    const bool supers = supers_unlocked() && !NoAutomaticCharacters::mod_enabled2;
    const bool automatics = !NoAutomaticCharacters::mod_enabled && !NoAutomaticCharacters::mod_enabled2;
    for (int entry = 0; entry < kStockEntries; ++entry) {
        if (!supers && (entry & 2)) table[entry] = 0;
        if (!automatics && (entry & 1)) table[entry] = 0;
    }
    const int row = at<int>(menu, kRow);
    if (row != kBloodyPalaceRow && !CharacterSwap::mod_enabled) {   // a difficulty: its mission's character only
        const int other_first = dante_mission(menu) ? kNeroFirst : 0;
        for (int entry = other_first; entry < other_first + 4; ++entry) table[entry] = 0;
    }
}

int get_cursor2(uintptr_t menu, int input_set, int count, int current, uint8_t* table) {
    int result = current;
    const uintptr_t function = kGetCursor2;
    __asm {
        push 0
        push table
        push current
        push count
        push menu
        mov ecx, input_set
        call function
        mov result, eax
    }
    return result;
}

int first_enabled(const uint8_t* table, int total, int preferred) {
    if (preferred >= 0 && preferred < total && table[preferred]) return preferred;
    for (int entry = 0; entry < total; ++entry)
        if (table[entry]) return entry;
    return 0;
}

// the prompt opened this frame: start on the player's pick if it's offered, else on the game's start value (Bloody
// Palace's 4, CharacterSwap's Prefer Dante 0), on a difficulty its mission's character
int opening_entry(uintptr_t menu, const uint8_t* table, int total) {
    const int picked = character_select::player1_character();
    for (size_t index = 0; index < g_extras.size(); ++index)
        if (g_extras[index] == picked && table[kStockEntries + index]) return kStockEntries + (int)index;
    int start = at<int>(menu, kPick);
    if (at<int>(menu, kRow) != kBloodyPalaceRow && !CharacterSwap::mod_enabled) start = dante_mission(menu) ? 0 : kNeroFirst;
    return first_enabled(table, total, start);
}

extern "C" void __stdcall prompt_input(uintptr_t menu) {
    list_extras();
    const int total = kStockEntries + (int)g_extras.size();
    std::vector<uint8_t> table(total);
    enable_table(menu, table.data(), total);
    const uint32_t frame = mission_menu::frames();
    if (menu != g_menu || frame - g_last_frame > 1 || g_cursor >= total) g_cursor = opening_entry(menu, table.data(), total);
    g_menu = menu;
    g_last_frame = frame;
    int moved = get_cursor2(menu, 4, total, g_cursor, table.data());
    if (moved == g_cursor) moved = get_cursor2(menu, 2, total, g_cursor, table.data());
    g_cursor = moved;
    const int game_entry = moved < kStockEntries ? moved : 0;   // a plugin character: its base's plain entry (Dante)
    at<int>(menu, kPick) = game_entry;
    NoAutomaticCharacters::lastPickedCharacter = game_entry;   // CharacterSwap reads it at the mission's load
    draw_label();
}

// a plugin character's portrait (its character file's <menu portrait=>), loaded once and kept (the menu holds it while
// shown and never releases it; the base's portrait when the file names none or it doesn't load)
struct Portrait {
    int character;
    uintptr_t texture;
};
std::vector<Portrait> g_portraits;
uintptr_t portrait_for(int character) {
    for (const Portrait& known : g_portraits)
        if (known.character == character) return known.texture;
    character_files::Files files;
    uintptr_t texture = 0;
    if (character_files::load(player_types::name(character), player_types::base(character), files) &&
        !files.menu_portrait.empty()) {
        std::string path = files.menu_portrait;
        texture = (uintptr_t)devil4_sdk::get_stuff_from_files((MtDTI*)kTextureDti, path.data(), 1);
        if (!texture) spdlog::warn("CharacterPrompt: {}'s portrait {} didn't load", player_types::name(character), path);
    }
    g_portraits.push_back({character, texture});
    return texture;
}

// the portrait switch: a plugin character's entry with a portrait shows it (and skips the switch); 1 = done
extern "C" int __stdcall prompt_portrait(uintptr_t menu) {
    const int extra = g_cursor - kStockEntries;
    if (menu != g_menu || extra < 0 || extra >= (int)g_extras.size()) return 0;
    const uintptr_t texture = portrait_for(g_extras[extra]);
    if (!texture) return 0;
    at<uintptr_t>(menu, kPortrait) = texture;
    return 1;
}

extern "C" void __stdcall prompt_decide(uintptr_t menu) {
    const int extra = g_cursor - kStockEntries;
    const bool plugin_character = extra >= 0 && extra < (int)g_extras.size();
    if (plugin_character) character_select::set_player1(player_types::name(g_extras[extra]));
    else character_select::set_player1("");
    stage_select::on_character_decided(menu, plugin_character ? player_types::base(g_extras[extra]) == player_types::kDante
                                                              : g_cursor < kNeroFirst);
    g_menu = 0;
}

// ebp = the menu; ebx must stay 0 (the block's code after it pushes it as a zero)
naked void detour_input() {
    __asm {
        cmp byte ptr [ArcadeMode::mod_enabled], 1   // Arcade Mode's own menu: the stock block (as the original bytes)
        je stock
        pushad
        push ebp
        call prompt_input
        popad
        jmp dword ptr [g_input_resume]
    stock:
        mov eax, 0x01010101
        jmp dword ptr [g_input_original_after]
    }
}

// ebp = the menu; the replaced instruction is `mov eax, [ebp+8Ch]`
naked void detour_portrait() {
    __asm {
        cmp byte ptr [ArcadeMode::mod_enabled], 1
        je original
        pushad
        push ebp
        call prompt_portrait
        test eax, eax
        popad
        jz original
        jmp dword ptr [g_portrait_done]
    original:
        mov eax, [ebp+0x8C]
        jmp dword ptr [g_portrait_resume]
    }
}

naked void detour_decide() {
    __asm {
        cmp byte ptr [ArcadeMode::mod_enabled], 1
        je original
        pushad
        push ebp
        call prompt_decide
        popad
    original:
        mov eax, g_sarea_pointer
        mov eax, [eax]
        jmp dword ptr [g_decide_resume]
    }
}

// the character's name in the prompt's box, only for a plugin character without a portrait of its own (the user: no
// name over Vergil's portrait), from the prompt's own frame (the menu's main, slot 17, doesn't run while the prompt is
// up, so an after-main listener never saw it)
uintptr_t portrait_for(int character);
void draw_label() {
    const int extra = g_cursor - kStockEntries;
    if (extra < 0 || extra >= (int)g_extras.size() || portrait_for(g_extras[extra])) return;
    const char* name = player_types::name(g_extras[extra]);
    if (!name) return;
    // in the prompt's box, under its "Select character." / buttons lines; the label font as the key-config pages'
    // (the Vergil package and the practice mode ship it), else the menus' own font
    constexpr int kLabelX = 640, kLabelY = 548;
    const MtColor white{0xFF, 0xFF, 0xFF, 0xFF};
    if (menus::load_label_font("dmc4_hook\\label_font") || menus::load_label_font("practice\\label_font"))
        menus::print_label(kLabelX, kLabelY, white, 100, name);
    else if (menus::load_menu_font())
        menus::print(menus::kMenuFontSlot, kLabelX, kLabelY + 4, 32, 32, white, 100, name);
}

int g_installed = 0;

} // namespace

bool install() {
    if (g_installed) return g_installed > 0;
    g_installed = -1;
    if (!mission_menu::install()) return false;
    g_input_hook = std::make_unique<FunctionHook>(kInputSite, (void*)&detour_input);
    g_decide_hook = std::make_unique<FunctionHook>(kDecideSite, (void*)&detour_decide);
    g_portrait_hook = std::make_unique<FunctionHook>(kPortraitSite, (void*)&detour_portrait);
    if (!g_input_hook->create() || !g_decide_hook->create() || !g_portrait_hook->create()) {
        spdlog::error("CharacterPrompt: the Mission Menu's character prompt isn't the expected code");
        g_input_hook.reset();
        g_decide_hook.reset();
        g_portrait_hook.reset();
        return false;
    }
    g_route_patch = Patch::create(kRowCases, {1, 1, 1, 1, 1, 1, 1});   // difficulties through Bloody Palace's prompt
    g_clear_patch = Patch::create_nop(kClearCount, 5);
    g_installed = 1;
    return true;
}

} // namespace character_prompt
