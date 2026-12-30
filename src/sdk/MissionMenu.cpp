#include "MissionMenu.hpp"
#include "Devil4.hpp"
#include "DtiNodes.hpp"
#include "Menus.hpp"
#include "RoomClasses.hpp"
#include "aGame.hpp"
#include "sArea.hpp"
#include "sMediator.hpp"
#include "../mods/AreaJump.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace mission_menu {
namespace {

constexpr uintptr_t kVtable   = 0xBDFD88;           // uMissionMenu
constexpr uintptr_t kMainSlot = kVtable + 17 * 4;
constexpr uintptr_t kMain     = 0x778490;           // uMissionMenu::main (the slot's stock value)
constexpr uintptr_t kResultSlot = kVtable + 25 * 4, kResult = 0x778AC0;   // result: state 2, every frame
constexpr uintptr_t kDrawSlot = kVtable + 19 * 4, kDraw = 0x779A90;       // transMain(cDraw*)
constexpr uintptr_t kSave     = 0xE558C8;           // sSave*: +0x98 the menu's start cursor (the last played difficulty)
constexpr uintptr_t kResultSite = 0x778ADD;         // result, case 0: mov ecx, [ebp+40h] / cmp ecx, 0Eh (6 bytes)
constexpr uintptr_t kResultDefault = 0x7791AC;      // the switch's default: back to selecting
constexpr uint8_t kResultBytes[6] = {0x8B, 0x4D, 0x40, 0x83, 0xF9, 0x0E};
// aMissionTitle::move (vtable 0xB90F04 slot 7) step 2, after it dropped its last unit: before it creates the mission-start
// screen (uMissionStart 0x785D90, or uBloodyPalaceStart for mission 50). mov eax, [sMediator::mpInstance] (5 bytes).
constexpr uintptr_t kTitleSite = 0x4077A2;
constexpr uint8_t kTitleBytes[5] = {0xA1, 0xB8, 0x58, 0xE5, 0x00};
constexpr uintptr_t kTitleStart = 0x4078C9;         // step 3's "no screen" path: this->next area (vtable +0x2C), step + 1

// the row a plugin can take over: 12 My History (rows: 0-6 difficulties, 7 Bloody Palace, 8 Story Theater, 9 Total
// Ranking, 10 Gallery, 11 Library, 12 My History, 13 Options, 14 Save / Load; Vibed\RE\menus.md "uMissionMenu")
constexpr int kRow = kRowMyHistory;
constexpr int kNormalSprite = 7 + kRow, kLitSprite = 65 + kRow;   // its label images (normal / selected)
constexpr int kInfoX = 638, kInfoY = 475;            // the description box (the font entries' position)
// aMission's entry into its checkpoint room (0x406270, vtable +0x50, thiscall): the room class at mission +0x3C, the entry
// position at +0x40. A mission's start, Retry Mission and Mission Continue all end here (the start's is its first room).
// mov eax, [sArea::mpInstance] (5 bytes).
constexpr uintptr_t kEnterSite = 0x406270;
constexpr uint8_t kEnterBytes[5] = {0xA1, 0xC8, 0x52, 0xE5, 0x00};
constexpr int kBloodyPalaceMission = 80;             // its rooms have names of their own (aBmRoom%03d)
// the game over menu (vtable 0xBDA1F8): +0x40 the row, +0xC8 a byte a row (1 = can be picked), +0x1C its sprites. Rows: 0 Mission
// Continue, 1 Retry Mission, 2, 3 Save / Load, 4 Quit; row n's sprites are 6 + n, 11 + n (picked) and 16 + n, its text n
constexpr uintptr_t kGameOverMainSlot = 0xBDA1F8 + 6 * 4, kGameOverMain = 0x741070;

constexpr int kPrio = 100;                           // sMessage::printf priority: over the menu's layers

uintptr_t g_main_original = kMain, g_result_original = kResult, g_draw_original = kDraw;
Screen g_screen;                                     // set_screen
uintptr_t g_ret_result = 0;
uintptr_t g_ret_result_default = kResultDefault;
std::unique_ptr<FunctionHook> g_hook_result;
uintptr_t g_ret_title = kTitleSite + 5;
uintptr_t g_title_start = kTitleStart;
std::unique_ptr<FunctionHook> g_hook_title;
std::unique_ptr<FunctionHook> g_hook_enter;
uintptr_t g_enter_original = 0;
uintptr_t g_game_over_original = kGameOverMain;
volatile bool g_skip_start = false;                  // the menu went into a room: no mission-start screen
int g_stage_room = -1, g_stage_mission = -1;         // start_room's, until the Mission Menu is back: Retry Mission goes there again
std::atomic<int> g_room_request{-1};
std::atomic<uint64_t> g_last_seen{0};               // GetTickCount64 of the menu's last frame
std::mutex g_mutex;
bool g_installed = false;
std::shared_ptr<Row> g_row;                          // set_row (any thread); read on the game thread
volatile bool g_row_on = false;                      // read by the result detour

template <typename T> T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

std::shared_ptr<Row> row_now() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_row;
}

