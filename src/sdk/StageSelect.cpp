#include "StageSelect.hpp"
#include "CharacterPrompt.hpp"
#include "Devil4.hpp"
#include "EventScript.hpp"
#include "LoadedFiles.hpp"
#include "Menus.hpp"
#include "MissionMenu.hpp"
#include "RoomClasses.hpp"
#include "aGame.hpp"
#include "sArea.hpp"
#include "TestSwitch.hpp"
#include "../utility/FunctionHook.hpp"
#include "../mods/ArcadeMode.hpp"
#include "../mods/AreaJump.hpp"
#include <pugixml.hpp>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace stage_select {
namespace {

// ---- the game's side (DX9; uMissionMenu: Vibed\RE\menus.md) ----

constexpr uintptr_t kSave = 0xE558C8;             // sSave*: +0x98 the last played difficulty
constexpr uintptr_t kMouse = 0xE559DC;            // sMouse*: +0x40 bit 0 the left button pressed this frame
constexpr uintptr_t kPad = 0xE559C4;              // sDevil4Pad*
constexpr uintptr_t kTextureDti = 0xEAD680;       // rTexture::DTI
constexpr uintptr_t kDrawTexture = 0x533980;      // eax = uDevilCock, ecx = rTexture; cDraw, colour, prio, 1, pos, size, uv0, uv1, material; retn 38h
constexpr uintptr_t kDefaultMaterial = 0xEADE40;  // sPrim::Material, the 2D draws' own (8 bytes, set up at start: zeros draw black)
constexpr uintptr_t kDrawRect = 0x533020;         // eax = uDevilCock, ecx = cDraw; colour, prio, 1, pos, size (ints); retn 1Ch
constexpr uintptr_t kDevilCockTransMain = 0x532F80;   // uDevilCock::transMain(cDraw*), thiscall
constexpr uintptr_t kGetCursor2 = 0x4BBD80;       // ecx = the input set; menu, max, cur, enable*, mouse table; retn 14h
constexpr uintptr_t kMouseIn = 0x860100;          // stdcall (w, h, x, y): the pointer is in this rectangle (1280 x 720)
constexpr uintptr_t kMouseMoved = 0x534770;       // al
constexpr int kCursorVertical = 0, kCursorHorizontal = 1, kCursorShoulders = 2;   // getCursor2's input sets
constexpr uintptr_t kState = 0x14, kStep = 0x15, kResultStep = 0x16, kPromptStep = 0x17, kRow = 0x40, kEnabled = 0x9C,
                    kGuide = 0xAC, kPromptButtons = 0xE4, kBloodyPalacePicture = 0x170 + 4 * 7;
constexpr int kBloodyPalaceRow = 7;
constexpr int kDescriptionFrame = 0, kSpearhead = 1;   // the layout's sprites: the description's frame, the title's ornament
constexpr uint32_t kSpriteCount = 101;
constexpr int kDanteMission = 18, kNeroMission = 20;   // whose missions these are: the character the game loads

// aRoom::changing (0x40BB10): the new room's class looked up by its name, "aRoom%03d": call MtDTI::from (eax = the areas'
// root, edi = the name), 5 bytes. No class = the change just ends. The pause menu's Quit Mission goes to the same area.
constexpr uintptr_t kFindRoom = 0x40BDAF, kDtiFrom = 0x8B6A60, kMissionSelectDti = 0xE55E48;
constexpr uint8_t kFindRoomBytes[5] = {0xE8, 0xAC, 0xAC, 0x4A, 0x00};

// The event scripts' interpreter (0x44A910, ebx = the cEventScript): ENEMY_SET's entry in its table of instructions, the
// code it names, and where an instruction ends with "go on".
constexpr uintptr_t kEnemySetEntry = 0x44DCD0 + 4 * 0x04, kEnemySetCode = 0x44AA7F, kInstructionDone = 0x44AA24;

constexpr int kDifficulties = 5, kTourist = kDifficulties, kChoices = kDifficulties + 1;
constexpr int kTouristDifficulty = 1;   // the game's own difficulty then: Devil Hunter
const char* const kDifficultyNames[kChoices] = {"Human", "Devil Hunter", "Son of Sparda", "Dante Must Die", "Legendary Dark Knight",
                                                "Tourist (No Enemies)"};

// ---- the screen (1280 x 720) ----

constexpr int kColumns = 3, kVisibleRows = 2;
constexpr int kTileWidth = 288, kTileHeight = 162, kGapX = 40, kGapY = 48, kLeft = 168, kTop = 123;
constexpr int kStepX = kTileWidth + kGapX, kStepY = kTileHeight + kGapY;
constexpr int kDifficultyX = 640, kDifficultyY = 566, kGuideShift = -198;
constexpr int kPickedX = kLeft + 30, kPickedY = 150;   // the picked stage beside the character prompt, clear of the portraits
constexpr int kTextPriority = 100;
constexpr float kFadeStep = 1.0f / 8.0f, kScrollEase = 0.3f;

enum class Phase { Closed, Open, PromptPalace, PromptStage, Starting };

std::vector<Stage> g_stages;   // what the open screen shows; room -1 = Bloody Palace itself

struct PluginStage {
    const void* owner;
    Stage stage;
};
std::mutex g_plugin_mutex;
std::vector<PluginStage> g_plugin_stages;
Phase g_phase = Phase::Closed;
int g_cursor = 0, g_difficulty = 0, g_top = 0;
float g_scroll = 0.0f;      // the row at the window's top, easing toward g_top
float g_shown = 0.0f;       // the screen's fade in, 0-1
bool g_hidden = false;      // the menu's own sprites are put away
bool g_sprite_shown[kSpriteCount];
bool g_tourist = false;     // the stage started in tourist mode: scripts bring no enemies, until the Mission Menu is back
bool g_returning = false;   // a stage's exit was taken: the Mission Menu opens on this screen
bool g_installed = false;

struct Picture {
    std::string path;
    uintptr_t texture;
};
std::vector<Picture> g_pictures;   // loaded once, kept (0 = it didn't load)

template <typename T> T& at(uintptr_t base, uintptr_t offset) { return *reinterpret_cast<T*>(base + offset); }

uint32_t sprite_count(uintptr_t layout) {
    const uintptr_t resource = at<uintptr_t>(layout, 0x18);
    return resource && at<uintptr_t>(layout, 0x1C) ? at<uint32_t>(resource, 0x68) : 0;
}
sprMap& sprite(uintptr_t layout, uint32_t index) { return at<sprMap*>(layout, 0x1C)[index]; }

// one of the menu's own virtual calls without arguments, by its slot's offset
bool menu_call(uintptr_t menu, uintptr_t slot) {
    using Call = bool(__thiscall*)(uintptr_t);
    return at<Call>(at<uintptr_t>(menu, 0), slot)(menu);
}
constexpr uintptr_t kDecideSound = 0x78, kIsCancel = 0x7C, kCancelSound = 0x80, kIsDecideMouse = 0x94;

// moves `current` with one of the game's input sets (its repeat, its cursor sound), wrapping
int move_cursor(uintptr_t menu, int input_set, int count, int current, uint8_t* enabled) {
    int result = current;
    const uintptr_t function = kGetCursor2;
    __asm {
        push 0
        push enabled
        push current
        push count
        push menu
        mov ecx, input_set
        call function
        mov result, eax
    }
    return result;
}

bool mouse_in(int x, int y, int width, int height) {
    using Fn = bool(__stdcall*)(int, int, int, int);
    return at<uintptr_t>(kMouse, 0) && reinterpret_cast<Fn>(kMouseIn)(width, height, x, y);
}
bool mouse_moved() {
    using Fn = bool(__cdecl*)();
    return at<uintptr_t>(kMouse, 0) && reinterpret_cast<Fn>(kMouseMoved)();
}
bool mouse_clicked() {
    const uintptr_t mouse = at<uintptr_t>(kMouse, 0);
    return mouse && (at<uint8_t>(mouse, 0x40) & 1);
}
bool pad_decide() {
    const uintptr_t pad = at<uintptr_t>(kPad, 0);
    return pad && (at<uint32_t>(pad, 0x5E8) & at<uint32_t>(pad, 0x5B4)) != 0;
}

uint32_t colour(int red, int green, int blue, float alpha) {   // as the game's 2D draws take it
    const uint32_t a = static_cast<uint32_t>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f + 0.5f);
    return a << 24 | red << 16 | green << 8 | blue;
}

