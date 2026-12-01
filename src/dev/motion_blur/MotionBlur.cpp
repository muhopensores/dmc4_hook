#include "MotionBlur.hpp"
#include "../../sdk/Devil4.hpp"
#include "../../sdk/sArea.hpp"
#include "../../sdk/sUnit.hpp"
#include "../../sdk/cUnit.hpp"
#include "../../sdk/Players.hpp"
#include "../debug_server/Memory.hpp"
#include <spdlog/spdlog.h>

bool MotionBlur::camera_blur = false;
bool MotionBlur::object_blur = false;

namespace {

constexpr int       kLine = 4;               // uMotionBlurFilter's move line (the cutscene's .sdl puts it there)
constexpr uint32_t  kDrawBit = 0x800;        // cUnit flags: UATTR_DRAW (unit attr bits 10-15, draw = 2)
constexpr uint32_t  kObjectTrans = 0x200000; // cUnit flags bits 16-23 = trans mode; 0x20 = cTrans MOTIONBLUR
constexpr uintptr_t kStretchBlur = 0x48;     // uMotionBlurFilter::mStretchBlur (bool): the per-object pass
constexpr uintptr_t kDisableCamera = 0x64;   // ::mDisableCamera (bool)

uintptr_t g_dti_filter = 0, g_dti_player = 0, g_dti_enemy = 0;
uintptr_t g_ours = 0;        // our filter unit
int       g_wait = 0;        // frames before spawning again (a room just loaded)
bool      g_tagged = false;  // players / enemies carry our object bit
int       g_requested = 0;   // frames left of a request for the object pass (request_object_pass)
uintptr_t g_room = 0;        // the room the filter was made in
bool      g_warm = false;    // warm_up asked this frame
bool      g_warmed = false;  // the filter has been drawn in this room
int       g_warm_frames = 0; // frames it was drawn for the warm-up

bool dti_under(uintptr_t dti, uintptr_t target) {
    for (int i = 0; dti && target && i < 16; ++i) {
        if (dti == target) return true;
        dti = *reinterpret_cast<const uintptr_t*>(dti + 0x10);   // MtDTI::mp_parent
    }
    return false;
}

template <class F> void each_unit(int only_line, F&& f) {
    const uintptr_t su = reinterpret_cast<uintptr_t>(devil4_sdk::get_sUnit());
    if (!su) return;
    for (int line = only_line < 0 ? 0 : only_line; line < (only_line < 0 ? 32 : only_line + 1); ++line) {
        const auto* ml = reinterpret_cast<const MoveLine*>(su + 0x20 + line * sizeof(MoveLine));
        int guard = 0;
        for (uintptr_t u = reinterpret_cast<uintptr_t>(ml->mTop); u && guard < 20000; ++guard) {
            const uintptr_t next = reinterpret_cast<uintptr_t>(reinterpret_cast<const cUnit*>(u)->mp_next_unit);
            f(u);
            u = next;
        }
    }
}

uint32_t& flags(uintptr_t unit) { return *reinterpret_cast<uint32_t*>(unit + 4); }

uintptr_t spawn_filter() {
    // the class's DTI newInstance: vtable slot 1, thiscall on the DTI node (as the debug server's spawn)
    using NewInstance = void*(__thiscall*)(void*);
    const auto fn = *reinterpret_cast<NewInstance*>(*reinterpret_cast<uintptr_t*>(g_dti_filter) + 4);
    void* unit = fn(reinterpret_cast<void*>(g_dti_filter));
    if (!unit) return 0;
    devil4_sdk::sUnit_spawn(unit, kLine);
    return reinterpret_cast<uintptr_t>(unit);
}

void tag_characters(bool on) {
    each_unit(-1, [&](uintptr_t u) {
        if ((flags(u) & 7) >= 3) return;                   // on its way out
        const uintptr_t d = debug_server::mem::dti_of(u);
        if (!d || !(dti_under(d, g_dti_player) || dti_under(d, g_dti_enemy))) return;
        if (on) flags(u) |= kObjectTrans;
        else flags(u) &= ~kObjectTrans;
    });
}

} // namespace