sprMap* sprite(uintptr_t menu, uint32_t i) {
    const uintptr_t rs = at<uintptr_t>(menu, 0x18), spr = at<uintptr_t>(menu, 0x1C);
    if (!rs || !spr || i >= at<uint32_t>(rs, 0x68)) return nullptr;
    return reinterpret_cast<sprMap*>(spr + 0x48 * i);
}

fontMap* font(uintptr_t menu, uint32_t i) {
    const uintptr_t rs = at<uintptr_t>(menu, 0x18), fnt = at<uintptr_t>(menu, 0x24);
    if (!rs || !fnt || i >= at<uint32_t>(rs, 0x6C)) return nullptr;
    return reinterpret_cast<fontMap*>(fnt + 0x30 * i);
}

// the menu is selecting: put it on a difficulty row, past the costume choice, with aGame's jump set
void start_into_room(uintptr_t menu, int room) {
    int& cursor = at<int>(menu, 0x40);
    int d = cursor;
    if (d < 0 || d > 6) {
        const uintptr_t save = *reinterpret_cast<const uintptr_t*>(kSave);
        d = save ? at<int>(save, 0x98) : 0;
        if (d < 0 || d > 6) d = 0;
    }
    if (!at<uint8_t>(menu, 0x9C + d)) d = 0;   // a locked difficulty: Human
    if (!AreaJump::jump_to_room_id(room)) {
        spdlog::warn("MissionMenu: no room {} to start in", room);
        return;
    }
    cursor = d;
    at<uint8_t>(menu, 0x14) = 2;   // decided (uListSelect::main's state 2)
    at<uint8_t>(menu, 0x15) = 0;
    at<uint8_t>(menu, 0x16) = 0;   // result step 0: the row's action
    at<uint8_t>(menu, 0x17) = 2;   // a difficulty row's last step: fade out, setDanteStyle, then isEnd
    g_skip_start = g_hook_title != nullptr;
    spdlog::info("MissionMenu: starting mission {} (difficulty row {}) in room {}", at<int>(menu, 0x70 + 4 * d), d, room);
}

// before uMissionMenu::main, every frame the menu runs (game thread)
uint32_t g_frames = 0;
std::vector<void (*)(uintptr_t)> g_after_main;

// 1 = the screen of ours ran: the menu's main doesn't
int __stdcall before_main(uintptr_t menu) {
    ++g_frames;
    g_last_seen = GetTickCount64();
    if (at<uint8_t>(menu, 0x14) != 1) return 0;   // selecting
    if (g_room_request.load() >= 0) {
        start_into_room(menu, g_room_request.exchange(-1));
        return 0;
    }
    g_skip_start = false;                         // back in the menu: a mission picked here gets its screen
    g_stage_room = -1;
    return g_screen.before_main && g_screen.before_main(menu) ? 1 : 0;
}

void __stdcall after_result(uintptr_t menu) {
    if (g_screen.result) g_screen.result(menu);
}

void __stdcall on_draw(uintptr_t menu, uintptr_t draw) {
    if (g_screen.draw) g_screen.draw(menu, draw);
}

