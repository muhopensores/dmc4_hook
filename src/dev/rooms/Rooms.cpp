#include "Rooms.hpp"
#include "../../sdk/EnemyClasses.hpp"
#include "../../sdk/RoomClasses.hpp"
#include "../../sdk/Collision.hpp"
#include "../../sdk/sArea.hpp"
#include "../../sdk/StageSelect.hpp"
#include "../../mods/AreaJump.hpp"
#include "../../sdk/MissionMenu.hpp"
#include <spdlog/spdlog.h>
#include <cmath>
#include <cstring>

bool Rooms::test_room = true;

namespace {

constexpr uintptr_t kAreaSite = 0x8DB1A9;   // sArea constructor: mov dword ptr [eax+4], "AreaRoot"; next: call createAreaInfo
constexpr uint8_t kAreaBytes[7] = {0xC7, 0x40, 0x04, 0xDC, 0xF6, 0xBF, 0x00};
uintptr_t jmp_ret_area = 0;

void __stdcall on_area_info() {
    stage_select::add_manifest_rooms();
    room_classes::create_all();
    enemy_classes::create_nodes();   // before any room's .pla is read
}

naked void detour_area() {
    _asm {
        pushad
        call on_area_info
        popad
        mov dword ptr [eax+4], 0x00BFF6DC   // "AreaRoot"
        jmp dword ptr [jmp_ret_area]
    }
}

// The player camera in the added rooms. The game only slides the camera from its last place to its next one along the camera
// faces (cCameraPlayer::checkHit 0x41D730, checkHitNormal 0x41E550); it never looks from the player. So once a corner or
// a building is between them the camera hangs there (the user, 2026-12-26, in the snow base: "it's very easy to get the
// camera stuck in geometries"). The stock rooms get by with simple camera meshes made for it. (The game's own mPassWallFlag
// +0x364 puts it back only without lock-on and only when it falls over 1 m short in a frame.) Here: a camera face between
// the player and the camera for kBlockedFrames, and the camera goes on from in front of that face.
// Main 0x417A10 right before both checks: cmp [esi+60h], bl / jnz 0x4180C8 (lock-on: checkHit) / checkHitNormal
constexpr uintptr_t kCameraSite = 0x4180BC;
uintptr_t kCameraNormal = 0x4180C1, kCameraLockOn = 0x4180C8;   // variables: the detour jumps through them
constexpr uint8_t kCameraBytes[5] = {0x38, 0x5E, 0x60, 0x75, 0x07};
constexpr uintptr_t kCamTarget = 0x210, kCamOld = 0x230;   // cCameraPlayer mEndTar (this frame's), mOldPos
constexpr int kBlockedFrames = 10;                          // a post passing between them doesn't move it
constexpr float kOffWall = 20.0f;                           // cm (the camera's sphere is 10)
uintptr_t jmp_ret_camera = 0;

struct BlockedCamera { uintptr_t camera; int frames; };
BlockedCamera g_blocked[4] = {};                            // the co-op players' cameras

// the first camera face seen from `from` toward `to`; only faces turned to `from`, as for the game's own checks
bool camera_face_between(const MtVector3& from, const MtVector3& to, MtVector3* place, MtVector3* normal) {
    collision::CollParam param = collision::line_param(collision::COLL_CAMERASTOP);
    MtLineSegment segment{{from.x, from.y, from.z}, {to.x, to.y, to.z}};
    collision::LineResult hit{};
    if (!collision::find_intersection(&param, &segment, false, &hit)) return false;
    if (place) *place = hit.hitPos;
    if (normal) *normal = collision::tri_normal(&hit);
    return true;
}

void __stdcall on_player_camera(uintptr_t camera) {
    aRoom* room = room_classes::current();
    if (!room || room_classes::class_of(room) < 0) return;
    BlockedCamera* blocked = &g_blocked[0];
    for (BlockedCamera& entry : g_blocked) {
        if (entry.camera == camera || !entry.camera) { blocked = &entry; break; }
    }
    if (blocked->camera != camera) *blocked = {camera, 0};
    const MtVector3 target = *reinterpret_cast<const MtVector3*>(camera + kCamTarget);
    MtVector3* old_place = reinterpret_cast<MtVector3*>(camera + kCamOld);
    MtVector3 place{}, normal{};
    if (!camera_face_between(target, *old_place, &place, &normal)) { blocked->frames = 0; return; }
    if (++blocked->frames < kBlockedFrames) return;
    MtVector3 in_front = place;
    in_front.x += normal.x * kOffWall; in_front.y += normal.y * kOffWall; in_front.z += normal.z * kOffWall;
    if (camera_face_between(target, in_front, nullptr, nullptr)) {   // a corner: back along the line instead
        const float x = target.x - place.x, y = target.y - place.y, z = target.z - place.z;
        const float length = std::sqrt(x * x + y * y + z * z);
        const float share = length > kOffWall ? kOffWall / length : 1.0f;
        in_front.x = place.x + x * share; in_front.y = place.y + y * share; in_front.z = place.z + z * share;
    }
    old_place->x = in_front.x; old_place->y = in_front.y; old_place->z = in_front.z;
    blocked->frames = 0;
}

naked void detour_camera() {
    _asm {
        pushad
        push esi
        call on_player_camera
        popad
        cmp byte ptr [esi+0x60], bl
        jnz lock_on
        jmp dword ptr [kCameraNormal]
    lock_on:
        jmp dword ptr [kCameraLockOn]
    }
}

// The test class (R2): aRoom900 : aRoom200, logs from every overridden slot.
struct TestFields {
    uint32_t frames;
    uint32_t moves_logged;
};

void test_create(room_classes::Ctx& c) { spdlog::info("Rooms test: aRoom900 created ({})", (void*)c.room); }
void test_destroy(room_classes::Ctx& c) {
    spdlog::info("Rooms test: aRoom900 destroyed after {} frames", static_cast<TestFields*>(c.fields)->frames);
}
void test_init(room_classes::Ctx& c) {
    spdlog::info("Rooms test: aRoom900 init (room {}, stage {})", c.room->room_no, c.room->stage_no);
    room_classes::base(c);
}
void test_move(room_classes::Ctx& c) {
    room_classes::base(c);
    auto* f = static_cast<TestFields*>(c.fields);
    if (++f->frames % 60 == 0 && f->moves_logged < 30) {   // once a second, the first half minute
        ++f->moves_logged;
        spdlog::info("Rooms test: aRoom900 move, {} frames, mode {}", f->frames, c.room->mode);
    }
}
void test_final(room_classes::Ctx& c) {
    spdlog::info("Rooms test: aRoom900 final after {} frames", static_cast<TestFields*>(c.fields)->frames);
    room_classes::base(c);
}

const char* room_name(aRoom* r) {   // vtable slot 10 getName (a static string in every room class)
    if (!r || !r->vtable) return "?";
    using FnName = const char*(__thiscall*)(void*);
    return reinterpret_cast<FnName>(static_cast<void**>(r->vtable)[10])(r);
}

} // namespace