void motion_blur::request_object_pass() { g_requested = 3; }
void motion_blur::warm_up() { g_warm = true; }

std::optional<std::string> MotionBlur::on_initialize() { return Mod::on_initialize(); }

void MotionBlur::on_frame(fmilliseconds&) {
    const bool requested = g_requested > 0;
    if (g_requested > 0) --g_requested;
    const bool warm = g_warm;
    g_warm = false;
    const bool want = camera_blur || object_blur || requested;
    if (!g_dti_filter) {
        if (!want && !warm) return;
        g_dti_filter = debug_server::mem::find_dti("uMotionBlurFilter");
        g_dti_player = debug_server::mem::find_dti("uPlayer");
        g_dti_enemy = debug_server::mem::find_dti("uEnemy");
        if (!g_dti_filter) return;
    }
    // where's our filter, and does the room (or a cutscene) run one of its own?
    bool ours_alive = false, other = false;
    each_unit(kLine, [&](uintptr_t u) {
        if (u == g_ours) { ours_alive = (flags(u) & 7) < 3; return; }
        if ((flags(u) & 7) < 3 && debug_server::mem::dti_of(u) == g_dti_filter) other = true;
    });
    if (!ours_alive) g_ours = 0;
    sArea* area = devil4_sdk::get_sArea();
    const bool in_room = area && area->aRoomPtr && player_info::count() > 0;
    const uintptr_t room = area ? reinterpret_cast<uintptr_t>(area->aRoomPtr) : 0;
    if (room != g_room) { g_room = room; g_wait = 30; g_warmed = false; g_warm_frames = 0; }   // a room just loaded: give it a moment
    if (want) g_warmed = true;                                 // (in use: warm from here on)
    const bool warm_up = warm && !g_warmed;                    // made and drawn now, while nothing is asked of it
    if ((!want && !warm_up) || !in_room || other) {
        if (g_ours) flags(g_ours) &= ~kDrawBit;   // (kept: a room change removes it with the room's units)
        if (g_tagged) { tag_characters(false); g_tagged = false; }
        return;
    }
    if (!g_ours) {
        if (g_wait > 0) { --g_wait; return; }
        g_ours = spawn_filter();
        if (!g_ours) { spdlog::error("MotionBlur: can't make a uMotionBlurFilter"); camera_blur = object_blur = false; return; }
    }
    flags(g_ours) |= kDrawBit;
    *reinterpret_cast<uint8_t*>(g_ours + kDisableCamera) = camera_blur ? 0 : 1;
    *reinterpret_cast<uint8_t*>(g_ours + kStretchBlur) = (object_blur || requested || warm_up) ? 1 : 0;
    if (warm_up && ++g_warm_frames >= 4) g_warmed = true;      // (drawn a few frames, nothing tagged: nothing shows)
    if (object_blur) { tag_characters(true); g_tagged = true; }   // (every frame: enemies keep arriving)
    else if (g_tagged) { tag_characters(false); g_tagged = false; }
}

void MotionBlur::on_gui_frame(int) {
    ImGui::Checkbox(_("Camera motion blur"), &camera_blur);
    ImGui::SameLine();
    help_marker(_("The game's own motion blur (used only in one cutscene) in gameplay: the view blurs as the camera moves, "
                  "more up close than far away. Rooms and cutscenes with their own blur keep theirs."));
    ImGui::SameLine(sameLineWidth);
    ImGui::Checkbox(_("Object motion blur"), &object_blur);
    ImGui::SameLine();
    help_marker(_("Players and enemies blur when they move across the screen. The game blurs each model as one piece, so a "
                  "dash streaks but a sword swing within the body doesn't."));
}

void MotionBlur::on_config_load(const utility::Config& cfg) {
    camera_blur = cfg.get<bool>("motion_blur_camera").value_or(false);
    object_blur = cfg.get<bool>("motion_blur_objects").value_or(false);
}

void MotionBlur::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("motion_blur_camera", camera_blur);
    cfg.set<bool>("motion_blur_objects", object_blur);
}
