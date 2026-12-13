#include "../../sdk/PlayerTypes.hpp"
#include "Coop.hpp"
#include "CoopPads.hpp"
#include "CoopDiag.hpp"
#include "CoopContext.hpp"
#include "CoopHud.hpp"
#include "CoopPvp.hpp"
#include "../../sdk/Devil4.hpp"
#include "../../sdk/sUnit.hpp"
#include "../../sdk/cUnit.hpp"
#include "../../sdk/Players.hpp"
#include "../../sdk/OwnObject.hpp"
#include "../../sdk/EnemyStep.hpp"
#include "../../sdk/Rollback.hpp"
#include "../../sdk/FrameHooks.hpp"
#include "../../mods/CharSwitcher.hpp"
#include "../../mods/DebugCam.hpp" // REGION_* viewport modes; the free camera (Gameplay Cam off) takes the screen
#include "../../mods/Macro.hpp"
#include "../../mods/ViewportWindow.hpp"
#include "../../Console.hpp"
#include "../netplay/CoopOnline.hpp"
#include "../../sdk/TestSwitch.hpp"
#include "../../sdk/Collision.hpp"
#include <atomic>
#include <cmath>
#include <cstring>

#pragma push_macro("naked")
#undef naked
#define naked_extern __declspec(naked)

// The camera has to come back to its player after a camera event. These read sCamera when the BP portal transition
// finishes (in order): 0x40C89E mov edx,[0xE552D4]; 0x4F7B50 mov ecx,[0xE552D4]; 0x4F7BB6 mov eax,[0xE552D4].

bool Coop::mod_enabled = false;
unsigned int Coop::player_num = 2;

namespace coop_tint {
bool enabled = false;
float colors[4][4] = {{1.0f, 1.0f, 1.0f, 0.0f}, {1.0f, 0.6f, 0.6f, 0.0f}, {0.6f, 0.6f, 1.0f, 0.0f}, {0.6f, 1.0f, 0.6f, 0.0f}};
} // namespace coop_tint

uintptr_t Coop::jmp_ret2 = NULL;
uintptr_t Coop::jmp_ret5 = NULL;
uintptr_t Coop::jmp_ret_water = NULL;
uintptr_t Coop::jmp_ret_water_init = NULL;
uintptr_t Coop::jmp_ret_unit_tick = NULL;
uintptr_t Coop::jmp_ret_unit_pass2 = NULL;
uintptr_t Coop::jmp_ret_unit_pass3 = NULL;
uintptr_t Coop::jmp_ret_unit_init = NULL;

namespace coop {

Player players[kMaxPlayers] = {{0, 0}, {0, 1}, {0, 2}, {0, 3}};
int online_view = -1;

} // namespace coop

