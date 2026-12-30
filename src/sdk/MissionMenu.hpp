#pragma once

#include <functional>
#include <cstdint>
#include <string>

// From the Mission Menu into a room (DX9, read in IDA 2026-11-18; Vibed\RE\menus.md "uMissionMenu").
//   uMissionMenu ends when its state +0x14 is 4 (isEnd), and aMissionSelect then starts mission getOptionalValue
//   (+0x70 + 4 * row, the mission the menu holds for that difficulty) on difficulty getDecValue (the cursor; sub_408E80).
//   A difficulty row's decide path (result, step +0x17 = 2) fades out, saves the cursor (setDanteStyle) and reaches
//   state 4 by itself. So aGame's room_id / init_jump are set (AreaJump), the menu is put on a difficulty row at that
//   step, and the mission start takes the jump: the room loads instead of the mission's first room. Done in the menu's
//   own frame (a thunk on uMissionMenu::main, vtable 0xBDFD88 slot 17), while it's selecting.
//   By itself the jump is only taken once the mission's first room has loaded (two loading screens; Checked: Mission Menu ->
//   room 900 through Mission 20's first room). So the room is put in the mission's checkpoint, which its start enters
//   (0x406270, 2026-12-30); Retry Mission and Mission Continue enter it too, and in a stage they come back to the stage.
//   A stage's game over has no Mission Continue row.
//   The mission-start screen is skipped (2026-11-21): aMissionTitle::move's step 2 (0x4077A2) goes straight to its
//   "screen ended on Mission Start" path (0x4078C9) for a mission the menu started into a room (ArcadeMode ends the
//   screen at once instead).
namespace mission_menu {

bool install();             // the main thunk, once (idempotent); false if the vtable slot isn't the game's
bool in_mission_menu();     // the Mission Menu ran in the last ~0.2 s

// Into room `room`: from a room, AreaJump's jump; from the Mission Menu, the menu's difficulty (the selected row, or the
// last played one) and its mission, starting in that room. False when neither applies (title, loading, another screen)
// or the room doesn't exist. Any thread.
bool enter_room(int room);

// A row of a plugin's in My History's place (row 12; the menu's row tables hold 15 rows, so a row is taken over rather
// than added): after the menu's main, row 12's label images (sprites 19 / 77), its preview picture (+0x120) and its
// description (font entry 12) are hidden and the row's label / description drawn there in the menus' font; deciding the
// row (result 0x778ADD) runs `decide` on the game thread instead of opening My History, then the menu goes back to
// selecting. One row at a time (the last one set). Used by the practice mode plugin (api->menus->mission_row).
constexpr int kRowMyHistory = 12;
struct Row {
    std::string label;
    std::string description;
    std::function<void()> decide;
    int label_image = -1;            // a frame of the menu's sheet (mm_mm01.anm) for the label sprite instead of the text
    int label_image_selected = -1;   // and for its selected sprite (-1 = label_image)
};
bool set_row(const Row& row);   // false if the menu's code isn't the expected one
void clear_row();

// The menu's frames so far (counted before its main): code inside the menu's own frame (a hook in result) tells a
// screen that just opened from one it ran on the frame before.
uint32_t frames();
// Called after every frame of the menu's main (game thread), with the menu (uMissionMenu*): drawing over it.
void add_after_main(void (*fn)(uintptr_t menu));

// A screen of ours over the menu (one: sdk/StageSelect), all on the game thread: before_main while the menu is
// selecting (true = the menu's main doesn't run this frame), after_main when it did, result after each frame of the
// menu's result (a decided row, the character prompt), draw in its transMain with the cDraw.
struct Screen {
    bool (*before_main)(uintptr_t menu) = nullptr;
    void (*after_main)(uintptr_t menu) = nullptr;
    void (*result)(uintptr_t menu) = nullptr;
    void (*draw)(uintptr_t menu, uintptr_t draw) = nullptr;
};
bool set_screen(const Screen& screen);   // false if the menu's code isn't the expected one

// The menu's decided row becomes difficulty `difficulty` (0-6) with mission `mission`, which then starts in `room`
// without its mission-start screen, and again on Retry Mission. For the frame the character prompt is decided on (the menu fades out by itself).
bool start_room(uintptr_t menu, int difficulty, int mission, int room);

} // namespace mission_menu