// after it: the plugin's row in My History's place (its label images and preview picture hidden, ours drawn)
void __stdcall after_main(uintptr_t menu) {
    if (g_screen.after_main) g_screen.after_main(menu);
    for (auto listener : g_after_main) listener(menu);
    std::shared_ptr<Row> r = row_now();
    if (!r) return;
    sprMap* normal = sprite(menu, kNormalSprite);
    sprMap* lit = sprite(menu, kLitSprite);
    if (!normal || !lit) return;
    const bool on = at<int>(menu, 0x40) == kRow;
    const sprMap* shown = lit->isDisp ? lit : normal->isDisp ? normal : nullptr;
    const uint8_t alpha = shown ? shown->color.a : 0;
    const MtPoint pos = (shown ? shown : normal)->posHDTVOrg;
    const bool image = r->label_image >= 0;
    if (image) {   // frames of the menu's own sheet (mm_mm01.anm) in the label sprites
        normal->sprId = static_cast<uint16_t>(r->label_image);
        lit->sprId = static_cast<uint16_t>(r->label_image_selected >= 0 ? r->label_image_selected : r->label_image);
    } else {
        normal->isDisp = false;
        lit->isDisp = false;
    }
    if (on) {
        at<uint32_t>(menu, 0x120) = 0;   // no preview picture (My History's)
        if (fontMap* f = font(menu, kRow)) f->isDisp = false;   // nor its description
    }
    if (!alpha) return;
    const uint8_t v = on ? 0xFF : 0x9A;
    if (menus::load_menu_font()) {   // the menus' own font
        if (!image)
            menus::print(menus::kMenuFontSlot, pos.x + 8, pos.y - 16, 32, 32, MtColor{v, v, v, alpha}, kPrio, r->label.c_str());
        if (on && !r->description.empty())
            menus::print(menus::kMenuFontSlot, kInfoX, kInfoY, 26, 26, MtColor{0xFF, 0xFF, 0xFF, alpha}, kPrio,
                         r->description.c_str());
        return;
    }
    if (!image) menus::print(menus::kDebugFontSlot, pos.x, pos.y, 24, 30, MtColor{v, v, v, alpha}, kPrio, r->label.c_str());
}

// result: the row was decided (game thread); the switch's default then goes back to selecting
void __stdcall on_decide(uintptr_t menu) {
    (void)menu;
    std::shared_ptr<Row> r = row_now();
    if (r && r->decide) r->decide();
}

naked void main_thunk() {   // thiscall (ecx = the menu)
    __asm {
        pushad
        push ecx
        call before_main
        test eax, eax
        popad                     // leaves the flags
        jnz skipped
        push ecx                  // kept for after_main
        call dword ptr [g_main_original]
        pop ecx
        pushad
        push ecx
        call after_main
        popad
    skipped:
        ret
    }
}

naked void result_thunk() {   // thiscall (ecx = the menu)
    __asm {
        push ecx
        call dword ptr [g_result_original]
        pop ecx
        pushad
        push ecx
        call after_result
        popad
        ret
    }
}

naked void draw_thunk() {   // thiscall (ecx = the menu), cDraw* on the stack, retn 4
    __asm {
        pushad
        push dword ptr [esp + 0x24]
        push ecx
        call on_draw
        popad
        jmp dword ptr [g_draw_original]
    }
}

naked void detour_result() {   // ebp = the menu
    __asm {
        mov ecx, [ebp + 0x40]
        cmp ecx, 12               // kRow
        jne stock
        cmp byte ptr [g_row_on], 0
        je stock
        pushad
        push ebp
        call on_decide
        popad
        jmp dword ptr [g_ret_result_default]
    stock:
        cmp ecx, 0x0E
        jmp dword ptr [g_ret_result]   // ja default: the flags of this cmp
    }
}

// the mission title is about to make its mission-start screen: 1 = go on without it. Also for Retry Mission of a stage
// (the title comes up without the Mission Menu before it): into the stage's room again, not the mission's first one
int __stdcall skip_title() {
    const bool from_menu = g_skip_start;
    g_skip_start = false;
    if (from_menu) return 1;
    const sMediator* mediator = devil4_sdk::get_sMediator();
    if (g_stage_room < 0 || !mediator || mediator->missionID != g_stage_mission) return 0;
    spdlog::info("MissionMenu: mission {} again, in room {}", g_stage_mission, g_stage_room);
    return AreaJump::jump_to_room_id(g_stage_room) ? 1 : 0;
}