void draw_texture(uintptr_t menu, uintptr_t draw, uintptr_t texture, uint32_t tint, int priority, float x, float y, float width, float height) {
    const uintptr_t function = kDrawTexture;
    const float one = 1.0f;
    const uint32_t material = at<uint32_t>(kDefaultMaterial, 0), material_attributes = at<uint32_t>(kDefaultMaterial, 4);
    __asm {
        push material_attributes
        push material
        push one
        push one
        push 0
        push 0
        push height
        push width
        push y
        push x
        push 1
        push priority
        push tint
        push draw
        mov ecx, texture
        mov eax, menu
        call function
    }
}

void draw_rect(uintptr_t menu, uintptr_t draw, uint32_t tint, int priority, int x, int y, int width, int height) {
    const uintptr_t function = kDrawRect;
    __asm {
        push height
        push width
        push y
        push x
        push 1
        push priority
        push tint
        mov ecx, draw
        mov eax, menu
        call function
    }
}

// ---- the list ----

uintptr_t picture_of(uintptr_t menu, const Stage& stage) {
    if (stage.room < 0) return at<uintptr_t>(menu, kBloodyPalacePicture);
    if (stage.picture.empty()) return 0;
    for (const Picture& known : g_pictures)
        if (known.path == stage.picture) return known.texture;
    std::string path = stage.picture;
    const uintptr_t texture = reinterpret_cast<uintptr_t>(devil4_sdk::get_stuff_from_files(reinterpret_cast<MtDTI*>(kTextureDti), path.data(), 1));
    if (!texture) spdlog::warn("StageSelect: {}'s picture {} didn't load", stage.name, stage.picture);
    g_pictures.push_back({stage.picture, texture});
    return texture;
}