namespace {

using coop::players;
using coop::kMaxPlayers;

uintptr_t sCamera_ptr = 0x00E552D4;           // sCamera::mpInstance
uintptr_t sMediator_ptr = 0x00E558B8;         // sMediator::mpInstance
uintptr_t uCameraCtrl_setup_end = 0x004F76DA; // uCameraCtrl::setup, after the viewport assignment
uintptr_t setup_develop_fn = 0x004F76F0;      // uCameraCtrl::setupDevelop (eax = camera)

constexpr uintptr_t kNeroHudCtor  = 0x507A60;
constexpr uintptr_t kDanteHudCtor = 0x503210;
constexpr uintptr_t kCameraCtor   = 0x4F71B0; // uCameraCtrl::uCameraCtrl
constexpr uintptr_t kResourceAddRef = 0x8E1F00; // cResource::addRef (edi = resource)
// The lock-on reticle: uCockpitMgr::uCockpitMgr 0x507370 makes the game's one, uLockOnCock for Nero (0x5074CF) or
// uLockOnDante for Dante (0x507473), and runs it from its own list (move / draw by the cock's status bits +0x2C). Its
// draw check (sub_76FAA0 for Nero) reads mpPlayer's lock-on target and the target's mIsCameraIn. Players 2-4 get their
// own as a unit of its own on the HUD line, like their cockpit, drawn in their view, updated and drawn in their context
// (CoopContext, CoopHud). Each constructor builds one in memory passed in eax, from UnitAllocator 0xE1434C (vtbl +0x14).
constexpr uintptr_t kUnitAllocator   = 0xE1434C;
constexpr uintptr_t kLockOnNeroCtor  = 0x76E790; // uLockOnCock
constexpr uint32_t  kLockOnNeroSize  = 0x70;
constexpr uintptr_t kLockOnDanteCtor = 0x76F200; // uLockOnDante
constexpr uint32_t  kLockOnDanteSize = 0x58;

constexpr int kLinePlayer = 13;
constexpr int kLineCamera = 0x17;
// Players 2-4's cameras run on the game camera's line, after it (sUnit::addBottom 0x8DC540): after every player, enemy and
// shell has moved, with the camera line's time step. On line 18 they ran among some enemies (half of them moved, half
// not) and on the shells' time step, and the follow camera's auto-adjust (cCameraPlayer::cameraAngleYHosei 0x4255B0)
// snapped.
constexpr int kLineExtraCamera = kLineCamera;
constexpr int kLineHud = 25;

void* construct(uintptr_t ctor) { return ((void* (*)())ctor)(); }

// the base's (a plugin character plays its base's role: Vergil gets Dante's HUD and reticle)
bool nero_based(int character) { return player_types::is_nero_base(character); }

void* make_reticle(int character) {
    void* allocator = *reinterpret_cast<void**>(kUnitAllocator);
    if (!allocator) {
        return nullptr;
    }
    const uint32_t size = nero_based(character) ? kLockOnNeroSize : kLockOnDanteSize;
    using AllocFn = void*(__fastcall*)(void* self, void* edx, uint32_t size, uint32_t align);
    void* mem = reinterpret_cast<AllocFn>((*reinterpret_cast<uintptr_t**>(allocator))[5])(allocator, nullptr, size, 16);
    if (!mem) {
        return nullptr;
    }
    const uintptr_t ctor = nero_based(character) ? kLockOnNeroCtor : kLockOnDanteCtor;
    void* reticle = nullptr;
    __asm {
        mov eax, mem
        call ctor
        mov reticle, eax
    }
    return reticle;
}

void spawn_player(int character, int slot) {
    void* player = player_types::make(character);
    if (!player) {
        return;
    }
    *reinterpret_cast<uint8_t*>((uintptr_t)player + coop::kControlNumber) = (uint8_t)slot;
    players[slot].unit = (uintptr_t)player;
    devil4_sdk::sUnit_spawn(player, kLinePlayer);

    void* hud = construct(nero_based(character) ? kNeroHudCtor : kDanteHudCtor);
    players[slot].hud = hud;
    ((cUnit*)hud)->flags.bits.mTransView = (1 << slot);
    devil4_sdk::sUnit_spawn(hud, kLineHud);

    if (void* reticle = make_reticle(character)) {
        players[slot].reticle = reticle;
        ((cUnit*)reticle)->flags.bits.mTransView = (1 << slot);
        devil4_sdk::sUnit_spawn(reticle, kLineHud);
    }
}

void __stdcall setup_develop(uCameraCtrl* cam) {
    __asm {
        mov eax, cam
        call dword ptr [setup_develop_fn]
    }
}

// cResource::addRef 0x8E1F00 (edi = the resource): uCameraCtrl's destructor 0x4F7440 releases mpResource (+0x3A0), so
// a shared one needs its own reference.
void add_ref(void* resource) {
    const uintptr_t fn = kResourceAddRef;
    __asm {
        mov edi, resource
        call fn
    }
}

// As aRoom::setRoom 0x40DB4C builds the room's camera: the room's rDevilCamera (scr\stXXX\cam\stXXX: the follow
// camera's distance, height, angles, field of view per area), shared with player 1's camera; uCameraCtrl::setupDevelop
// only when there is none (the game's fallback: it replaces mpResource with a default cCameraNormal setup, the
// developer camera, which is what the extra cameras used to get: closer than the room's).
uCameraCtrl* make_cam() {
    uCameraCtrl* cam = (uCameraCtrl*)construct(kCameraCtor);
    devil4_sdk::sUnit_spawn(cam, kLineExtraCamera);
    uCameraCtrl* main_cam = players[0].cam;
    if (!main_cam) {
        main_cam = (uCameraCtrl*)devil4_sdk::get_sUnit()->mMoveLine[kLineCamera].mTop;
        players[0].cam = main_cam;
    }
    void* resource = main_cam ? (void*)main_cam->mpResource : nullptr;
    if (resource) {
        add_ref(resource);
        cam->mpResource = decltype(cam->mpResource)(resource);
    } else {
        setup_develop(cam);
    }
    return cam;
}

const int kModes[3][4] = {
    {REGION_TOP, REGION_BOTTOM, 0, 0},
    {REGION_TOPLEFT, REGION_TOPRIGHT, REGION_BOTTOMLEFT, 0},
    {REGION_TOPLEFT, REGION_TOPRIGHT, REGION_BOTTOMLEFT, REGION_BOTTOMRIGHT},
};

// The viewport ViewportWindow shows in its window when it is one of the players' (-1: none). That one keeps its own
// settings (off the screen, its render target); the views left on the screen share it.
int layout_detached = -1;

int detached_player_view() {
    const int v = vpwin::detached_viewport();
    return (v >= 1 && v < (int)Coop::player_num && v < kMaxPlayers) ? v : -1;
}

// The mode of each player's viewport on the screen (-1 = in the window).
void screen_modes(int detached, int* modes) {
    const int n = (int)Coop::player_num;
    int order[kMaxPlayers];
    int m = 0;
    for (int i = 0; i < n && i < kMaxPlayers; i++) {
        modes[i] = -1;
        if (i != detached) order[m++] = i;
    }
    for (int k = 0; k < m; k++) {
        modes[order[k]] = m >= 2 ? kModes[m - 2][k] : REGION_FULLSCREEN;
    }
}

// The split layout. `main_camera`: viewport 0 also gets player 1's follow camera (a new main camera, the Refresh
// button); otherwise viewport 0 keeps the camera it has (a boss camera). A view in ViewportWindow's window only gets
// its player's camera; the others share the screen (one left: the whole screen), and only their HUDs are scaled.
void apply_viewport_layout(bool main_camera = true) {
    sCamera* s_cam = *(sCamera**)sCamera_ptr;
    if (!s_cam) {
        return;
    }
    const int n = (int)Coop::player_num;
    const int detached = detached_player_view();
    int modes[kMaxPlayers];
    screen_modes(detached, modes);
    int on_screen = 0;
    for (int i = 0; i < n && i < kMaxPlayers; i++) {
        on_screen += modes[i] >= 0 ? 1 : 0;
    }
    for (int i = 0; i < n && i < kMaxPlayers; i++) {
        if (i > 0 || (main_camera && players[0].cam)) {   // viewport 0 keeps the game's camera until Coop knows player 1's
            s_cam->viewports[i].mpCamera = players[i].cam;
        }
        coop_hud::view_scaled[i] = modes[i] >= 0 && on_screen >= 2;
        if (modes[i] < 0) {
            continue;
        }
        s_cam->viewports[i].mAttr = 0x17;
        s_cam->viewports[i].mMode = (uint8_t)modes[i];
    }
    layout_detached = detached;
}

// Online, another player's view hides viewport 0 (update_online_view below); the single view shows it again.
bool online_hid_main = false;
// ... and the other players' viewports: sRender::buildDisplayList draws every active viewport with a region, camera or
// not, in scene order (viewport n is scene 7 - n), so viewport 1 drew an empty full-screen frame over player 3's view
// (viewport 2) and viewports 1 and 2 over player 4's.
bool online_hid[kMaxPlayers] = {};

void show_online_hidden(sCamera* s_cam) {
    for (int v = 1; v < kMaxPlayers; v++) {
        if (online_hid[v]) {
            s_cam->viewports[v].mActive = 1;
            online_hid[v] = false;
        }
    }
}

// The extra players' cameras off their viewports (a viewport without a camera isn't drawn), except viewport `keep` and
// the detached window's, which keeps its view.
void clear_extra_views(sCamera* s_cam, int keep) {
    const int detached = vpwin::detached_viewport();
    for (int v = 1; v < kMaxPlayers; v++) {
        if (v == detached || v == keep) continue;
        for (int i = 1; i < kMaxPlayers; i++) {
            if (players[i].cam && s_cam->viewports[v].mpCamera == players[i].cam) {
                s_cam->viewports[v].mpCamera = nullptr;
            }
        }
    }
}

// Player 1's view on the whole screen, the extra views off.
void apply_single_view() {
    sCamera* s_cam = *(sCamera**)sCamera_ptr;
    if (!s_cam) {
        return;
    }
    s_cam->viewports[0].mMode = REGION_FULLSCREEN;
    if (online_hid_main) {
        s_cam->viewports[0].mActive = 1;
        online_hid_main = false;
    }
    show_online_hidden(s_cam);
    clear_extra_views(s_cam, -1);
}

// Viewport 0 shows a player's view: player 1's follow camera, or the boss camera (sMediator +0xD4, uCameraBoss::setup
// 0x4C39E0; it stays player 1's, the others keep their follow cameras). Anything else there is an event camera
// (uIdCamera 0x7495C0, uItemGetCamera, uPowerUpCamera, uGameOverCamera, uMotionCamera ...: their setup puts them on
// viewport 0 through sCamera::setCamera and their end puts the saved camera back).
bool player_view_on_main(const sCamera* s_cam) {
    const void* cam0 = s_cam->viewports[0].mpCamera;
    if (!cam0) {
        return false;
    }
    if (cam0 == players[0].cam) {
        return true;
    }
    const uintptr_t med = *(uintptr_t*)sMediator_ptr;
    return med && cam0 == *(void**)(med + 0xD4);
}

// The split's modes or extra cameras were changed under it: uCameraCtrl::resumeCamera 0x4F7B50 / resetCamera 0x4F7A90
// (portals, the end of an event) set viewport 0 back to the whole screen.
bool layout_broken(const sCamera* s_cam) {
    const int n = (int)Coop::player_num;
    const int detached = detached_player_view();
    if (detached != layout_detached) {   // the window opened, closed or took another view
        return true;
    }
    int modes[kMaxPlayers];
    screen_modes(detached, modes);
    if (s_cam->viewports[0].mMode != (uint8_t)modes[0]) {
        return true;
    }
    for (int i = 1; i < n && i < kMaxPlayers; i++) {
        if (players[i].cam && s_cam->viewports[i].mpCamera != players[i].cam) {
            return true;
        }
    }
    return false;
}

// The split screen follows the game, checked every game tick: split while a player 2-4 has his unit and camera, the
// game isn't paused (the pause menu and its screens draw in view 0), viewport 0 shows a player's view and the free
// camera is off; else player 1's view on the whole screen, so events and cutscenes play full screen. While split, a
// layout the game changed is put back (no Refresh needed after a portal or an event). DebugCam's / PhotoMode's free
// camera (Gameplay Cam off) hides viewport 0 and puts itself full screen in viewport 1, player 2's: the split waits
// until Gameplay Cam is back on.
// Online play (coop::online_view): only this machine's player's view, full screen. Player 1's is viewport 0; another
// player's is their own viewport, with viewport 0 inactive (mActive: not drawn, its camera kept, as the game and the
// simulation read it); the pause menu, events and the free camera bring viewport 0 back, as the split does.
void update_online_view(sCamera* s_cam) {
    const int me = coop::online_view;
    const int n = (int)Coop::player_num;
    coop_hud::split_shown = false;
    for (int i = 0; i < kMaxPlayers; i++) coop_hud::view_scaled[i] = false;
    const bool own_view = me >= 1 && me < n && me < kMaxPlayers && players[me].unit && players[me].cam &&
        !devil4_sdk::is_paused() && player_view_on_main(s_cam) && DebugCam::toggle_gameplay_cam;
    clear_extra_views(s_cam, own_view ? me : -1);
    if (own_view) {
        sCamera_ViewPort& vp = s_cam->viewports[me];
        vp.mpCamera = players[me].cam;
        vp.mMode = REGION_FULLSCREEN;
        vp.mAttr = 0x17;
        vp.mActive = 1;
        s_cam->viewports[0].mActive = 0;
        online_hid_main = true;
        const int detached = vpwin::detached_viewport();
        for (int v = 1; v < kMaxPlayers; v++) {
            if (v != me && v != detached && s_cam->viewports[v].mActive) {
                s_cam->viewports[v].mActive = 0;
                online_hid[v] = true;
            }
        }
    } else {
        s_cam->viewports[0].mMode = REGION_FULLSCREEN;
        if (online_hid_main) {
            s_cam->viewports[0].mActive = 1;
            online_hid_main = false;
        }
        show_online_hidden(s_cam);
    }
}

void update_split() {
    sCamera* s_cam = *(sCamera**)sCamera_ptr;
    if (!s_cam) {
        return;
    }
    if (coop::online_view >= 0) {
        update_online_view(s_cam);
        return;
    }
    if (online_hid_main) {   // the session ended while another player's view was shown
        apply_single_view();
    }
    bool extra = false;
    for (int i = 1; i < (int)Coop::player_num && i < kMaxPlayers; i++) {
        extra |= players[i].unit != 0 && players[i].cam != nullptr;
    }
    const bool want = extra && !devil4_sdk::is_paused() && player_view_on_main(s_cam) && DebugCam::toggle_gameplay_cam;
    if (want) {
        if (!coop_hud::split_shown || layout_broken(s_cam)) {
            apply_viewport_layout(false);
            coop_hud::split_shown = true;
        }
    } else if (coop_hud::split_shown) {
        apply_single_view();
        coop_hud::split_shown = false;
    }
}

// uCameraCtrl::sync 0x4F90B0 writes its fog (sCamera +0x1E0..+0x21C = viewport 0's +0x1B0..+0x1EC: mFogStart / End,
// the plane, the colour ...) into viewport 0 three times, after loading sCamera::mpInstance at 0x4F94F2 and 0x4F985A
// (A1 D4 52 E5 00; the third block at 0x4F9A18 reuses the second load). An extra camera's sync runs in its context,
// so the load is moved to its viewport (sCamera + slot * 0x590): his view had no fog of its own and player 1's
// changed with player 2's room.
constexpr uintptr_t kFogLoad1 = 0x4F94F2;
constexpr uintptr_t kFogLoad2 = 0x4F985A;
uintptr_t jmp_ret_fog1 = 0, jmp_ret_fog2 = 0;

naked_extern void detour_fog1() {
    __asm {
        pushfd
        push ecx
        mov ecx, 0xE552D4
        mov ecx, [ecx]
        mov eax, [coop_context::view_slot]
        cmp eax, 1
        jl own_view
        imul eax, eax, 0x590
        add eax, ecx
        jmp done
    own_view:
        mov eax, ecx
    done:
        pop ecx
        popfd
        jmp dword ptr [jmp_ret_fog1]
    }
}

naked_extern void detour_fog2() {
    __asm {
        pushfd
        push ecx
        mov ecx, 0xE552D4
        mov ecx, [ecx]
        mov eax, [coop_context::view_slot]
        cmp eax, 1
        jl own_view
        imul eax, eax, 0x590
        add eax, ecx
        jmp done
    own_view:
        mov eax, ecx
    done:
        pop ecx
        popfd
        jmp dword ptr [jmp_ret_fog2]
    }
}

void __stdcall setup_cam(void* cam) {
    sCamera* s_cam = *(sCamera**)sCamera_ptr;
    for (int i = 1; i < (int)Coop::player_num; i++) {
        if (cam == players[i].cam) {
            s_cam->viewports[i].mpCamera = cam;
            s_cam->viewports[i].mAttr = 0x17;
            return;
        }
    }
    players[0].cam = (uCameraCtrl*)cam;
    apply_viewport_layout();
}

// True while `unit` is linked in move line `line` and not being deleted. Only pointers are compared until a match, so
// a freed unit is never read.
bool in_line(int line, const void* unit) {
    sUnit* su = devil4_sdk::get_sUnit();
    if (!su || !unit) {
        return false;
    }
    int n = 0;
    for (const cUnit* u = (const cUnit*)su->mMoveLine[line].mTop; u && n < 8192; u = u->mp_next_unit, ++n) {
        if (u == unit) {
            return u->flags.bits.mBeFlag < BEFLAG_PRE_DELETE;
        }
    }
    return false;
}

void drop_viewport_camera(const void* cam) {
    sCamera* s_cam = *(sCamera**)sCamera_ptr;
    if (!s_cam || !cam) {
        return;
    }
    for (int v = 1; v < 8; v++) {
        if (s_cam->viewports[v].mpCamera == cam) {
            s_cam->viewports[v].mpCamera = nullptr;
        }
    }
}

// The game frees units without telling Coop (aRoom::cleanRoom's killUnit frees everything without UATTR_FIX on every
// room change; cutscenes and deaths kill units too): forget the extra players' units that are gone, and take their
// cameras out of sCamera before it draws a freed one.
void check_units() {
    for (int i = 1; i < kMaxPlayers; i++) {
        coop::Player& p = players[i];
        if (p.unit && !in_line(kLinePlayer, (const void*)p.unit)) {
            p.unit = 0;
        }
        if (p.hud && !in_line(kLineHud, p.hud)) {
            p.hud = nullptr;
        }
        if (p.reticle && !in_line(kLineHud, p.reticle)) {
            p.reticle = nullptr;
        }
        if (p.cam && !in_line(kLineExtraCamera, p.cam)) {
            drop_viewport_camera(p.cam);
            p.cam = nullptr;
        }
    }
}

// Rooms. aRoom::setRoom rebuilds every player, and uPlayer::setup 0x7A7A00 starts each from the state the game keeps in
// sMediator for player 1: HP +0x38 (-> +0x15CC) and its max +0x34 (+0x15D0), Devil Trigger +0x40 (+0x1F24) and its
// max +0x3C (+0x1F28), position +0x60 (mPos) and angle +0x70. So players 2-4 arrived with player 1's HP and DT. Their
// own are kept when a room ends and given back once the new room's players are set up, changed by what the room change
// did to player 1's (a door: nothing; a retry or a checkpoint: refilled), so no door / retry / mission start rule is
// needed. They still arrive at player 1's spot.
constexpr uintptr_t kHp = 0x15CC, kHpMax = 0x15D0, kDt = 0x1F24, kDtMax = 0x1F28;
constexpr uintptr_t kParamTbl = 0x1E9C;   // set by uPlayer::setup: the player is set up

struct Carry { bool saved = false; float hp = 0.0f, dt = 0.0f; };
Carry carry[kMaxPlayers];

float& field(uintptr_t pl, uintptr_t off) { return *reinterpret_cast<float*>(pl + off); }
bool set_up(uintptr_t pl) { return pl && *reinterpret_cast<uintptr_t*>(pl + kParamTbl) != 0; }

void save_carry() {
    for (int i = 0; i < kMaxPlayers; i++) {
        carry[i] = Carry{};
        const uintptr_t pl = players[i].unit;
        if (i < (int)Coop::player_num && set_up(pl)) {
            carry[i] = {true, field(pl, kHp), field(pl, kDt)};
        }
    }
    if (test_switch("DMC4_TEST_CARRY_SKEW")) {
        spdlog::info("Coop: carry saved: player 1 {} ({} HP), player 2 {} ({} HP)", carry[0].saved, carry[0].hp,
            carry[1].saved, carry[1].hp);
    }
}

void apply_carry() {
    const uintptr_t p1 = players[0].unit;
    if (!carry[0].saved || !set_up(p1)) {
        return;
    }
    const float d_hp = field(p1, kHp) - carry[0].hp;
    const float d_dt = field(p1, kDt) - carry[0].dt;
    bool waiting = false;
    for (int i = 1; i < kMaxPlayers; i++) {
        const uintptr_t pl = players[i].unit;
        if (!carry[i].saved) continue;
        if (!set_up(pl)) { waiting = true; continue; }
        // at least 1 HP until the death rule (step 6) decides what a downed player does
        field(pl, kHp) = std::clamp(carry[i].hp + d_hp, 1.0f, field(pl, kHpMax));
        field(pl, kDt) = std::clamp(carry[i].dt + d_dt, 0.0f, field(pl, kDtMax));
        carry[i].saved = false;
        if (test_switch("DMC4_TEST_CARRY_SKEW")) {
            spdlog::info("Coop: carry applied: player {} gets {} HP", i + 1, field(pl, kHp));
        }
    }
    if (!waiting) {
        carry[0].saved = false;
    }
}

// Death (the user's rule: down, then up again). The game ends the mission only for player 1: aRoom::move's dead state
// (6, sub_40D120) waits for uPlayer::checkDeadEnd 0x826D90 on mpPlayer, outside every player's update. A player 2-4
// whose death motion has ended (checkDeadEnd: lower action 0x15 finished) stays down revive_delay seconds (game time,
// sDevil4Main +0x68, not while paused), then gets uPlayer::mIsReviveReq (+0x216B), the Gold Orb continue's switch:
// his own update (uPlayer::main 0x7A83FA) refills his HP, clears mIsDead (+0x1E82) and the damage block's dead flag
// and starts the revive action. Once it has, his HP is cut to revive_hp of the max. Enemies leave a dead player alone
// (CoopContext's target pick skips mIsDead).
constexpr uintptr_t kReviveReq = 0x216B;
constexpr uintptr_t kIsDead    = 0x1E82;
constexpr uintptr_t kMain      = 0xE5574C;   // sDevil4Main::mpInstance
constexpr uintptr_t kCheckDeadEnd = 0x826D90; // uPlayer::checkDeadEnd (eax = player, al = ended)

struct Down { float frames = 0.0f; bool reviving = false; };
Down down[kMaxPlayers];

bool dead_end(uintptr_t pl) {
    bool ended = false;
    const uintptr_t fn = kCheckDeadEnd;
    __asm {
        mov eax, pl
        call fn
        mov ended, al
    }
    return ended;
}

void update_revive() {
    const uintptr_t main = *reinterpret_cast<uintptr_t*>(kMain);
    const float dt = (main && !devil4_sdk::is_paused()) ? *reinterpret_cast<float*>(main + 0x68) : 0.0f;
    for (int i = 1; i < kMaxPlayers; i++) {
        Down& d = down[i];
        const uintptr_t pl = players[i].unit;
        if (i >= (int)Coop::player_num || !set_up(pl)) {
            d = Down{};
            continue;
        }
        uint8_t& req = *reinterpret_cast<uint8_t*>(pl + kReviveReq);
        if (d.reviving) {
            if (!req) {   // his update took it: up again with full HP
                field(pl, kHp) = std::max(1.0f, field(pl, kHpMax) * Coop::revive_hp);
                d = Down{};
            }
            continue;
        }
        if (!dead_end(pl)) {
            d.frames = 0.0f;
            continue;
        }
        d.frames += dt;
        if (d.frames >= Coop::revive_delay * 60.0f) {
            req = 1;
            d.reviving = true;
        }
    }
}

// Control. uPlayer::main reads the pad only while uPlayer::mIsInterfaceSetting (+0x1509) is set, and the exception
// inputs while mIsEnableExceptionInput (+0x150A). uPlayer::setup 0x7A7BB9 clears both when sMediator +0xA0 is 1 (a
// mission that opens on a script: M12), and the mission script's player control commands write them on mpPlayer only
// (on 0x44BDC6 / 0x44B339, off 0x44BD93): players 2-4 never got control back. They follow player 1's every tick, so
// they also lose it with him in scripted moments.
constexpr uintptr_t kInterfaceSetting = 0x1509;
constexpr uintptr_t kExceptionInput   = 0x150A;

void sync_control() {
    const uintptr_t p1 = players[0].unit;
    if (!set_up(p1)) {
        return;
    }
    for (int i = 1; i < (int)Coop::player_num && i < kMaxPlayers; i++) {
        const uintptr_t pl = players[i].unit;
        if (!set_up(pl)) continue;
        *reinterpret_cast<uint8_t*>(pl + kInterfaceSetting) = *reinterpret_cast<uint8_t*>(p1 + kInterfaceSetting);
        *reinterpret_cast<uint8_t*>(pl + kExceptionInput) = *reinterpret_cast<uint8_t*>(p1 + kExceptionInput);
    }
}

// The console's tp / tp_player: players 2-4 to player 1's spot (Coop's push moves them apart), done on the game thread.
// The request: -1 none, 0 every player 2-4, 1-3 that one. uPlayer::mPosOld (+0x14A0) goes along, so nothing reads the
// move as a step through the room; the speeds are cleared.
constexpr uintptr_t kTpPos = 0x30, kTpPosOld = 0x14A0, kTpVel = 0xEC0, kTpAcc = 0xED0, kTpMoveVel = 0x1E1C,
                    kTpAddSpd = 0x1E30, kTpIsAddSpeed = 0x1E40;
std::atomic<int> teleport_request{-1};

void apply_teleport() {
    const int which = teleport_request.exchange(-1);
    const uintptr_t p1 = players[0].unit;
    if (which < 0 || !set_up(p1)) {
        return;
    }
    int moved = 0;
    for (int i = 1; i < (int)Coop::player_num && i < kMaxPlayers; i++) {
        const uintptr_t pl = players[i].unit;
        if ((which != 0 && which != i) || !set_up(pl)) continue;
        for (int k = 0; k < 3; k++) {
            field(pl, kTpPos + 4 * k) = field(p1, kTpPos + 4 * k);
            field(pl, kTpPosOld + 4 * k) = field(p1, kTpPos + 4 * k);
            field(pl, kTpVel + 4 * k) = 0.0f;
            field(pl, kTpAcc + 4 * k) = 0.0f;
            field(pl, kTpAddSpd + 4 * k) = 0.0f;
        }
        field(pl, kTpMoveVel) = 0.0f;
        *reinterpret_cast<bool*>(pl + kTpIsAddSpeed) = false;
        ++moved;
    }
    spdlog::info("Coop: moved {} player(s) to player 1", moved);
}

// Players 2-4 arrive on player 1's spot, and the game's body push parts them before the session's first tick, in a
// direction each machine picks for itself (its own frames before the session: 5 degrees on one machine, 29 on the
// other), so frame 0 differed; a resync puts the positions right but not what the push left in the players (the old
// position, the speeds). Before the first save every machine puts them in the same places instead, at rest, around their
// midpoint (the push keeps it): kSessionSpacing apart along player 1's right (uPlayer::facingDirection +0x1210: forward is
// (sin, cos) in x / z), else along his forward, each spot checked against the stage (stage_spot). With no room either
// way they stay 1 cm apart along his right: the same on every machine, so the game's own push (and the walls it meets)
// parts them the same everywhere.
constexpr uintptr_t kFacing = 0x1210;
constexpr float kSessionSpacing = 120.0f;   // the push stops at 100

// `along` cm from `mid` on (ax, az), or false: a wall or an invisible wall in the way at waist height (with 30 cm to
// spare), or no floor under the spot within 100 cm above / 150 below the midpoint. The floor's height comes back in y.
bool stage_spot(const MtVector3& mid, float ax, float az, float along, MtVector3& out) {
    out = mid;
    if (along == 0.0f) {
        return true;
    }
    const float sign = along < 0.0f ? -1.0f : 1.0f, reach = std::fabs(along) + 30.0f;
    MtLineSegment wall_ray{};
    wall_ray.p0 = {mid.x, mid.y + 50.0f, mid.z};
    wall_ray.p1 = {mid.x + ax * sign * reach, mid.y + 50.0f, mid.z + az * sign * reach};
    collision::CollParam walls = collision::line_param(collision::COLL_WALL | collision::COLL_FALLSTOP);
    collision::LineResult hit{};
    if (collision::find_intersection(&walls, &wall_ray, true, &hit)) {
        return false;
    }
    out.x = mid.x + ax * along;
    out.z = mid.z + az * along;
    MtLineSegment down{};
    down.p0 = {out.x, mid.y + 100.0f, out.z};
    down.p1 = {out.x, mid.y - 150.0f, out.z};
    collision::CollParam ground = collision::line_param(collision::COLL_GROUND);
    collision::LineResult floor{};
    if (!collision::find_intersection(&ground, &down, false, &floor)) {
        return false;
    }
    out.y = floor.hitPos.y;
    return true;
}

// What a player read from his pad before the session's first tick: each machine's own pad then, so frame 0 differed
// (stickPastThreshold 1 on one machine, another non-zero value on the other) until the first tick rewrote it from the
// shared input. uPlayer: buttonInputRaw / stickInputRaw +0x1374, stickDirection +0x13C4, inputHold / Press / Release
// +0x140C, stickPastThreshold +0x1424, triggerBigJump / StingerJump +0x1510, tiltForward +0x21CC, tiltBack +0x21E0,
// tiltBackForward +0x27F8, bufferedJump +0x3178.
void clear_input_state(uintptr_t pl) {
    *reinterpret_cast<uint32_t*>(pl + 0x1374) = 0;
    field(pl, 0x13C4) = 0.0f;
    std::memset(reinterpret_cast<void*>(pl + 0x140C), 0, 12);
    *reinterpret_cast<uint8_t*>(pl + 0x1424) = 0;
    *reinterpret_cast<uint16_t*>(pl + 0x1510) = 0;
    *reinterpret_cast<uint8_t*>(pl + 0x21CC) = 0;
    *reinterpret_cast<uint8_t*>(pl + 0x21E0) = 0;
    *reinterpret_cast<uint8_t*>(pl + 0x27F8) = 0;
    *reinterpret_cast<uint8_t*>(pl + 0x3178) = 0;
}

void place_side_by_side() {
    uintptr_t units[kMaxPlayers];
    int n = 0;
    for (int i = 0; i < (int)Coop::player_num && i < kMaxPlayers; i++) {
        if (set_up(players[i].unit)) {
            units[n++] = players[i].unit;
        }
    }
    if (n < 2 || units[0] != players[0].unit) {
        return;
    }
    MtVector3 mid{};
    for (int i = 0; i < n; i++) {
        mid.x += field(units[i], kTpPos) / (float)n;
        mid.y += field(units[i], kTpPos + 4) / (float)n;
        mid.z += field(units[i], kTpPos + 8) / (float)n;
    }
    const float facing = field(units[0], kFacing);
    const float axes[2][2] = {{std::cos(facing), -std::sin(facing)}, {std::sin(facing), std::cos(facing)}};
    MtVector3 spots[kMaxPlayers]{};
    bool placed = false;
    for (const auto& axis : axes) {
        placed = true;
        for (int i = 0; i < n && placed; i++) {
            placed = stage_spot(mid, axis[0], axis[1], ((float)i - (float)(n - 1) * 0.5f) * kSessionSpacing, spots[i]);
        }
        if (placed) {
            break;
        }
    }
    if (!placed) {
        for (int i = 0; i < n; i++) {
            const float along = (float)i - (float)(n - 1) * 0.5f;   // 1 cm apart
            spots[i] = {mid.x + axes[0][0] * along, mid.y, mid.z + axes[0][1] * along};
        }
    }
    for (int i = 0; i < n; i++) {
        const uintptr_t pl = units[i];
        field(pl, kTpPos) = spots[i].x;
        field(pl, kTpPos + 4) = spots[i].y;
        field(pl, kTpPos + 8) = spots[i].z;
        for (int k = 0; k < 3; k++) {
            field(pl, kTpPosOld + 4 * k) = field(pl, kTpPos + 4 * k);
            field(pl, kTpVel + 4 * k) = 0.0f;
            field(pl, kTpAcc + 4 * k) = 0.0f;
            field(pl, kTpAddSpd + 4 * k) = 0.0f;
        }
        field(pl, kTpMoveVel) = 0.0f;
        *reinterpret_cast<bool*>(pl + kTpIsAddSpeed) = false;
        clear_input_state(pl);
    }
    spdlog::info("Coop: {} players placed for the session ({})", n, placed ? "side by side" : "1 cm apart, no room");
}

// The game state's share of the game tick. It runs at the pad tick site, or at frame_hooks' TICK_START while netplay
// runs the ticks: the site runs once per presented frame, and a re-simulated tick has to do this work too.
void coop_sim_tick() {
    apply_teleport();
    check_units();
    update_split();
    apply_carry();
    update_revive();
    sync_control();
    bool extra = false;
    for (int i = 1; i < (int)Coop::player_num && i < kMaxPlayers; i++) {
        extra |= players[i].unit != 0;
    }
    coop_context::game_tick(extra);
    coop_pvp::sim_tick();
}

bool sim_ticked_at_site = false;   // this frame's coop_sim_tick ran at the pad tick site: TICK_START leaves it

void __stdcall coop_game_tick() {
    if (!frame_hooks::ticks_driven()) {
        coop_sim_tick();
        sim_ticked_at_site = true;
    }
    coop_pads::game_tick();
}

void on_tick_start(void*) {
    if (!Coop::mod_enabled) {
        return;
    }
    if (sim_ticked_at_site) {
        sim_ticked_at_site = false;
        return;
    }
    coop_sim_tick();
}

// Once a frame on the game thread, before the pad system moves: unit checks, the coop pads and their rumble.
naked_extern void detour2() {
    __asm {
        cmp byte ptr [Coop::mod_enabled], 1
        jne originalcode
        pushad
        call coop_game_tick
        popad
    originalcode:
        mov ecx, [ebp+0x00010388]
        jmp dword ptr [Coop::jmp_ret2]
    }
}

// Camera setup's viewport step: 1 = handled here (skip the game's viewport 0 assignment).
uint8_t cam_setup_handled = 0;

void __stdcall route_cam_setup(void* cam) {
    cam_setup_handled = 0;
    for (int i = 1; i < (int)Coop::player_num && i < kMaxPlayers; i++) {
        if (cam == players[i].cam) {   // an extra camera: checked first, its setup runs in its own context (mpCamera = itself)
            setup_cam(cam);
            cam_setup_handled = 1;
            return;
        }
    }
    const uintptr_t med = *(uintptr_t*)sMediator_ptr;
    const uintptr_t active = med ? *(uintptr_t*)(med + 0xD0) : 0;
    if (active && active != (uintptr_t)cam) {   // a new camera while another is active: the new main one
        setup_cam(cam);
        cam_setup_handled = 1;
    }
}

// Camera setup (esi = camera): extra cameras take their own viewport.
naked_extern void detour5() {
    __asm {
        cmp byte ptr [Coop::mod_enabled], 1
        jne originalcode
        pushad
        push esi
        call route_cam_setup
        popad
        cmp byte ptr [cam_setup_handled], 1
        jne originalcode
        jmp dword ptr [uCameraCtrl_setup_end]
    originalcode:
        mov ecx, [0x00E552D4]
        mov ecx, [ecx]
        jmp dword ptr [Coop::jmp_ret5]
    }
}

// uInteractiveWater::draw runs once per view. The water's first move 0xAC0E90 builds only vertex phases 0 and 1 and
// sets mTransInitialize (+0x1B4); the next draw takes the first-draw path 0xAC443E and clears it (0xAC4A50), and every
// later draw copies phase 2 (mpVBWaterPhase2[0] +0x154), which exists from the second move. With two views on a room's
// first frame, view 0 clears the flag and view 1 copied from null. That view now skips the water until phase 2 exists.
// ebx = the water. The constructor 0xABF4B0 never clears the phase pointers and counts, so a water made in memory a
// previous one used (the stage left and entered again) held that one's stale pointers and view 1 copied from them
// (memcpy from 0xBF7C0000, size 0xDE00002C, 0xAC295B): the first move clears every phase it doesn't build
// (detour_water_init).
constexpr uintptr_t kWaterFirstDraw = 0xAC443E;
constexpr uintptr_t kWaterDrawEnd   = 0xAC4A57;   // the epilogue: pops edi / esi / ebx, retn 4
uintptr_t water_first_draw = kWaterFirstDraw;
uintptr_t water_draw_end = kWaterDrawEnd;

// uInteractiveWater::move's first pass (esi = the water), after it built phases 0 and 1 of part 0: 0xAC1D39
// `mov byte ptr [esi+1B4h], 1` (mTransInitialize). Clears the other parts' pointers (+0x148, +0x150, +0x154..+0x17B)
// and counts (+0x180, +0x188, +0x18C..+0x1B3) until the next move builds them.
naked_extern void detour_water_init() {
    __asm {
        push edi
        push ecx
        push eax
        xor eax, eax
        mov [esi+0x148], eax
        mov [esi+0x150], eax
        mov [esi+0x180], eax
        mov [esi+0x188], eax
        lea edi, [esi+0x154]
        mov ecx, 10          // 0x154..0x17B
        rep stosd
        lea edi, [esi+0x18C]
        mov ecx, 10          // 0x18C..0x1B3
        rep stosd
        pop eax
        pop ecx
        pop edi
        mov byte ptr [esi+0x1B4], 1
        jmp dword ptr [Coop::jmp_ret_water_init]
    }
}

naked_extern void detour_water() {
    __asm {
        cmp byte ptr [ebx+0x1B4], 0
        jne first_draw
        cmp dword ptr [ebx+0x154], 0
        je no_phase2
        jmp dword ptr [Coop::jmp_ret_water]
    first_draw:
        jmp dword ptr [water_first_draw]
    no_phase2:
        jmp dword ptr [water_draw_end]
    }
}

bool __stdcall context_enter(uintptr_t unit) {
    return coop_context::enter(unit);
}

void __stdcall context_born(uintptr_t unit) {
    coop_context::unit_born(unit);
}

void __stdcall context_leave() {
    coop_context::leave();
}

// Player tints. uDevil4Model::setBaseMapFactor 0x9F7A80 (thiscall, MtVector3*) writes an RGB multiplier into every
// material of one model (+0x30..+0x38; 1 1 1 = as authored; uDevil4Model::setBMF 0x526B60 is the same with the colour
// times its alpha). The boss Dante's dark colouring is this, every frame after his update (uPlayerDanteBoss::
// movePlayerBefore 0x7C04E0): body, head +0x3270, hair +0x4340, coat +0x52C0 and each weapon through its own method
// (uPlWeapon::setBaseMapFactor, vtable +0x150; uPlayer::mWeaponCtrl.mpWeapon[7] +0x1D90). Dante's own code writes 1 1 1
// back during Devil Trigger changes (uPlayerDante::updateChgDevilType), so a tint goes on after every update of the
// player and, for a Nero, of his stand (mpDevilStand +0xCDF8) and its arm (uPlNeroDevil::mpRightHand +0x1374); Dante's
// Devil Trigger coat (+0xCFC0) too. Turning tints off puts 1 1 1 back once.
constexpr uintptr_t kSetBaseMapFactor = 0x9F7A80;
constexpr uintptr_t kWeaponSetBmf     = 0x150;
constexpr uintptr_t kHeadMdl = 0x3270, kHairMdl = 0x4340, kCoatMdl = 0x52C0, kCoatDevilMdl = 0xCFC0;
constexpr uintptr_t kWeapons = 0x1D90, kStand = 0xCDF8, kStandHand = 0x1374;
constexpr uintptr_t kTintPlayerId = 0x1494;   // uPlayer::mPlayerID (0 Dante, 1 Nero)
using BmfFn = void(__fastcall*)(uintptr_t, uintptr_t, const float*);
bool tint_restore = false;   // tints went off: put 1 1 1 back on the next frame

void set_bmf(uintptr_t model, const float* f) {
    if (model) reinterpret_cast<BmfFn>(kSetBaseMapFactor)(model, 0, f);
}

void tint_player(uintptr_t pl, const float* tint) {
    // an own object's own tint (a clone's colour, its Devil Trigger flash: own_object::set_tint) is kept under ours
    float own_tint[3];
    own_object::tint_of(pl, own_tint);
    float combined[3];
    for (int channel = 0; channel < 3; ++channel) combined[channel] = tint[channel] * own_tint[channel];
    const float* f = combined;   // the models (own_object tints these); the weapons below get the co-op tint alone
    set_bmf(pl, f);
    set_bmf(pl + kHeadMdl, f);
    set_bmf(pl + kHairMdl, f);
    set_bmf(pl + kCoatMdl, f);
    // Dante's Devil Trigger coat; on a class's own object (sdk/OwnObject) +0xCFC0 is the collision manager
    if (*(uint32_t*)(pl + kTintPlayerId) == 0 && player_types::has_base_object(pl)) {
        set_bmf(pl + kCoatDevilMdl, f);
    }
    for (int w = 0; w < 7; w++) {
        const uintptr_t weapon = *(uintptr_t*)(pl + kWeapons + 4 * w);
        if (weapon) reinterpret_cast<BmfFn>(*(uintptr_t*)(*(uintptr_t*)weapon + kWeaponSetBmf))(weapon, 0, tint);
    }
}

uintptr_t stand_of(uintptr_t pl) {
    return *(uint32_t*)(pl + kTintPlayerId) == 1 ? *(uintptr_t*)(pl + kStand) : 0;
}

void tint_after_update(uintptr_t unit) {
    if (!coop_tint::enabled || !unit) {
        return;
    }
    for (int i = 0; i < (int)Coop::player_num && i < kMaxPlayers; i++) {
        const uintptr_t pl = players[i].unit;
        if (!pl) continue;
        const float* f = coop_tint::colors[i];
        if (unit == pl) {
            tint_player(pl, f);
            return;
        }
        const uintptr_t stand = stand_of(pl);
        if (stand && unit == stand) {
            set_bmf(stand, f);
            set_bmf(*(uintptr_t*)(stand + kStandHand), f);
            return;
        }
        if (stand && unit == *(uintptr_t*)(stand + kStandHand)) {
            set_bmf(unit, f);
            return;
        }
    }
}

void tint_restore_all() {
    const float one[4] = {1.0f, 1.0f, 1.0f, 0.0f};
    for (int i = 0; i < kMaxPlayers; i++) {
        const uintptr_t pl = players[i].unit;
        if (!pl) continue;
        tint_player(pl, one);
        if (const uintptr_t stand = stand_of(pl)) {
            set_bmf(stand, one);
            set_bmf(*(uintptr_t*)(stand + kStandHand), one);
        }
    }
}

void __stdcall context_leave_tick(uintptr_t unit) {
    coop_hud::after_update(unit);
    tint_after_update(unit);
    coop_context::leave();
}

// sUnit::move's unit init (esi = unit), serial tick (esi), pass 2 (edi) and pass 3 (esi): the unit's update between
// the context swap.
// eax / ecx / edx are free afterwards (the next instruction reloads sDevil4Main); the stdcall helpers keep the rest.
naked_extern void detour_unit_init() {
    __asm {
        cmp byte ptr [Coop::mod_enabled], 1
        jne originalcode
        push esi
        call context_born
        push esi
        call context_enter
        mov eax, [esi]
        mov edx, [eax+0x14]
        mov ecx, esi
        call edx
        call context_leave
        jmp dword ptr [Coop::jmp_ret_unit_init]
    originalcode:
        mov eax, [esi]
        mov edx, [eax+0x14]
        mov ecx, esi
        call edx
        jmp dword ptr [Coop::jmp_ret_unit_init]
    }
}

naked_extern void detour_unit_tick() {
    __asm {
        cmp byte ptr [Coop::mod_enabled], 1
        jne originalcode
        push esi
        call context_enter
        mov edx, [esi]
        mov eax, [edx+0x18]
        mov ecx, esi
        call eax
        push esi
        call context_leave_tick
        jmp dword ptr [Coop::jmp_ret_unit_tick]
    originalcode:
        mov edx, [esi]
        mov eax, [edx+0x18]
        mov ecx, esi
        call eax
        jmp dword ptr [Coop::jmp_ret_unit_tick]
    }
}

naked_extern void detour_unit_pass2() {
    __asm {
        cmp byte ptr [Coop::mod_enabled], 1
        jne originalcode
        push edi
        call context_enter
        mov edx, [edi]
        mov eax, [edx+0x1C]
        mov ecx, edi
        call eax
        call context_leave
        jmp dword ptr [Coop::jmp_ret_unit_pass2]
    originalcode:
        mov edx, [edi]
        mov eax, [edx+0x1C]
        mov ecx, edi
        call eax
        jmp dword ptr [Coop::jmp_ret_unit_pass2]
    }
}

naked_extern void detour_unit_pass3() {
    __asm {
        cmp byte ptr [Coop::mod_enabled], 1
        jne originalcode
        push esi
        call context_enter
        mov eax, [esi]
        mov edx, [eax+0x20]
        mov ecx, esi
        call edx
        call context_leave
        jmp dword ptr [Coop::jmp_ret_unit_pass3]
    originalcode:
        mov eax, [esi]
        mov edx, [eax+0x20]
        mov ecx, esi
        call edx
        jmp dword ptr [Coop::jmp_ret_unit_pass3]
    }
}

// uPlWpRightHand::uCollisionCtrl::grabHitMessage (thiscall, two cCollisionGroup*): the Buster / Snatch hit on an enemy,
// run in the context of the hand's Nero so the enemy's grab starts from that Nero (see CoopContext.hpp).
constexpr uintptr_t kGrabHitMessage = 0x83DFE0;
constexpr uintptr_t kHandClsnToParentPl = 0x1B84;   // uPlWpRightHand::mpParentPl +0x2F34 - clsn +0x13B0
using GrabHitFn = int(__fastcall*)(uintptr_t clsn, uintptr_t edx, void* group, void* target);
GrabHitFn grab_hit_original = nullptr;

int __fastcall grab_hit_message(uintptr_t clsn, uintptr_t edx, void* group, void* target) {
    const uintptr_t owner = *(uintptr_t*)(clsn + kHandClsnToParentPl);
    const bool swapped = Coop::mod_enabled && coop_context::enter_player(owner);
    const int result = grab_hit_original(clsn, edx, group, target);
    if (Coop::mod_enabled) {
        coop_context::note_grab_hit(owner, swapped, target);
    }
    if (swapped) {
        coop_context::leave();
    }
    return result;
}

// uActor::damagePreMessage (edi = the actor hit; stack: attacker group, target group; retn 8): the hit in the context
// of the player it counts for (CoopContext::hit_enter).
constexpr uintptr_t kDamagePreMessage = 0x4A7F30;
uintptr_t damage_pre_original = 0;

bool __stdcall damage_enter(uintptr_t attacker_group, uintptr_t target) {
    return Coop::mod_enabled && coop_context::hit_enter(attacker_group, target);
}

naked_extern void detour_damage_pre() {
    __asm {
        push edi
        push dword ptr [esp+8]
        call damage_enter
        test al, al
        jz plain
        push dword ptr [esp+8]
        push dword ptr [esp+8]
        call dword ptr [damage_pre_original]
        push eax
        call context_leave
        pop eax
        ret 8
    plain:
        jmp dword ptr [damage_pre_original]
    }
}

// uPlayer::setGameSystem 0x7A91C0 (vtable slot 93, run when a player is set up): sMediator::mpPlayer = this, then
// sub_4A5AA0 resets sStylishCount (the style meter). Players 2-4 skip it, or the last one spawned becomes the game's
// player for every mpPlayer read outside CoopContext's swaps (player 1's Snatch took player 2's arm return point, his
// Buster started from player 2) and player 1's style rank is wiped.
constexpr uintptr_t kSetGameSystem = 0x7A91C0;
using SetGameSystemFn = int(__fastcall*)(uintptr_t player, uintptr_t edx);
SetGameSystemFn set_game_system_original = nullptr;

int __fastcall set_game_system(uintptr_t player, uintptr_t edx) {
    if (Coop::mod_enabled) {
        for (int i = 1; i < kMaxPlayers; i++) {
            if (player && players[i].unit == player) {
                return 0;
            }
        }
    }
    return set_game_system_original(player, edx);
}

// uPlayer::updateLockOn (thiscall, returns cLockOnTarget*): players 2-4 pick targets from their own distances and view
// (see CoopContext.hpp, lock_on_begin).
constexpr uintptr_t kUpdateLockOn = 0x820840;
using UpdateLockOnFn = void*(__fastcall*)(uintptr_t player, uintptr_t edx);
UpdateLockOnFn update_lock_on_original = nullptr;

void* __fastcall update_lock_on(uintptr_t player, uintptr_t edx) {
    if (!Coop::mod_enabled) {
        return update_lock_on_original(player, edx);
    }
    coop_context::inter_flags_for(player);
    const bool began = coop_context::lock_on_begin(player);   // first: its restore must come after after_lock_on's
    coop_pvp::before_lock_on(player);
    coop_pvp::prefer_players(player);
    void* result = update_lock_on_original(player, edx);
    coop_pvp::after_lock_on();
    coop_context::lock_on_report(player);
    if (began) {
        coop_context::lock_on_end();
    }
    return result;
}

// uPlayer::updatePtr (thiscall; Nero's 0x7E2B80 and Dante's 0x7B3760 call it; aRoom::updateActor 0x40E0E0 runs every
// actor's in one pass, outside the players' contexts) drops the held lock (mLockOn.pTarget +0x3080) when its target
// fails checkLen or has mIsNoTarget set. Each player's runs with his own lock-on values, as his updateLockOn does: a
// player 2-4's lock on a player (or on an enemy out of player 1's reach) was dropped every frame.
constexpr uintptr_t kUpdatePtr = 0x7A7C20;
using UpdatePtrFn = int(__fastcall*)(uintptr_t player, uintptr_t edx);
UpdatePtrFn update_ptr_original = nullptr;

int __fastcall update_ptr(uintptr_t player, uintptr_t edx) {
    if (!Coop::mod_enabled) {
        return update_ptr_original(player, edx);
    }
    const bool began = coop_context::lock_on_begin(player);
    coop_pvp::before_lock_on(player);
    const int result = update_ptr_original(player, edx);
    coop_pvp::after_lock_on();
    if (began) {
        coop_context::lock_on_end();
    }
    return result;
}

// A character's save data in the mission: sGameState::player_spawn_state -> sub_494B30 copies ONE block of sSave into
// sMediator +0x368, Nero's (sSave +0x1D8, 0x3A dwords) in a Nero mission, Dante's (+0xD8, 0x40 dwords) otherwise, and the
// players read it through uPlayerNero::getCommonSaveData 0x7E2AF0 (vtable +0x1E0 of both: equipped weapon ids, the
// first 0x38 bytes) and getProperSaveData (+0x2D4: Dante 0x7B3700, 0x20 bytes at +0x38, which guns exist; Nero 0x7E2B30,
// 7 bytes at +0x38). A Dante player 2 in a Nero mission got Nero's ids and gun flags, and uPlayer::cWeaponCtrl::
// setShortEnable 0x7A5630 called a gun he never created (null, 0x7A5653). Players 2-4 of the other character read their
// own block of sSave instead (same layout: the mission block is a plain copy).
constexpr uintptr_t kSave = 0xE558C8;   // sSave::mpInstance
constexpr uintptr_t kSaveDante = 0xD8, kSaveNero = 0x1D8;
constexpr uintptr_t kPlayerID = 0x1494;  // uPlayer::mPlayerID (0 Dante, 1 Nero)

const uint8_t* own_save_block(uintptr_t player) {
    if (!Coop::mod_enabled || player_info::index_of(player) < 1 || !players[0].unit) {
        return nullptr;
    }
    const uint32_t id = *(uint32_t*)(player + kPlayerID);
    if (id == *(uint32_t*)(players[0].unit + kPlayerID) || id > 1) {
        return nullptr;   // player 1's character: the mission block is his
    }
    const uintptr_t save = *(uintptr_t*)kSave;
    return save ? (const uint8_t*)(save + (id == 0 ? kSaveDante : kSaveNero)) : nullptr;
}

using SaveDataFn = void*(__fastcall*)(uintptr_t player, uintptr_t edx, void* dst);
SaveDataFn common_save_original = nullptr, dante_save_original = nullptr, nero_save_original = nullptr;

void* __fastcall common_save_data(uintptr_t player, uintptr_t edx, void* dst) {
    if (const uint8_t* block = own_save_block(player)) {
        std::memcpy(dst, block, 0x38);
        return dst;
    }
    return common_save_original(player, edx, dst);
}

void* __fastcall dante_save_data(uintptr_t player, uintptr_t edx, void* dst) {
    if (const uint8_t* block = own_save_block(player)) {
        std::memcpy(dst, block + 0x38, 0x20);
        return dst;
    }
    return dante_save_original(player, edx, dst);
}

void* __fastcall nero_save_data(uintptr_t player, uintptr_t edx, void* dst) {
    if (const uint8_t* block = own_save_block(player)) {
        std::memcpy(dst, block + 0x38, 7);
        return dst;
    }
    return nero_save_original(player, edx, dst);
}

// sCamera::isDispSphere (edi = MtSphere, esi = sCamera, result in al): in a player 2-4's context, their viewport.
constexpr uintptr_t kIsDispSphere = 0x8EE300;
uintptr_t disp_sphere_original = 0;

// Under netplay's simulated ticks (coop_context::fixed_views, on that thread only: the render jobs keep the viewports)
// player 1's context too gets their camera's own view. 2 = the game's own test.
int __stdcall disp_sphere_for_view(const void* camera_system, const float* sphere) {
    if (coop_context::in_fixed_views() || coop_context::view_slot >= 1) {
        return coop_context::sphere_in_viewport(camera_system, coop_context::view_slot, sphere) ? 1 : 0;
    }
    return 2;
}

naked_extern void detour_disp_sphere() {
    __asm {
        push edi
        push esi
        call disp_sphere_for_view
        cmp eax, 2
        je originalcode
        ret
    originalcode:
        jmp dword ptr [disp_sphere_original]
    }
}

bool __stdcall pad_update_fallback(cPeripheral* peripheral) {
    return coop_pads::update_peripheral(peripheral);
}

// Enemy step off the other players, through the shared enemy-step hook (sdk/EnemyStep.hpp: the game looks for step
// targets among the enemies only, and measures from sMediator::mpPlayer): a co-op player steps off another player's
// chest, measured from the jumper.
uintptr_t coop_step_target(uintptr_t jumper) {
    if (!Coop::mod_enabled) {
        return 0;
    }
    bool jumper_is_player = false;
    for (int i = 0; i < (int)Coop::player_num && i < kMaxPlayers; i++) {
        if (players[i].unit == jumper) jumper_is_player = true;
    }
    if (!jumper_is_player) {
        return 0;
    }
    for (int i = 0; i < (int)Coop::player_num && i < kMaxPlayers; i++) {
        const uintptr_t pl = players[i].unit;
        if (pl && pl != jumper && enemy_step::in_reach(jumper, pl)) {
            return pl;
        }
    }
    return 0;
}

// players 2-4's characters by name from the config (coop_pN_character), resolved when the character registers (a plugin
// character's plugin loads after this config is read)
std::string g_config_character[kMaxPlayers];
void resolve_config_characters(int) {
    for (int i = 1; i < kMaxPlayers; i++) {
        if (g_config_character[i].empty()) continue;
        const int character = player_types::find(g_config_character[i].c_str());
        if (character >= 0) {
            players[i].character = character;
            g_config_character[i].clear();
        }
    }
}
const char* kPadNames[] = {"XInput 1", "XInput 2", "XInput 3", "XInput 4"};
const char* kP1PadNames[] = {"Game's pad", "XInput 1", "XInput 2", "XInput 3", "XInput 4"};

} // namespace