// the mission is about to enter its checkpoint room: with a jump waiting, that room at once (else the game loads the mission's
// first room, and only then ours); without one, in a stage, the stage's room again (its checkpoint is still the mission's own)
void __stdcall before_enter(uintptr_t mission) {
    sArea* area = devil4_sdk::get_sArea();
    const sMediator* mediator = devil4_sdk::get_sMediator();
    if (!area || !area->aGamePtr || !mediator || mediator->missionID == kBloodyPalaceMission) return;
    const bool jump = area->aGamePtr->init_jump != 0;
    const bool stage = g_stage_room >= 0 && mediator->missionID == g_stage_mission;
    if (!jump && !stage) return;
    const int room = jump ? area->aGamePtr->room_id : g_stage_room;
    char name[16];
    std::snprintf(name, sizeof name, "aRoom%03d", room);
    dti_nodes::Node* node = dti_nodes::find(name);
    if (!node) return;                                // the jump runs as it did, from the first room
    at<dti_nodes::Node*>(mission, 0x3C) = node;
    if (stage) at<int>(mission, 0x40) = 0;
    area->aGamePtr->init_jump = 0;
    spdlog::info("MissionMenu: into room {} at once", room);
}

naked void detour_enter() {   // thiscall (ecx = the mission)
    __asm {
        pushad
        push ecx
        call before_enter
        popad
        jmp dword ptr [g_enter_original]
    }
}

bool in_stage() {
    const sMediator* mediator = devil4_sdk::get_sMediator();
    return g_stage_room >= 0 && mediator && mediator->missionID == g_stage_mission;
}

// the game over menu's main, in a stage: no Mission Continue (a stage has no checkpoints; Retry Mission starts it over)
void __stdcall before_game_over(uintptr_t menu) {
    if (!in_stage()) return;
    at<uint8_t>(menu, 0xC8) = 0;
    if (at<int>(menu, 0x40) == 0) at<int>(menu, 0x40) = 1;
}

void __stdcall after_game_over(uintptr_t menu) {
    if (!in_stage()) return;
    for (uint32_t index : {6u, 11u, 16u}) if (sprMap* image = sprite(menu, index)) at<uint8_t>(reinterpret_cast<uintptr_t>(image), 4) = 0;
    if (fontMap* text = font(menu, 0)) at<uint8_t>(reinterpret_cast<uintptr_t>(text), 4) = 0;
}

naked void game_over_thunk() {   // thiscall (ecx = the menu)
    __asm {
        pushad
        push ecx
        call before_game_over
        popad
        push ecx
        call dword ptr [g_game_over_original]
        pop ecx
        pushad
        push ecx
        call after_game_over
        popad
        ret
    }
}

naked void detour_title() {   // ebp = aMissionTitle; ebx, esi, edi, ebp pushed by move
    __asm {
        pushad
        call skip_title
        test eax, eax
        popad                              // leaves the flags
        jnz skip
        mov eax, dword ptr ds:[0xE558B8]   // sMediator::mpInstance
        jmp dword ptr [g_ret_title]
    skip:
        jmp dword ptr [g_title_start]      // as if the screen had ended on Mission Start
    }
}

} // namespace