// one entry per room, the first one found; a room nobody registered (its plugin isn't loaded) isn't shown
void list_stage(const Stage& stage, const char* source) {
    for (const Stage& listed : g_stages)
        if (listed.room == stage.room) return;
    if (AreaJump::is_valid_room_id(stage.room)) g_stages.push_back(stage);
    else spdlog::info("StageSelect: {}: {} left out, there is no room {}", source, stage.name, stage.room);
}

// the manifests in name order: `each`(file name, document)
template <typename Each> void read_manifests(const Each& each) {
    namespace fs = std::filesystem;
    std::error_code error;
    std::vector<fs::path> files;
    for (const fs::directory_entry& entry : fs::directory_iterator("nativePC\\stage_select", error))
        if (_stricmp(entry.path().extension().string().c_str(), ".xml") == 0) files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    for (const fs::path& file : files) {
        pugi::xml_document document;
        const pugi::xml_parse_result read = document.load_file(file.c_str());
        const std::string name = file.filename().string();
        if (!read) {
            spdlog::warn("StageSelect: {}: {} (offset {})", name, read.description(), static_cast<long long>(read.offset));
            continue;
        }
        loaded_files::note("nativePC\\stage_select\\" + name);
        each(name, document);
    }
}

void read_stages() {
    g_stages.clear();
    g_stages.push_back({-1, "Bloody Palace", ""});
    read_manifests([](const std::string& name, const pugi::xml_document& document) {
        for (const pugi::xml_node node : document.child("stages").children("stage")) {
            Stage stage{node.attribute("room").as_int(-1), node.attribute("name").as_string(), node.attribute("picture").as_string()};
            if (stage.room < 0 || stage.name.empty()) {
                spdlog::warn("StageSelect: {}: a <stage> needs room= and name=", name);
                continue;
            }
            list_stage(stage, name.c_str());
        }
    });
    std::lock_guard<std::mutex> lock(g_plugin_mutex);
    for (const PluginStage& added : g_plugin_stages) list_stage(added.stage, "a plugin");
}

// The event scripts of a manifest's room, from the files the map has. Volume 1 of its .evh = a fall into the void: fade, back
// to where he last landed. Volume 0 = the way out, open once the enemies are beaten; he has to be off the spot first, which
// is where he came in.
constexpr char kRoomEnterScript[] = "ROOM_FLAG 0 1\nROOM_FLAG 0 2\nROOM_FLAG 0 3\nEND";
constexpr char kVoidScript[] =
    "IF CK_PL_EXIST\n"
    "  AND_IF CK_PL_IN_BOX 1\n"
    "  EVENT_ONLY 1\n"
    "  FADE 4\n"
    "  WAIT_FADE\n"
    "  PLACE_PLAYER -2\n"
    "  ROOM_FLAG 0 3\n"
    "  EVENT_ONLY 0\n"
    "  FADE 2\n"
    "END_IF\n";
constexpr char kEnemiesScript[] =
    "NIF CK_ROOM_FLAG 1\n"
    "  ROOM_FLAG 1 1\n"
    "  ENEMY_SET 0\n"
    "END_IF\n";