void coop::place_for_session() {
    place_side_by_side();
}

void coop::forget_carry() {
    if (test_switch("DMC4_TEST_CARRY_SKEW")) {
        spdlog::info("Coop: the run starts, carry {}", test_switch("DMC4_TEST_KEEP_CARRY") ? "kept" : "forgotten");
    }
    if (test_switch("DMC4_TEST_KEEP_CARRY")) {
        return;   // test switch: the carry stays (the A / B of DMC4_TEST_CARRY_SKEW)
    }
    for (Carry& c : carry) {
        c = Carry{};
    }
}

void Coop::toggle(bool enable) {
    if (enable) {
        devil4_sdk::get_stuff_from_files((MtDTI*)0x00EAD4A0, "rom\\player\\uPlayerNero",
                                        MODE_ASYNC | MODE_USECACHE | MODE_QUALITY_HIGHEST);
        devil4_sdk::get_stuff_from_files((MtDTI*)0x00EAD4A0, "rom\\player\\uPlayerDante",
                                        MODE_ASYNC | MODE_USECACHE | MODE_QUALITY_HIGHEST);
        install_patch_offset(0xDE86, patch1, "\xEB\x13", 2); // no pause on a pad disconnect
    } else {
        patch1.reset();
        apply_single_view();
        coop_hud::split_shown = false;
        coop_pads::stop_all();
        coop_diag::release();   // Coop's game tick no longer runs: put the lines' threading back now
    }
    CharSwitcher::blocked = enable; // it swaps the game's player too: CharSwitcher turns itself off on its next frame
}