bool install() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_installed) return true;
    auto* slot = reinterpret_cast<uintptr_t*>(kMainSlot);
    if (*slot != kMain) {
        spdlog::error("MissionMenu: uMissionMenu::main's slot isn't the game's (0x{:X}); no menu-into-room", *slot);
        return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) return false;
    *slot = reinterpret_cast<uintptr_t>(&main_thunk);
    VirtualProtect(slot, sizeof *slot, old, &old);
    if (std::memcmp(reinterpret_cast<const void*>(kResultSite), kResultBytes, sizeof kResultBytes) == 0) {
        g_hook_result = std::make_unique<FunctionHook>(kResultSite, reinterpret_cast<uintptr_t>(&detour_result));
        if (g_hook_result->create()) g_ret_result = kResultSite + sizeof kResultBytes;
        else g_hook_result.reset();
    }
    if (!g_hook_result) spdlog::error("MissionMenu: couldn't hook the menu's result (0x{:X}); no rows of plugins", kResultSite);
    if (std::memcmp(reinterpret_cast<const void*>(kTitleSite), kTitleBytes, sizeof kTitleBytes) == 0) {
        g_hook_title = std::make_unique<FunctionHook>(kTitleSite, reinterpret_cast<uintptr_t>(&detour_title));
        if (!g_hook_title->create()) g_hook_title.reset();
    }
    if (!g_hook_title) spdlog::warn("MissionMenu: couldn't hook aMissionTitle (0x{:X}); rooms keep the mission-start screen", kTitleSite);
    if (std::memcmp(reinterpret_cast<const void*>(kEnterSite), kEnterBytes, sizeof kEnterBytes) == 0) {
        g_hook_enter = std::make_unique<FunctionHook>(kEnterSite, reinterpret_cast<uintptr_t>(&detour_enter));
        if (g_hook_enter->create()) g_enter_original = g_hook_enter->get_original();
        else g_hook_enter.reset();
    }
    if (!g_hook_enter) spdlog::warn("MissionMenu: couldn't hook aMission (0x{:X}); stages load after the mission's first room", kEnterSite);
    auto* game_over = reinterpret_cast<uintptr_t*>(kGameOverMainSlot);
    if (*game_over == kGameOverMain && VirtualProtect(game_over, sizeof *game_over, PAGE_READWRITE, &old)) {
        *game_over = reinterpret_cast<uintptr_t>(&game_over_thunk);
        VirtualProtect(game_over, sizeof *game_over, old, &old);
    } else {
        spdlog::warn("MissionMenu: the game over menu's main isn't the game's (0x{:X}); Mission Continue stays in stages", *game_over);
    }
    g_installed = true;
    return true;
}

bool set_screen(const Screen& screen) {
    if (!install()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto* result = reinterpret_cast<uintptr_t*>(kResultSlot);
    auto* draw = reinterpret_cast<uintptr_t*>(kDrawSlot);
    const auto our_result = reinterpret_cast<uintptr_t>(&result_thunk), our_draw = reinterpret_cast<uintptr_t>(&draw_thunk);
    if (*result != our_result) {
        if (*result != kResult || *draw != kDraw) {
            spdlog::error("MissionMenu: uMissionMenu::result / transMain aren't the game's (0x{:X}, 0x{:X}); no screens of ours", *result, *draw);
            return false;
        }
        DWORD old = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(kVtable), 44 * 4, PAGE_READWRITE, &old)) return false;
        *result = our_result;
        *draw = our_draw;
        VirtualProtect(reinterpret_cast<void*>(kVtable), 44 * 4, old, &old);
    }
    g_screen = screen;
    return true;
}

bool start_room(uintptr_t menu, int difficulty, int mission, int room) {
    if (difficulty < 0 || difficulty > 6 || !AreaJump::jump_to_room_id(room)) {
        spdlog::warn("MissionMenu: no room {} to start in", room);
        return false;
    }
    at<int>(menu, 0x40) = difficulty;
    at<int>(menu, 0x70 + 4 * difficulty) = mission;
    g_skip_start = g_hook_title != nullptr;
    g_stage_room = room;
    g_stage_mission = mission;
    spdlog::info("MissionMenu: starting mission {} (difficulty row {}) in room {}", mission, difficulty, room);
    return true;
}

uint32_t frames() { return g_frames; }
void add_after_main(void (*fn)(uintptr_t menu)) {
    if (fn) g_after_main.push_back(fn);
}

bool in_mission_menu() { return GetTickCount64() - g_last_seen.load() < 200; }

bool enter_room(int room) {
    if (!AreaJump::is_valid_room_id(room)) return false;
    if (room_classes::current()) return AreaJump::jump_to_room_id(room);
    if (!install() || !in_mission_menu()) return false;
    g_room_request = room;   // taken by the menu's next frame (before_main)
    return true;
}

bool set_row(const Row& row) {
    if (!install() || !g_hook_result) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_row = std::make_shared<Row>(row);
    g_row_on = true;
    return true;
}

void clear_row() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_row.reset();
    g_row_on = false;
}

} // namespace mission_menu