constexpr char kExitScript[] =
    "NIF CK_ROOM_FLAG 2\n"
    "  IF CK_EMPTY_EM 0\n"
    "    WAIT 60\n"
    "    WAIT_TICK\n"
    "    PLACEMENT 0 0\n"
    "    ROOM_FLAG 1 2\n"
    "  END_IF\n"
    "ELSE\n"
    "  IF CK_ROOM_FLAG 3\n"
    "    IF CK_WARP 0\n"
    "      PLAYER_CONTROL 1\n"
    "      LEAVE_STAGE\n"
    "    END_IF\n"
    "  ELSE\n"
    "    NIF CK_PL_IN_BOX 0\n"
    "      ROOM_FLAG 1 3\n"
    "    END_IF\n"
    "  END_IF\n"
    "END_IF\n";

void add_manifest_room(const std::string& manifest, const pugi::xml_node node) {
    room_classes::ClassDesc room;
    room.owner = manifest;
    room.room = node.attribute("room").as_int(-1);
    room.stage = node.attribute("files").as_int(-1);
    char stage[16];
    std::snprintf(stage, sizeof stage, "st%03d", room.stage);
    const std::string folder = std::string("scr\\") + stage + "\\", exit = folder + "etc\\" + stage + "_exit";
    const auto there = [](const std::string& file) {
        std::error_code error;
        return std::filesystem::exists("nativePC\\" + file, error);
    };
    room.script_text = node.child("enter").text().as_string(kRoomEnterScript);
    const bool volumes = there(folder + "etc\\" + stage + ".evh");
    std::string script = volumes ? kVoidScript : "";
    if (there(folder + "data\\emset" + (stage + 2) + ".pla")) script += kEnemiesScript;
    if (volumes && there(exit + ".pla")) {
        script += kExitScript;
        room.names = {exit};
    }
    room.after_script_text = node.child("frame").text().as_string((script + "END").c_str());
    std::string why;
    if (room_classes::add(room, &why)) spdlog::info("StageSelect: {}: room {} made for the files of stage {}", manifest, room.room, room.stage);
    else spdlog::warn("StageSelect: {}: room {} can't be made: {}", manifest, room.room, why);
}

int stage_count() { return static_cast<int>(g_stages.size()); }
int row_count() { return (stage_count() + kColumns - 1) / kColumns; }
bool difficulty_shown() { return g_cursor < stage_count() && g_stages[g_cursor].room >= 0; }   // the game's own Bloody Palace has one

// ---- the menu's own sprites ----

void hide_menu(uintptr_t menu) {
    const uint32_t count = std::min(sprite_count(menu), kSpriteCount);
    if (!g_hidden)
        for (uint32_t index = 0; index < count; ++index) g_sprite_shown[index] = sprite(menu, index).isDisp;
    g_hidden = true;
    for (uint32_t index = 0; index < count; ++index) sprite(menu, index).isDisp = index == kSpearhead;
    fontMap* texts = at<fontMap*>(menu, 0x24);           // the rows' descriptions (the menu shows its row's again by itself)
    const uint32_t rows = texts ? std::min<uint32_t>(at<uint32_t>(at<uintptr_t>(menu, 0x18), 0x6C), kBloodyPalaceRow + 1) : 0;
    for (uint32_t row = 0; row < rows; ++row) texts[row].isDisp = false;
    at<uintptr_t>(menu, 0x120) = 0;                      // and its picture
    const uintptr_t guide = menu + kGuide;               // A Confirm / B Exit, under the grid's middle
    for (uint32_t index = 0; index < sprite_count(guide); ++index)
        sprite(guide, index).posHDTV.x = sprite(guide, index).posHDTVOrg.x + kGuideShift;
}

void put_guide_back(uintptr_t menu) {
    const uintptr_t guide = menu + kGuide;
    for (uint32_t index = 0; index < sprite_count(guide); ++index) sprite(guide, index).posHDTV = sprite(guide, index).posHDTVOrg;
}

void restore_menu(uintptr_t menu) {
    put_guide_back(menu);
    if (!g_hidden) return;
    g_hidden = false;
    const uint32_t count = std::min(sprite_count(menu), kSpriteCount);
    for (uint32_t index = 0; index < count; ++index) sprite(menu, index).isDisp = g_sprite_shown[index];
}

// the character prompt over the emptied menu: its text box and the guide where the game has them
void show_prompt_parts(uintptr_t menu) {
    put_guide_back(menu);
    if (sprite_count(menu) > kDescriptionFrame) sprite(menu, kDescriptionFrame).isDisp = true;
}

// ---- drawing ----

MtColor text_colour(int grey, float alpha) {
    const uint8_t value = static_cast<uint8_t>(grey);
    return MtColor{value, value, value, static_cast<uint8_t>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f + 0.5f)};
}