std::optional<std::string> Coop::on_initialize() {
    // rollback netplay: the players' units (and their cameras, cockpits), HP carry and revive timers go with the frames
    rollback::add_range("Coop players", coop::players, sizeof coop::players);
    rollback::add_range("Coop carry", carry, sizeof carry);
    rollback::add_range("Coop down", down, sizeof down);
    coop_context::register_rollback();
    frame_hooks::add(frame_hooks::TICK_START, &on_tick_start, nullptr, "Coop");
    if (!coop_pads::init()) {
        spdlog::warn("Coop: no XInput DLL, players 2-4 have no pad\n");
    }
    struct Site { uintptr_t addr; std::unique_ptr<FunctionHook>* hook; void* detour; uintptr_t* ret; int len; const char* what; };
    const Site sites[] = {
        {coop_pads::kTickSite, &hook2, (void*)&detour2, &jmp_ret2, 6, "pad tick"},
        {0x4F75DA, &hook5, (void*)&detour5, &jmp_ret5, 6, "camera setup"},
        {coop_pads::kKbMergeSite, &hook_kb_merge, (void*)&coop_pads::detour_kb_merge, &coop_pads::ret_kb_merge, 6, "keyboard merge"},
        {coop_pads::kKbExceedSite, &hook_kb_exceed, (void*)&coop_pads::detour_kb_exceed, &coop_pads::ret_kb_exceed, 6, "keyboard Exceed"},
        {coop_pads::kVibSite, &hook_vib, (void*)&coop_pads::detour_vib, &coop_pads::ret_vib, 10, "rumble"},
        {coop_pads::kKbCamSiteX, &hook_kb_cam_x, (void*)&coop_pads::detour_kb_cam_x, &coop_pads::ret_kb_cam_x, 6, "camera keys X"},
        {coop_pads::kKbCamSiteY, &hook_kb_cam_y, (void*)&coop_pads::detour_kb_cam_y, &coop_pads::ret_kb_cam_y, 6, "camera keys Y"},
        {coop_pads::kKbCamSiteY2, &hook_kb_cam_y2, (void*)&coop_pads::detour_kb_cam_y2, &coop_pads::ret_kb_cam_y2, 6, "camera keys Y 2"},
        {coop_pads::kVibStopSite, &hook_vib_stop, (void*)&coop_pads::detour_vib_stop, &coop_pads::ret_vib_stop, 6, "rumble stop"},
        {0xAC205B, &hook_water, (void*)&detour_water, &jmp_ret_water, 13, "water draw per view"},
        {0xAC1D39, &hook_water_init, (void*)&detour_water_init, &jmp_ret_water_init, 7, "water first move"},
        {kFogLoad1, &hook_fog1, (void*)&detour_fog1, &jmp_ret_fog1, 5, "fog per view 1"},
        {kFogLoad2, &hook_fog2, (void*)&detour_fog2, &jmp_ret_fog2, 5, "fog per view 2"},
        {0x8DC324, &hook_unit_init, (void*)&detour_unit_init, &jmp_ret_unit_init, 9, "unit init context"},
        {0x8DC39C, &hook_unit_tick, (void*)&detour_unit_tick, &jmp_ret_unit_tick, 9, "unit tick context"},
        {0x8DC44B, &hook_unit_pass2, (void*)&detour_unit_pass2, &jmp_ret_unit_pass2, 9, "unit pass 2 context"},
        {0x8DC4C4, &hook_unit_pass3, (void*)&detour_unit_pass3, &jmp_ret_unit_pass3, 9, "unit pass 3 context"},
    };
    for (const Site& s : sites) {
        if (!install_hook_absolute(s.addr, *s.hook, s.detour, s.ret, s.len)) {
            spdlog::error("Failed to init Coop ({})\n", s.what);
            return std::string("Failed to init Coop: ") + s.what;
        }
    }
    if (!enemy_step::hook_installed) {   // one installer: BossDante uses the same hook
        if (!install_hook_absolute(enemy_step::kSite, hook_em_step, &enemy_step::detour, &enemy_step::jmp_ret, 5)) {
            spdlog::error("Failed to init Coop (enemy step off players)\n");
            return "Failed to init Coop: enemy step off players";
        }
        enemy_step::hook_installed = true;
    }
    enemy_step::add_target_source(&coop_step_target);
    hook_grab_hit = std::make_unique<FunctionHook>(kGrabHitMessage, (uintptr_t)&grab_hit_message);
    if (!hook_grab_hit->create()) {
        spdlog::error("Failed to init Coop (grab hit context)\n");
        return "Failed to init Coop: grab hit context";
    }
    grab_hit_original = hook_grab_hit->get_original<std::remove_pointer_t<GrabHitFn>>();
    hook_damage_pre = std::make_unique<FunctionHook>(kDamagePreMessage, (uintptr_t)&detour_damage_pre);
    if (!hook_damage_pre->create()) {
        spdlog::error("Failed to init Coop (hit context)\n");
        return "Failed to init Coop: hit context";
    }
    damage_pre_original = hook_damage_pre->get_original();
    hook_set_game_system = std::make_unique<FunctionHook>(kSetGameSystem, (uintptr_t)&set_game_system);
    if (!hook_set_game_system->create()) {
        spdlog::error("Failed to init Coop (setGameSystem)\n");
        return "Failed to init Coop: setGameSystem";
    }
    set_game_system_original = hook_set_game_system->get_original<std::remove_pointer_t<SetGameSystemFn>>();
    hook_lock_on = std::make_unique<FunctionHook>(kUpdateLockOn, (uintptr_t)&update_lock_on);
    if (!hook_lock_on->create()) {
        spdlog::error("Failed to init Coop (lock-on)\n");
        return "Failed to init Coop: lock-on";
    }
    update_lock_on_original = hook_lock_on->get_original<std::remove_pointer_t<UpdateLockOnFn>>();
    hook_update_ptr = std::make_unique<FunctionHook>(kUpdatePtr, (uintptr_t)&update_ptr);
    if (!hook_update_ptr->create()) {
        spdlog::error("Failed to init Coop (updatePtr)\n");
        return "Failed to init Coop: lock-on (updatePtr)";
    }
    update_ptr_original = hook_update_ptr->get_original<std::remove_pointer_t<UpdatePtrFn>>();
    hook_disp_sphere = std::make_unique<FunctionHook>(kIsDispSphere, (uintptr_t)&detour_disp_sphere);
    if (!hook_disp_sphere->create()) {
        spdlog::error("Failed to init Coop (isDispSphere)\n");
        return "Failed to init Coop: isDispSphere";
    }
    disp_sphere_original = hook_disp_sphere->get_original();
    struct TrampolineSite { uintptr_t addr; std::unique_ptr<FunctionHook>* hook; void* detour; SaveDataFn* original; const char* what; };
    const TrampolineSite save_sites[] = {
        {0x7E2AF0, &hook_common_save, (void*)&common_save_data, &common_save_original, "getCommonSaveData"},
        {0x7B3700, &hook_dante_save, (void*)&dante_save_data, &dante_save_original, "Dante getProperSaveData"},
        {0x7E2B30, &hook_nero_save, (void*)&nero_save_data, &nero_save_original, "Nero getProperSaveData"},
    };
    for (const TrampolineSite& s : save_sites) {
        *s.hook = std::make_unique<FunctionHook>(s.addr, (uintptr_t)s.detour);
        if (!(*s.hook)->create()) {
            spdlog::error("Failed to init Coop ({})\n", s.what);
            return std::string("Failed to init Coop: ") + s.what;
        }
        *s.original = (*s.hook)->get_original<std::remove_pointer_t<SaveDataFn>>();
    }
    if (auto err = coop_hud::install()) {
        spdlog::error("{}\n", *err);
        return err;
    }
    if (auto err = coop_pvp::install()) {
        spdlog::error("Coop: {}", *err);
        return err;
    }
    Macro::set_pad_update_fallback(&pad_update_fallback);
    console->system().RegisterCommand("tp", "Co-op: move players 2-4 to player 1", []() {
        teleport_request = 0;
    });
    console->system().RegisterCommand("tp_player", "Co-op: move one player (2-4) to player 1", [](int value) {
        if (value >= 2 && value <= kMaxPlayers) {
            teleport_request = value - 1;
        } else {
            spdlog::error("tp_player: a player number from 2 to {}", kMaxPlayers);
        }
    }, csys::Arg<int>("2-4"));
    return Mod::on_initialize();
}

