#pragma once
// stage_select - a stage screen behind the Mission Menu's Bloody Palace row: a scrolling grid of pictures, Bloody Palace
// itself first, then the stages mods add, in either of two ways:
//   a manifest, nativePC\stage_select\<any name>.xml (no code needed):
//   <stages>
//     <stage room="960" name="Snow Base" picture="stage_select\snow_base"/>
//   </stages>
//     <stage room="970" files="970" name="My Map"/>
//   </stages>
//   With files= the room is made too (sdk/RoomClasses, as the game starts), so a map needs no plugin: files = the stage
//   number its files are under (nativePC\scr\st970\...). It runs the arena script: a fall into volume 1 of its .evh puts the
//   player back, enemy set 0 comes when there is an emset file (scr\st970\data\emset970.pla), and once it's beaten (or
//   at once without one) scr\st970\etc\st970_exit.pla is placed and volume 0 is the way out. <enter> / <frame> in the
//   <stage> hold event scripts of its own instead (Vibed/RE/event_script.md's text form; names[0] = the exit file).
//   a plugin, api->menus->stage (add_stage here), listed after the manifests' stages.
// room = any room number the game has (the stock rooms of Area Jump, or a room class a plugin registered: entries of
// rooms that don't exist right now are left out), picture = a texture (.tex, no extension; 16:9). Files in name order,
// read again each time the screen opens. Without any stage the row does what it always did.
//
// Flow: Bloody Palace decided -> this screen (d-pad / stick / mouse: the stage, LB / RB: Human .. Legendary Dark Knight, then
// Tourist: no enemies, the event scripts' ENEMY_SET does nothing until the Mission Menu is back)
// -> the game's character prompt (sdk/CharacterPrompt, every character) -> the mission starts in the stage's room
// (mission_menu::start_room). Cancel goes back a step. Arcade Mode's menu is left alone.
#include <cstdint>
#include <string>

namespace stage_select {

struct Stage {
    int room = -1;
    std::string name, picture;       // picture "" = a plain tile
};
void add_stage(const void* owner, const Stage& stage);   // a plugin's (the same room again replaces it); any thread
void remove_stages(const void* owner, int room = -1);    // one of its stages, or all of them

void add_manifest_rooms();           // the manifests' own rooms: before room_classes::create_all

bool install();                      // once (idempotent); false if the menu isn't the game's

// for the character prompt: it was decided with a character of this base (a stage was picked: its mission starts in its
// room)
void on_character_decided(uintptr_t menu, bool dante_based);

} // namespace stage_select