// a line in the menus' metal lettering with its middle at x, no wider than max_width; the row's top at y (40 px high)
void draw_label(int centre, int y, float scale, MtColor tint, const std::string& text, int max_width) {
    if (!tint.a) return;
    if (menus::load_label_font("dmc4_hook\\label_font") || menus::load_label_font("practice\\label_font")) {
        const int width = menus::label_width(text.c_str());
        if (width * scale > max_width) scale = static_cast<float>(max_width) / width;
        menus::print_label_scaled(centre - static_cast<int>(width * scale / 2), y, scale, tint, kTextPriority, text.c_str());
    } else if (menus::load_menu_font()) {
        menus::print(menus::kMenuFontSlot, centre - static_cast<int>(text.size()) * 7, y + 6, 30, 30, tint, kTextPriority, text.c_str());
    }
}

struct Tile {
    int x, y;
    float alpha;   // 0 outside the window
};
Tile tile_at(int index) {
    const float row = static_cast<float>(index / kColumns) - g_scroll;
    const float outside = std::max(-row, row - (kVisibleRows - 1));
    return {kLeft + (index % kColumns) * kStepX, kTop + static_cast<int>(std::lround(row * kStepY)), std::clamp(1.0f - outside * 3.0f, 0.0f, 1.0f)};
}

void print_screen() {
    draw_label(396, 60, 1.2f, text_colour(255, g_shown), "Select Stage", 400);
    for (int index = 0; index < stage_count(); ++index) {
        const Tile tile = tile_at(index);
        const bool picked = index == g_cursor;
        draw_label(tile.x + kTileWidth / 2, tile.y + kTileHeight + (picked ? 6 : 1), picked ? 0.78f : 0.68f,
                   text_colour(picked ? 255 : 120, tile.alpha * g_shown), g_stages[index].name, kTileWidth);
    }
    if (difficulty_shown()) draw_label(kDifficultyX, kDifficultyY, 0.95f, text_colour(255, g_shown), kDifficultyNames[g_difficulty], 420);
}

void draw_picture(uintptr_t menu, uintptr_t draw, const Stage& stage, int x, int y, int width, int height, int brightness, float alpha) {
    if (const uintptr_t texture = picture_of(menu, stage))
        draw_texture(menu, draw, texture, colour(brightness, brightness, brightness, alpha), 402, static_cast<float>(x), static_cast<float>(y),
                     static_cast<float>(width), static_cast<float>(height));
    else draw_rect(menu, draw, colour(24, 16, 18, alpha), 402, x, y, width, height);
}

// the picked tile: a red glow, a silver frame, the picture a little larger than the others
void draw_picked(uintptr_t menu, uintptr_t draw, const Stage& stage, int x, int y, float alpha) {
    constexpr int kGrow = 9, kGrowY = 5;
    x -= kGrow;
    y -= kGrowY;
    const int width = kTileWidth + 2 * kGrow, height = kTileHeight + 2 * kGrowY;
    for (int ring = 7; ring >= 1; --ring) {
        const int out = 3 + ring * 2;
        draw_rect(menu, draw, colour(190, 24, 36, alpha * 0.13f), 406, x - out, y - out, width + 2 * out, height + 2 * out);
    }
    draw_rect(menu, draw, colour(34, 32, 36, alpha), 405, x - 4, y - 4, width + 8, height + 8);
    draw_rect(menu, draw, colour(226, 228, 233, alpha), 404, x - 3, y - 3, width + 6, height + 6);
    draw_rect(menu, draw, colour(70, 68, 74, alpha), 403, x - 1, y - 1, width + 2, height + 2);
    draw_picture(menu, draw, stage, x, y, width, height, 255, alpha);
}

// LB and RB: the character prompt's own button pictures (its layout's first two shown sprites), beside the difficulty
void draw_shoulder_buttons(uintptr_t menu, uintptr_t draw) {
    const uintptr_t layout = menu + kPromptButtons;
    const uint32_t count = sprite_count(layout);
    const int half = std::min(210, static_cast<int>(menus::label_width(kDifficultyNames[g_difficulty]) * 0.95f / 2));
    std::vector<uint32_t> shown;
    for (uint32_t index = 0; index < count; ++index)
        if (sprite(layout, index).isDisp) shown.push_back(index);
    if (shown.size() < 2) return;
    const MtPoint places[2] = {{kDifficultyX - half - 38, kDifficultyY + 20}, {kDifficultyX + half + 38, kDifficultyY + 20}};
    std::vector<MtPoint> stood;
    for (size_t index = 0; index < shown.size(); ++index) {
        sprMap& button = sprite(layout, shown[index]);
        stood.push_back(button.posHDTV);
        if (index < 2) button.posHDTV = places[index];
        else button.isDisp = false;
    }
    const uintptr_t function = kDevilCockTransMain;
    __asm {
        push draw
        mov ecx, layout
        call function
    }
    for (size_t index = 0; index < shown.size(); ++index) {
        sprite(layout, shown[index]).posHDTV = stood[index];
        sprite(layout, shown[index]).isDisp = true;
    }
}