// Test switch DMC4_TEST_PVP: local co-op with PvP hits for the run, switched on once the game is up (the cfg keeps its
// PvP value; co-op's mode is never saved).
namespace {
bool g_test_pvp = false;
bool g_test_pvp_done = false;
bool g_cfg_pvp_hits = false;   // the cfg's value while the test switch holds PvP hits on
} // namespace

void Coop::on_frame(fmilliseconds& dt) {
    if (g_test_pvp && !g_test_pvp_done && devil4_sdk::get_sMediator()) {
        g_test_pvp_done = true;
        if (!mod_enabled && !coop_online::online()) {
            mod_enabled = true;
            toggle(true);
        }
    }
    coop_diag::on_frame(dt.count());
    if (tint_restore) {
        tint_restore = false;
        tint_restore_all();
    }
    coop_pvp::tick();   // also with Coop off: takes the players' lock-on targets and the em_dante rows out
}

void Coop::on_gui_frame(int display) {
    if (display != DISPLAY_SYSTEM_A) {
        return;
    }
    ImGui::PushID("Coop");
    int mode = coop_online::online() ? 2 : (mod_enabled ? 1 : 0);
    const char* modes[] = {_("Off"), _("Local"), _("Online")};
    ImGui::SetNextItemWidth(sameLineItemWidth);
    if (ImGui::Combo(_("Co-op"), &mode, modes, IM_ARRAYSIZE(modes))) {
        coop_online::set_online(mode == 2);
        const bool on = mode != 0;
        if (on != mod_enabled) {
            mod_enabled = on;
            toggle(on);
        }
    }
    ImGui::SameLine();
    help_marker(_("Local: split screen on this machine, a pad per player. Online: each player on their own machine "
                  "(rollback netplay); player 1 hosts and decides the players and the rules. The extra players spawn "
                  "when the next stage starts"));
    if (mode == 0) {
        ImGui::PopID();
        return;
    }
    const bool online = mode == 2;
    const bool from_host = coop_online::rules_from_host();
    const int me = online ? coop_online::local_player() : -1;

    ImGui::Indent(lineIndent);
    if (online) {
        ImGui::BeginDisabled();
    }
    ImGui::SetNextItemWidth(sameLineItemWidth / 2.0f);
    ImGui::SliderInt(_("Players"), (int*)&player_num, 2, kMaxPlayers);
    if (online) {
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    help_marker(online ? _("Everyone who joined the host (the lobby counts them)")
                       : _("How many players, including you. Change it before the stage starts"));

    for (int i = 0; i < (int)player_num; i++) {
        ImGui::PushID(i);
        ImGui::Text(_("Player %d"), i + 1);
        const bool own = !online || i == me;   // local: every row; online: this machine's player
        if (i > 0) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(sameLineItemWidth);
            if (!own) {
                ImGui::BeginDisabled();
            }
            const char* current = player_types::name(players[i].character);
            if (ImGui::BeginCombo(_("Character"), current ? current : "?")) {
                for (int character = 0; character < player_types::count(); ++character) {
                    if (ImGui::Selectable(player_types::name(character), character == players[i].character)) {
                        players[i].character = character;
                        g_config_character[i].clear();
                    }
                }
                ImGui::EndCombo();
            }
            if (!own) {
                ImGui::EndDisabled();
            }
            ImGui::SameLine();
            help_marker(online ? _("Who this player spawns as, at the next stage start. Each player picks their own")
                               : _("Who this player spawns as, at the next stage start"));
        }
        if (own) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(sameLineItemWidth / 1.5f);
            if (i > 0) {
                ImGui::Combo(_("Pad"), &players[i].xinput, kPadNames, IM_ARRAYSIZE(kPadNames));
                ImGui::SameLine();
                help_marker(_("The XInput controller this player uses"));
            } else {
                int p1_pad = players[0].xinput + 1;
                if (ImGui::Combo(_("Pad"), &p1_pad, kP1PadNames, IM_ARRAYSIZE(kP1PadNames))) {
                    players[0].xinput = p1_pad - 1;
                    coop_pads::stop_all();
                }
                ImGui::SameLine();
                help_marker(_("Game's pad: player 1 plays on whatever the game reads (its own controller settings). An "
                              "XInput pad: player 1 uses that controller like the other players, with their own button "
                              "layout below and rumble on it. Menus still follow the game's pad"));
            }
            ImGui::SameLine();
            ImGui::TextUnformatted(online ? _("this machine") : coop_pads::connected(i) ? _("connected") : _("no pad"));
            if (coop_pads::uses_stand_in(i)) {
                ImGui::Indent(lineIndent);
                coop_pads::draw_bindings(i);
                ImGui::Unindent(lineIndent);
            }
        } else {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", coop_online::player_status(i));
        }
        ImGui::PopID();
    }

    if (!online) {
        int owner = coop_pads::keyboard_owner + 1;
        const char* owners[] = {"Nobody", "Player 1", "Player 2", "Player 3", "Player 4"};
        ImGui::SetNextItemWidth(sameLineItemWidth);
        if (ImGui::Combo(_("Keyboard"), &owner, owners, (int)player_num + 1)) {
            coop_pads::set_keyboard_owner(owner - 1);
        }
        ImGui::SameLine();
        help_marker(_("Which player the keyboard controls (buttons, movement keys, Exceed key). The others ignore it"));
        ImGui::SameLine(sameLineWidth + lineIndent);
        if (ImGui::Checkbox(_("Rumble for players 2-4"), &coop_pads::rumble) && !coop_pads::rumble) {
            coop_pads::stop_all();
        }
        ImGui::SameLine();
        help_marker(_("Players 2-4 feel their own hits on their own pad. Player 1's rumble is the game's"));
    }

    const bool run_fixed = coop_online::rules_fixed();
    if (from_host || run_fixed) {
        ImGui::BeginDisabled();
    }
    ImGui::Checkbox(_("Players push each other"), &coop_pvp::push);
    ImGui::SameLine();
    help_marker(_("Players' bodies collide and push each other apart, as an enemy and a player do (not while one is held by "
                  "a grab). Off: they pass through each other, as the game alone would"));
    if (ImGui::Checkbox(_("PvP hits"), &coop_pvp::hits)) {
        coop_pvp::retry();
    }
    ImGui::SameLine();
    help_marker(_("Players' attacks and shots hit the other players (never their own player), and Nero's Snatch and "
                  "Buster grab them while they're stunned (hit, launched or blown away; the generic reactions of the "
                  "Dante boss fight). Enemies still hit everyone as usual. Players can lock on to each other"));
    if (coop_pvp::hits) {
        ImGui::Indent(lineIndent);
        ImGui::Checkbox(_("Lock on to players first"), &coop_pvp::players_first);
        ImGui::SameLine();
        help_marker(_("While another player is in reach and in your view, lock-on picks a player and skips the enemies. "
                      "Off: players and enemies are picked alike, the nearest first"));
        ImGui::Checkbox(_("Hitting players fills Devil Trigger"), &coop_pvp::dt_from_players);
        ImGui::SameLine();
        help_marker(_("A hit on another player gives the attacker the attack's Devil Trigger, as a hit on an enemy does "
                      "(not while the attacker is in Devil Trigger). Off: hitting players gives none, as the game alone "
                      "would"));
        ImGui::Unindent(lineIndent);
    }
    if (from_host || run_fixed) {
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled(from_host ? _("(player 1's)") : _("(fixed during the run)"));
        ImGui::SameLine();
        help_marker(from_host ? _("Online, the host's rules: every machine simulates every player, so they play by the same")
                              : _("Online, the rules can't change during a run played together: every machine would take "
                                  "the change on another frame. Change them in the Mission Menu"));
    }
    if (coop_pvp::hits && !coop_pvp::grabs_ready()) {
        ImGui::SameLine();
        ImGui::TextDisabled(_("(grabs off)"));
        ImGui::SameLine();
        help_marker(_("Grabbing players needs the Dante boss fight's Buster motions, read from nativePC\\rom\\enemy\\"
                      "em_dante.arc while PvP hits is on. They didn't load"));
        const char* why = coop_pvp::grabs_error();
        if (why && *why) {
            ImGui::TextDisabled("%s", why);
        }
    }

    if (ImGui::Checkbox(_("Tint players"), &coop_tint::enabled) && !coop_tint::enabled) {
        tint_restore = true;
    }
    ImGui::SameLine();
    help_marker(_("Each player's character, weapons and (Nero) Devil Trigger stand get that player's colour, so two of "
                  "the same character can be told apart. White = as the game draws it. Only on this machine's screen"));
    if (coop_tint::enabled) {
        ImGui::Indent(lineIndent);
        for (int i = 0; i < (int)player_num && i < kMaxPlayers; i++) {
            ImGui::PushID(100 + i);
            char label[32];
            std::snprintf(label, sizeof(label), "Player %d", i + 1);
            ImGui::ColorEdit3(label, coop_tint::colors[i], ImGuiColorEditFlags_NoInputs);
            ImGui::SameLine();
            help_marker(_("Multiplies this player's colours: white leaves them as they are, red (1, 0.6, 0.6) reddens"));
            ImGui::PopID();
        }
        ImGui::Unindent(lineIndent);
    }

    if (coop::online_view < 0) {   // online, each machine shows its own player's view (update_online_view)
        if (ImGui::Button(_("Refresh cameras"))) {
            apply_viewport_layout();
            coop_hud::split_shown = true;
        }
        ImGui::SameLine();
        help_marker(_("Give every camera its viewport again, after a camera event took the screen back"));
    }

    if (online) {
        ImGui::Separator();
        coop_online::draw_panel();
    }

    if (ImGui::TreeNode(_("Diagnostics"))) {
        if (ImGui::Checkbox(_("Serial context lines"), &coop_diag::serial_lines)) {
            coop_diag::set_serial(coop_diag::serial_lines);
        }
        ImGui::SameLine();
        help_marker(_("Runs the player, stand, enemy, camera and HUD move lines one unit at a time instead of on the job "
                      "threads (on by default). They run that way anyway while players 2-4 are in the room: the players' "
                      "cameras, lock-on and grabs need it. Off only to compare frame times"));
        ImGui::Text(_("Lines serial now: %s, context swaps last frame: %u"), coop_diag::serial_now() ? _("yes") : _("no"),
                    coop_context::swaps_last_frame());
        coop_context::draw_diag();
        coop_pvp::draw_grab_diag();
        coop_hud::draw_diag();
        coop_diag::draw();
        ImGui::TreePop();
    }
    ImGui::Unindent(lineIndent);
    ImGui::PopID();
}