std::optional<std::string> Rooms::on_initialize() {
    if (std::memcmp(reinterpret_cast<const void*>(kAreaSite), kAreaBytes, sizeof kAreaBytes) != 0) {
        spdlog::error("Rooms: unexpected code at 0x{:X}; room classes won't be made", kAreaSite);
        return "Failed to init Rooms (area hook site)";
    }
    if (!install_hook_absolute(kAreaSite, hook_area, &detour_area, &jmp_ret_area, 7)) {
        spdlog::error("Rooms: failed to hook the sArea constructor (0x{:X})", kAreaSite);
        return "Failed to init Rooms (area hook)";
    }
    if (std::memcmp(reinterpret_cast<const void*>(kCameraSite), kCameraBytes, sizeof kCameraBytes) != 0 ||
        !install_hook_absolute(kCameraSite, hook_camera, &detour_camera, &jmp_ret_camera, 5)) {
        spdlog::error("Rooms: no camera hook at 0x{:X}: the camera can hang behind walls in the added rooms", kCameraSite);
    }
    mission_menu::install();   // Enter from the Mission Menu
    return Mod::on_initialize();
}

void Rooms::on_config_load(const utility::Config& cfg) {
    test_room = cfg.get<bool>("rooms_test_room").value_or(true);
    if (!test_room || room_classes::created()) return;
    room_classes::ClassDesc d;
    d.owner = "Rooms test";
    d.room = 900;
    d.base = "aRoom200";
    d.fields_size = sizeof(TestFields);
    d.cb.create = test_create;
    d.cb.destroy = test_destroy;
    d.cb.init = test_init;
    d.cb.move = test_move;
    d.cb.final = test_final;
    room_classes::add(d);
}

void Rooms::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("rooms_test_room", test_room);
}

void Rooms::on_gui_frame(int display) {
    if (display != DISPLAY_SYSTEM_A) return;
    ImGui::PushID("Rooms");
    if (ImGui::TreeNode(_("Room classes (Rooms)"))) {
        ImGui::Checkbox(_("Test room 900"), &test_room);
        ImGui::SameLine();
        help_marker(_("Adds the test room class aRoom900, derived from aRoom200 (stage 200's files and scripts), which "
                      "writes to the log from its init, move and final. Takes effect at the next start."));
        if (aRoom* r = room_classes::current())
            ImGui::Text(_("Current room: %s, room %d, stage %d"), room_name(r), r->room_no, r->stage_no);
        if (!room_classes::created())
            ImGui::TextDisabled(_("Room classes are made when the game starts."));
        const auto rows = room_classes::list();
        if (rows.empty()) ImGui::TextDisabled(_("No room classes added."));
        for (const auto& i : rows) {
            ImGui::PushID(i.name.c_str());
            ImGui::BulletText("%s : %s, room %d, stage %d, %u bytes (%s)", i.name.c_str(), i.base.c_str(), i.room, i.stage,
                              i.size, i.owner.c_str());
            if (!i.error.empty()) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", i.error.c_str());
            } else if (i.created) {
                ImGui::SameLine();
                ImGui::TextDisabled(i.in_area_table ? _("recorded, %d live") : _("NOT recorded by sArea, %d live"), i.live);
                ImGui::SameLine();
                if (ImGui::SmallButton(_("Enter"))) mission_menu::enter_room(i.room);   // from a room, or the Mission Menu
            }
            ImGui::PopID();
        }
        ImGui::TreePop();
    }
    ImGui::PopID();
}