void draw_scrollbar(uintptr_t menu, uintptr_t draw) {
    if (row_count() <= kVisibleRows) return;
    constexpr int kBarX = kLeft + kColumns * kStepX - kGapX + 24, kBarWidth = 4;
    constexpr int kTrack = kVisibleRows * kStepY - kGapY;
    const int length = kTrack * kVisibleRows / row_count();
    const int offset = static_cast<int>(kTrack * g_scroll / row_count());
    draw_rect(menu, draw, colour(70, 52, 56, 0.6f * g_shown), 404, kBarX, kTop, kBarWidth, kTrack);
    draw_rect(menu, draw, colour(214, 214, 220, g_shown), 403, kBarX, kTop + offset, kBarWidth, length);
}

// uMissionMenu::transMain (the game's draw): the pictures
void on_draw(uintptr_t menu, uintptr_t draw) {
    if (g_phase == Phase::Open) {
        for (int index = 0; index < stage_count(); ++index) {
            const Tile tile = tile_at(index);
            const float alpha = tile.alpha * g_shown;
            if (alpha <= 0.0f) continue;
            if (index == g_cursor) draw_picked(menu, draw, g_stages[index], tile.x, tile.y, alpha);
            else {
                draw_rect(menu, draw, colour(96, 90, 94, alpha), 403, tile.x - 1, tile.y - 1, kTileWidth + 2, kTileHeight + 2);
                draw_picture(menu, draw, g_stages[index], tile.x, tile.y, kTileWidth, kTileHeight, 130, alpha);
            }
        }
        if (difficulty_shown()) draw_shoulder_buttons(menu, draw);
        draw_scrollbar(menu, draw);
    } else if (g_phase == Phase::PromptStage && g_cursor < stage_count()) {
        draw_picked(menu, draw, g_stages[g_cursor], kPickedX, kPickedY, 1.0f);
    }
}

// ---- the steps ----

void open(uintptr_t menu) {
    g_phase = Phase::Open;
    at<uint8_t>(menu, kState) = 1;     // selecting, faded in: our frame runs in place of the menu's main
    at<uint8_t>(menu, kStep) = 2;
    at<uint8_t>(menu, kResultStep) = at<uint8_t>(menu, kPromptStep) = 0;
    g_shown = 0.0f;
    hide_menu(menu);
}

void open_prompt(uintptr_t menu) {
    const bool stage = g_stages[g_cursor].room >= 0;
    if (stage && !character_prompt::install()) {
        spdlog::error("StageSelect: the character prompt isn't the game's; no stages");
        return;
    }
    if (stage) show_prompt_parts(menu);
    else restore_menu(menu);
    g_phase = stage ? Phase::PromptStage : Phase::PromptPalace;
    at<int>(menu, kRow) = kBloodyPalaceRow;
    at<uint8_t>(menu, kState) = 2;     // the Bloody Palace row, decided: result opens the prompt
    at<uint8_t>(menu, kStep) = at<uint8_t>(menu, kResultStep) = at<uint8_t>(menu, kPromptStep) = 0;
}

void follow_cursor() {
    const int row = g_cursor / kColumns;
    g_top = std::clamp(g_top, row - kVisibleRows + 1, row);
    g_top = std::clamp(g_top, 0, std::max(0, row_count() - kVisibleRows));
}