void Coop::on_stage_start() {
    if (!mod_enabled) {
        return;
    }
    sUnit* s_unit = devil4_sdk::get_sUnit();
    coop::Player& main_pl = players[0];
    main_pl.unit = (uintptr_t)s_unit->mMoveLine[kLinePlayer].mTop;
    main_pl.cam = (uCameraCtrl*)s_unit->mMoveLine[kLineCamera].mTop;
    main_pl.hud = s_unit->mMoveLine[kLineHud].mTop;
    if (main_pl.hud) {
        ((cUnit*)main_pl.hud)->flags.bits.mTransView = 1;
    }
    if (main_pl.unit) {
        *reinterpret_cast<uint8_t*>(main_pl.unit + coop::kControlNumber) = 0;
    }
    if (coop_online::online() && !coop_online::session_armed()) {
        return;   // online, a stage the host didn't start for everyone: single player (the others come with a session)
    }
    for (int i = 1; i < (int)player_num; i++) {
        spawn_player(players[i].character, i);
        players[i].cam = make_cam();
    }
}

void Coop::on_stage_end() {
    save_carry();   // the players are still alive here
    // test switch DMC4_TEST_CARRY_SKEW=<hp>: players 2-4's kept HP lowered by it on this machine, as when its run ended at
    // another moment than the others'
    if (const char* skew = test_switch("DMC4_TEST_CARRY_SKEW")) {
        for (int i = 1; i < kMaxPlayers; i++) {
            if (carry[i].saved) {
                carry[i].hp -= (float)std::atof(skew);
                spdlog::info("Coop: test carry skew, player {} keeps {} HP", i + 1, carry[i].hp);
            }
        }
    }
    coop_pvp::stage_end();
    // aRoom::cleanRoom is about to free the extra cameras: sCamera must not keep them. The screens after the mission
    // (results, shop) draw in view 0, which goes back to the whole screen.
    apply_single_view();
    coop_hud::split_shown = false;
    for (int i = 1; i < kMaxPlayers; i++) {
        drop_viewport_camera(players[i].cam);
    }
    for (int i = 0; i < kMaxPlayers; i++) {
        players[i].unit = 0;
        players[i].cam = nullptr;
        players[i].hud = nullptr;
        players[i].reticle = nullptr;
    }
    coop_context::reset();
    coop_pads::stop_all();
}