void run_screen(uintptr_t menu) {
    hide_menu(menu);
    g_shown = std::min(1.0f, g_shown + kFadeStep);

    std::vector<uint8_t> all(std::max(stage_count(), kColumns), 1);
    const int before = g_cursor;
    g_cursor = move_cursor(menu, kCursorHorizontal, stage_count(), g_cursor, all.data());
    if (g_cursor == before && row_count() > 1) {
        const int row = move_cursor(menu, kCursorVertical, row_count(), g_cursor / kColumns, all.data());
        if (row != g_cursor / kColumns) g_cursor = std::min(row * kColumns + g_cursor % kColumns, stage_count() - 1);
    }
    if (difficulty_shown()) {
        uint8_t unlocked[kChoices];
        std::memcpy(unlocked, &at<uint8_t>(menu, kEnabled), kDifficulties);
        unlocked[kTourist] = 1;
        g_difficulty = move_cursor(menu, kCursorShoulders, kChoices, g_difficulty, unlocked);
    }

    bool clicked = false;
    if (mouse_moved() || mouse_clicked())
        for (int index = 0; index < stage_count(); ++index) {
            const Tile tile = tile_at(index);
            if (tile.alpha < 1.0f || !mouse_in(tile.x, tile.y, kTileWidth, kTileHeight)) continue;
            g_cursor = index;
            clicked = mouse_clicked();
        }
    follow_cursor();
    g_scroll += (g_top - g_scroll) * kScrollEase;
    if (std::fabs(g_top - g_scroll) < 0.005f) g_scroll = static_cast<float>(g_top);

    if (clicked || pad_decide() || menu_call(menu, kIsDecideMouse)) {
        menu_call(menu, kDecideSound);
        open_prompt(menu);
    } else if (menu_call(menu, kIsCancel)) {
        menu_call(menu, kCancelSound);
        restore_menu(menu);
        g_phase = Phase::Closed;
    } else {
        print_screen();
    }
}

// the list again, the cursor on that room (Bloody Palace when it isn't there); false = there's nothing but Bloody Palace
bool prepare(int room) {
    read_stages();
    g_cursor = 0;
    for (int index = 0; index < stage_count(); ++index)
        if (g_stages[index].room == room) g_cursor = index;
    follow_cursor();
    g_scroll = static_cast<float>(g_top);
    return stage_count() > 1;
}

// before uMissionMenu::main while it's selecting: true = our screen ran in its place
bool before_main(uintptr_t menu) {
    g_tourist = false;
    switch (g_phase) {
    case Phase::PromptPalace:   // cancelled: back to the pictures
    case Phase::PromptStage:
        open(menu);
        [[fallthrough]];
    case Phase::Open:
        run_screen(menu);
        return true;
    case Phase::Starting:       // the Mission Menu after a stage or a Bloody Palace run
        g_phase = Phase::Closed;
        g_hidden = false;
        [[fallthrough]];
    case Phase::Closed:
        if (!g_returning || at<uint8_t>(menu, kStep) < 2) return false;   // the menu is still fading in, put away (after_main)
        g_returning = false;
        at<int>(menu, kRow) = kBloodyPalaceRow;
        open(menu);
        run_screen(menu);
        return true;
    default:
        return false;
    }
}

// after it: the Bloody Palace row was just decided
void after_main(uintptr_t menu) {
    if (g_returning && g_phase == Phase::Closed) {   // back from a stage's exit: nothing of the menu shows before the screen
        if (at<uint8_t>(menu, kState) <= 1) hide_menu(menu);
        return;
    }
    if (g_phase != Phase::Closed || ArcadeMode::mod_enabled) return;
    if (at<uint8_t>(menu, kState) != 2 || at<int>(menu, kRow) != kBloodyPalaceRow) return;
    const int room = g_cursor < stage_count() ? g_stages[g_cursor].room : -1;
    const bool first = g_stages.empty();
    if (!prepare(room)) return;        // on the stage picked last; nothing but Bloody Palace: the game's own way
    const uint8_t* unlocked = &at<uint8_t>(menu, kEnabled);
    if (first) {
        const uintptr_t save = at<uintptr_t>(kSave, 0);
        g_difficulty = save ? std::clamp(at<int>(save, 0x98), 0, kDifficulties - 1) : 0;
    }
    if (g_difficulty != kTourist && !unlocked[g_difficulty]) g_difficulty = 0;
    open(menu);
    print_screen();
}

// every frame of the character prompt
void on_result(uintptr_t menu) {
    if (g_phase != Phase::PromptStage || g_cursor >= stage_count()) return;
    if (at<uint8_t>(menu, kState) != 2) return;
    const MtColor white = text_colour(255, 1.0f);
    draw_label(396, 60, 1.2f, white, "Select Stage", 400);
    draw_label(kPickedX + kTileWidth / 2, kPickedY + kTileHeight + 12, 0.85f, white, g_stages[g_cursor].name, kTileWidth);
    draw_label(kPickedX + kTileWidth / 2, kPickedY + kTileHeight + 50, 0.7f, text_colour(170, 1.0f), kDifficultyNames[g_difficulty], kTileWidth);
}

// ---- a stage's exit (LEAVE_STAGE in its room's event script) ----

std::unique_ptr<FunctionHook> g_hook_find_room;
uintptr_t g_find_room_next = kFindRoom + sizeof kFindRoomBytes, g_dti_from = kDtiFrom;