void Coop::on_config_load(const utility::Config& cfg) {
    player_num = (unsigned)std::clamp(cfg.get<int>("coop_players").value_or(2), 2, kMaxPlayers);
    players[0].xinput = std::clamp(cfg.get<int>("coop_p1_pad").value_or(-1), -1, 3);
    for (int b = 0; b < coop_pads::kButtons; b++) {
        const int v = cfg.get<int>("coop_p1_button" + std::to_string(b)).value_or(b);
        coop_pads::remap[0][b] = std::clamp(v, -1, coop_pads::kButtons - 1);
    }
    for (int i = 1; i < kMaxPlayers; i++) {
        const std::string n = std::to_string(i + 1);
        const std::string picked = cfg.get("coop_p" + n + "_character").value_or("0");
        players[i].character = player_types::kNero;
        if (picked == "0" || picked == "1") {
            players[i].character = picked == "1" ? player_types::kDante : player_types::kNero;
            g_config_character[i].clear();
        } else {
            g_config_character[i] = picked;
        }
        players[i].xinput = std::clamp(cfg.get<int>("coop_p" + n + "_pad").value_or(i), 0, 3);
        for (int b = 0; b < coop_pads::kButtons; b++) {
            const int v = cfg.get<int>("coop_p" + n + "_button" + std::to_string(b)).value_or(b);
            coop_pads::remap[i][b] = std::clamp(v, -1, coop_pads::kButtons - 1);
        }
    }
    // test switch DMC4_TEST_COOP_P2=<character>: player 2's character for the run (a name, as coop_p2_character), with
    // DMC4_TEST_PVP turning local co-op on; the cfg keeps its own
    if (const char* test_character = test_switch("DMC4_TEST_COOP_P2")) g_config_character[1] = test_character;
    static bool listening = false;
    if (!listening) {
        listening = true;
        player_types::on_added(&resolve_config_characters);
    }
    resolve_config_characters(-1);
    coop_pads::set_keyboard_owner(std::clamp(cfg.get<int>("coop_keyboard").value_or(0), -1, kMaxPlayers - 1));
    coop_pads::rumble = cfg.get<bool>("coop_rumble").value_or(true);
    coop_pvp::hits = cfg.get<bool>("coop_pvp_hits").value_or(cfg.get<bool>("FriendlyFire").value_or(false));
    coop_tint::enabled = cfg.get<bool>("coop_tint").value_or(false);
    for (int i = 0; i < kMaxPlayers; i++) {
        const std::string n = std::to_string(i + 1);
        coop_tint::colors[i][0] = std::clamp(cfg.get<float>("coop_tint_p" + n + "_r").value_or(coop_tint::colors[i][0]), 0.0f, 2.0f);
        coop_tint::colors[i][1] = std::clamp(cfg.get<float>("coop_tint_p" + n + "_g").value_or(coop_tint::colors[i][1]), 0.0f, 2.0f);
        coop_tint::colors[i][2] = std::clamp(cfg.get<float>("coop_tint_p" + n + "_b").value_or(coop_tint::colors[i][2]), 0.0f, 2.0f);
    }
    coop_pvp::push = cfg.get<bool>("coop_push").value_or(true);
    coop_pvp::players_first = cfg.get<bool>("coop_pvp_players_first").value_or(true);
    coop_pvp::dt_from_players = cfg.get<bool>("coop_pvp_dt_from_players").value_or(true);
    g_cfg_pvp_hits = coop_pvp::hits;
    if (test_switch("DMC4_TEST_PVP")) {
        g_test_pvp = true;
        coop_pvp::hits = true;
    }
}

void Coop::on_config_save(utility::Config& cfg) {
    cfg.set<int>("coop_players", (int)player_num);
    cfg.set<int>("coop_p1_pad", players[0].xinput);
    for (int b = 0; b < coop_pads::kButtons; b++) {
        cfg.set<int>("coop_p1_button" + std::to_string(b), coop_pads::remap[0][b]);
    }
    for (int i = 1; i < kMaxPlayers; i++) {
        const std::string n = std::to_string(i + 1);
        const char* name = player_types::name(players[i].character);
        // a name not registered this run (its plugin is off) is kept as it was read
        cfg.set("coop_p" + n + "_character", !g_config_character[i].empty() ? g_config_character[i] : std::string(name ? name : "Nero"));
        cfg.set<int>("coop_p" + n + "_pad", players[i].xinput);
        for (int b = 0; b < coop_pads::kButtons; b++) {
            cfg.set<int>("coop_p" + n + "_button" + std::to_string(b), coop_pads::remap[i][b]);
        }
    }
    cfg.set<int>("coop_keyboard", coop_pads::keyboard_owner);
    cfg.set<bool>("coop_rumble", coop_pads::rumble);
    cfg.set<bool>("coop_pvp_hits", g_test_pvp ? g_cfg_pvp_hits : coop_pvp::hits);
    cfg.set<bool>("coop_tint", coop_tint::enabled);
    for (int i = 0; i < kMaxPlayers; i++) {
        const std::string n = std::to_string(i + 1);
        cfg.set<float>("coop_tint_p" + n + "_r", coop_tint::colors[i][0]);
        cfg.set<float>("coop_tint_p" + n + "_g", coop_tint::colors[i][1]);
        cfg.set<float>("coop_tint_p" + n + "_b", coop_tint::colors[i][2]);
    }
    cfg.set<bool>("coop_push", coop_pvp::push);
    cfg.set<bool>("coop_pvp_players_first", coop_pvp::players_first);
    cfg.set<bool>("coop_pvp_dt_from_players", coop_pvp::dt_from_players);
}

#undef naked_extern
#pragma pop_macro("naked")