// no room class has the number of the room change: the area to go to instead, 0 = none
uintptr_t __stdcall leave_stage() {
    const sArea* areas = devil4_sdk::get_sArea();
    const aGame* game = areas ? areas->aGamePtr : nullptr;
    if (!game || static_cast<int>(game->room_id) != event_script::kLeaveStageRoom) return 0;
    const int room = areas->aRoomPtr ? areas->aRoomPtr->room_no : -1;
    g_returning = prepare(room) && !ArcadeMode::mod_enabled;
    if (g_phase == Phase::Starting) g_phase = Phase::Closed;
    g_hidden = false;
    spdlog::info("StageSelect: leaving room {} for the stage screen", room);
    return kMissionSelectDti;
}

// ---- tourist mode: ENEMY_SET does nothing (the set counts as beaten, so doors and exits that wait for it open) ----

bool g_always_tourist = false;
uintptr_t g_enemy_set_code = kEnemySetCode, g_instruction_done = kInstructionDone;

naked void enemy_set_instruction() {   // jumped to with the interpreter's own registers
    __asm {
        cmp byte ptr [g_tourist], 0
        jne none
        cmp byte ptr [g_always_tourist], 0
        je bring_them
    none:
        add dword ptr [ebx + 4], 2
        jmp dword ptr [g_instruction_done]
    bring_them:
        jmp dword ptr [g_enemy_set_code]
    }
}

bool install_tourist() {
    g_always_tourist = test_switch("DMC4_TOURIST") != nullptr;   // test runs, which enter a room without the stage screen
    auto* entry = reinterpret_cast<uintptr_t*>(kEnemySetEntry);
    DWORD old = 0;
    if (*entry != kEnemySetCode || !VirtualProtect(entry, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    *entry = reinterpret_cast<uintptr_t>(&enemy_set_instruction);
    VirtualProtect(entry, 4, old, &old);
    return true;
}

naked void detour_find_room() {
    __asm {
        call dword ptr [g_dti_from]
        test eax, eax
        jnz found
        push ecx
        push edx
        call leave_stage
        pop edx
        pop ecx
    found:
        jmp dword ptr [g_find_room_next]
    }
}

} // namespace

void add_manifest_rooms() {
    read_manifests([](const std::string& name, const pugi::xml_document& document) {
        for (const pugi::xml_node node : document.child("stages").children("stage"))
            if (node.attribute("files")) add_manifest_room(name, node);
    });
}

void add_stage(const void* owner, const Stage& stage) {
    std::lock_guard<std::mutex> lock(g_plugin_mutex);
    for (PluginStage& added : g_plugin_stages)
        if (added.owner == owner && added.stage.room == stage.room) {
            added.stage = stage;
            return;
        }
    g_plugin_stages.push_back({owner, stage});
}

void remove_stages(const void* owner, int room) {
    std::lock_guard<std::mutex> lock(g_plugin_mutex);
    std::erase_if(g_plugin_stages, [&](const PluginStage& added) { return added.owner == owner && (room < 0 || added.stage.room == room); });
}

void on_character_decided(uintptr_t menu, bool dante_based) {
    const bool stage = g_phase == Phase::PromptStage && g_cursor < stage_count();
    if (g_phase == Phase::PromptPalace || stage) g_phase = Phase::Starting;
    g_tourist = stage && g_difficulty == kTourist;
    if (stage) mission_menu::start_room(menu, g_tourist ? kTouristDifficulty : g_difficulty, dante_based ? kDanteMission : kNeroMission, g_stages[g_cursor].room);
}

bool install() {
    if (g_installed) return true;
    mission_menu::Screen screen;
    screen.before_main = before_main;
    screen.after_main = after_main;
    screen.result = on_result;
    screen.draw = on_draw;
    g_installed = mission_menu::set_screen(screen);
    if (g_installed && std::memcmp(reinterpret_cast<const void*>(kFindRoom), kFindRoomBytes, sizeof kFindRoomBytes) == 0) {
        g_hook_find_room = std::make_unique<FunctionHook>(kFindRoom, reinterpret_cast<uintptr_t>(&detour_find_room));
        if (!g_hook_find_room->create()) g_hook_find_room.reset();
    }
    if (g_installed && !install_tourist()) spdlog::error("StageSelect: ENEMY_SET isn't the game's (0x{:X}); tourist mode keeps its enemies", kEnemySetEntry);
    if (!g_hook_find_room) spdlog::error("StageSelect: couldn't hook the room change (0x{:X}); LEAVE_STAGE does nothing", kFindRoom);
    return g_installed;
}

} // namespace stage_select
