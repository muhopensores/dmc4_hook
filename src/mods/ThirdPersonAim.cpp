#include "../dev/plugins/PluginHost.hpp"
#include "ThirdPersonAim.hpp"
#include "WallRun.hpp"               // wallrun::at and the player offsets; shares no state with WallRun
#include "../sdk/Collision.hpp"      // the crosshair ray, camera collision
#include "../sdk/Devil4.hpp"
#include "../sdk/InputCommand.hpp"   // the pre-check and post-action ticks
#include "../sdk/Math.hpp"
#include "../sdk/SpineAim.hpp"       // the chest turns toward the aim before the body does
#include "../sdk/Cam.hpp"            // sCamera: viewport 0's camera
#include "../sdk/Enums_Internal.hpp" // MC_UPPER / MC_AIM
#include "../sdk/Players.hpp"        // who is a player, who has the keyboard (the mouse goes with it), the players' views
#include "../sdk/PlayerExt.hpp"      // each player's aim (UPlayerExt::tps)
#include "../sdk/FrameHooks.hpp"     // netplay runs the ticks: the camera's aim is kept apart (view_of)
#include "../sdk/NetInput.hpp"       // online, the aim the ticks use comes with each player's input
#include "../sdk/TestSwitch.hpp"
#include <cstdio>
#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>

#undef naked                         // mod.hpp's `naked` is `static __declspec(naked)`; detour_lock() is declared in the header
#define naked __declspec(naked)

using namespace wallrun;

namespace tps {

bool  mod_enabled    = false;
float sensitivity    = 0.0025f;
bool  invert_y       = false;
bool  invert_x       = false;
float distance       = 220.0f;
float height         = 165.0f;
float shoulder       = 55.0f;
float range          = 6000.0f;
float pitch_up_deg   = 60.0f;
float pitch_down_deg = 60.0f;
bool  crosshair      = true;
bool  spine_twist    = true;
float body_turn_deg  = 45.0f;
float turn_speed_deg = 24.0f;
bool  toggle_aim     = false;
bool  charge_shots   = true;
bool  cam_collision  = true;
float collision_margin = 20.0f;
float strafe_speed   = 1.6f;
bool  gun_pose       = true;
float gun_blend      = 6.0f;
bool  use_mouse      = true;
bool  use_pad        = true;
uint32_t pad_combo   = 0;        // pad bits (mPadBtnOn) that, all held, aim; 0 = none set
float pad_speed_deg  = 3.0f;
float pad_deadzone   = 24.0f;
bool  pad_invert_x   = false;
bool  pad_invert_y   = false;
bool  readout        = false;
bool  virtual_lockon = true;
uintptr_t jmp_ret_lock = 0;
uintptr_t jmp_ret_cmd  = 0;
uintptr_t jmp_ret_turn = 0;
uintptr_t jmp_ret_sync = 0;

namespace {

// uCamera position / up / target, in that order (sdk Cam.hpp; uPlayer::setCameraAngle 0x7ABCB0 takes the look
// direction as +0x50 - +0x30; the IDB's uCamera labels +0x40 / +0x50 the other way round)
constexpr uintptr_t kCamPos = 0x30, kCamUp = 0x40, kCamTarget = 0x50;
constexpr uintptr_t kpLockTargetParent = 0x1FFC, kpLockTarget = 0x2000; // uPlayer (updatePtr clears the target with its parent)
constexpr uintptr_t kTargetPos = 0x10;         // cLockOnTarget::mPos
constexpr uint32_t  BTN_GUN = 0x2;
using namespace collision;                     // the bullets collide in COLL_SHELL, the camera stops at COLL_CAMERA | COLL_CAMERASTOP
constexpr uintptr_t sMain_ptr = 0x00E5574C, kMouse = 0x10384, kMouseDx = 0x2C, kMouseDy = 0x30;   // DebugCam's mouse reading
constexpr uintptr_t fn_rotateRequest = 0x00458210;   // cRotateCtrl::request(this@eax, target@xmm3, float max step) userpurge
constexpr uintptr_t kRotateCtrl = 0x1704;            // uPlayer::mRotate (cRotateCtrl)
constexpr uintptr_t kBdyUpperNo = 0x14F8;            // mBdyAction[0].no: 12 the shot, 13 / 16 the gun pose
constexpr uintptr_t kPoseStat = 0x16D0, kPoseHoldTimer = 0x16D4;   // mPose.stat (int), mPose.holdTimer (float)
inline bool pose_walk(uintptr_t pl) { const int l = at<int>(pl, pl::mBdyActionLowerNo); return l >= 15 && l <= 17; }

// Each player's aim: his UPlayerExt's TpsAim (allocated at uPlayer::setup). Only players aim (co-op's players 1-4, the
// game's own without co-op), and only those set up since dmc4_hook loaded; the boss and other uPlayers get null.
using player_ext::TpsAim;
TpsAim* aim_of(uintptr_t pl) {
    if (!pl || !player_info::is_player(pl)) return nullptr;
    player_ext::UPlayerExt* e = player_ext::player(pl);
    return e ? &e->tps : nullptr;
}
inline glm::vec3 vec_of(const float* f) { return glm::vec3(f[0], f[1], f[2]); }
// the mouse (and its buttons) belong to the player with the keyboard; mouse_here: this machine's mouse moves this
// player's camera (online: this machine's player)
inline bool mouse_of(uintptr_t pl) { return use_mouse && player_info::has_keyboard(pl); }

// A plugin's move asking for the shoulder camera (tps::request_view, API 44 aim_view: NG3 Ryu's bow, 2026-12-19): the
// player aims while a request is younger than kRequestMs (renewed every tick of the move), whether the mod is on or not,
// with the shoulder camera, its turn and the crosshair point only: no gun pose, gun button, charge, virtual lock-on,
// facing hold or spine twist (free_aim is false for him; the move turns him itself)
constexpr ULONGLONG kRequestMs = 100;
struct ViewRequest { uintptr_t player = 0; ULONGLONG at = 0; bool crosshair = true; };
ViewRequest g_view_requests[4];
bool requested(uintptr_t pl) {
    if (!pl) return false;
    const ULONGLONG now = GetTickCount64();
    for (const ViewRequest& request : g_view_requests)
        if (request.player == pl && now - request.at < kRequestMs) return true;
    return false;
}
// a move's view without the crosshair (API 53 aim_view_plain: NG3 Ryu's Ninpo aim, the user 2026-12-22)
bool crosshair_wanted(uintptr_t pl) {
    const ULONGLONG now = GetTickCount64();
    for (const ViewRequest& request : g_view_requests)
        if (request.player == pl && now - request.at < kRequestMs) return request.crosshair;
    return true;
}
bool any_requested() {
    const ULONGLONG now = GetTickCount64();
    for (const ViewRequest& request : g_view_requests)
        if (request.player && now - request.at < kRequestMs) return true;
    return false;
}
inline bool mouse_here(uintptr_t pl) { return use_mouse && net_input::devices(pl); }

// Strafe speed: the pose walk is the game's slow lock-on walk. Its velocity (mVel +0xEC0 x / +0xEC8 z) is scaled in the
// post-action tick (after the walk set it, before moveMotion moves the player by it) and divided back in the next
// pre-check tick, so the walk's own logic never sees a scaled value (no compounding); the legs' motion (slot 0 of the
// body and the coat: uModel::MotionArray[0].mSpeed, +0x354) plays at the same factor, so the steps keep up.
constexpr uintptr_t kModelSlot0Speed = 0x330 + 0x24;
// The gun's upper-body motions (the pose, the shots, the hand-offs between them: controllers 1 upper / 2 aim) cut in
// and SpineAim's inertialization fades the gap out over gun_blend frames (or the request's own blend if longer): the
// shot plays at full strength from its first frame (the game cuts into it with the draw timer, 0 once the gun counts
// as held, and its crossfades play the short shots diluted). Only a new motion: the gun pose asks for its aim layer
// again every tick. The coat's controllers (5 / 6) keep the crossfade.
constexpr uintptr_t kMotionCtrl = 0x2894, kMotionCtrlSize = 0x3C;                // uPlayer::mMotionCtrl, cMotionCtrl[7]
constexpr uintptr_t kMcMotionSetReq = 0x04, kMcMotionNo = 0x14, kMcInterp = 0x1C; // byte, uint, float
constexpr uintptr_t kModelMotionNo = 0x330 + 0x04, kModelMotionSize = 0xE0;       // uModel::MotionArray[i].mMotionNo (u16)
void inertial_gun_blend(uintptr_t pl) {
    if (gun_blend <= 0.0f) return;
    float frames = 0.0f;
    for (int i : { MC_UPPER, MC_AIM }) {
        const uintptr_t c = pl + kMotionCtrl + kMotionCtrlSize * i;
        if (at<bool>(c, kMcMotionSetReq) && at<uint32_t>(c, kMcMotionNo) != at<uint16_t>(pl, kModelMotionNo + kModelMotionSize * i))
            frames = std::max(frames, std::max(gun_blend, at<float>(c, kMcInterp)));
    }
    if (frames > 0.0f && spine_aim::inertialize(pl, frames))
        for (int i : { MC_UPPER, MC_AIM }) {
            const uintptr_t c = pl + kMotionCtrl + kMotionCtrlSize * i;
            if (at<bool>(c, kMcMotionSetReq)) at<float>(c, kMcInterp) = 0.0f;
        }
}

void set_leg_speed(uintptr_t pl, float k) {
    at<float>(pl, kModelSlot0Speed) = k;
    if (const uintptr_t coat = at<uintptr_t>(pl, pl::mpCoatMdl)) at<float>(coat, kModelSlot0Speed) = k;
}
void unscale_walk(uintptr_t pl, TpsAim& s) {
    if (s.vel_scale != 1.0f) {
        at<float>(pl, pl::mVel + 0) /= s.vel_scale;
        at<float>(pl, pl::mVel + 8) /= s.vel_scale;
        s.vel_scale = 1.0f;
    }
}
void scale_walk(uintptr_t pl, TpsAim& s, bool on) {
    if (on && strafe_speed != 1.0f) {
        at<float>(pl, pl::mVel + 0) *= strafe_speed;
        at<float>(pl, pl::mVel + 8) *= strafe_speed;
        s.vel_scale = strafe_speed;
        set_leg_speed(pl, strafe_speed);
        s.legs_scaled = 1;
    } else if (s.legs_scaled) {                 // left the pose walk / stopped aiming: the legs at their own speed again
        set_leg_speed(pl, 1.0f);
        s.legs_scaled = 0;
    }
}

// What setLockOnTargetAngle_2 turns the body toward instead of the fake (+0x10 only): written and read within that one
// call, and the players update one after another, so one serves them all.
alignas(16) uint8_t g_turn[0x60] = {};
uint32_t g_frame = 0;                    // rendered frames (on_frame): a camera turns by the mouse / stick once per frame


// Test switch DMC4_TEST_TPS_AIM=<every>:<frames>: this machine's player aims <frames> of every <every> rendered frames,
// firing in the second half of each, with the game window in front or not.
struct TestAim { int every = 0, frames = 0; };
const TestAim& test_aim() {
    static const TestAim t = [] {
        TestAim out;
        if (const char* v = test_switch("DMC4_TEST_TPS_AIM")) sscanf_s(v, "%d:%d", &out.every, &out.frames);
        return out;
    }();
    return t;
}
int test_aim_phase(uintptr_t pl) {   // 0 not aiming, 1 aiming, 2 aiming and firing
    const TestAim& t = test_aim();
    if (t.every <= 0 || !net_input::devices(pl)) return 0;
    const int f = (int)(g_frame % (uint32_t)t.every);
    return f >= t.frames ? 0 : f * 2 >= t.frames ? 2 : 1;
}

// the mouse counts with the game in front, unpaused and the dmc4_hook menu closed
bool aim_allowed() {
    if ((!mod_enabled && !any_requested()) || devil4_sdk::is_paused() || g_framework->m_draw_ui) return false;
    return test_aim().every > 0 || GetForegroundWindow() == g_framework->get_window_handle();
}

// The gamepad, from the game's own pad state (mPeripheral +0x1370, any pad the game reads): the buttons held
// (mPadBtnOn +0x1374, the raw pad bits, before the button config maps them) for the aim combination, and the right
// stick (mAnlgR +0x13D4: x, y int16, len float +0x13D8) for the camera.
constexpr uintptr_t kPadBtnOn = 0x1374, kStickRX = 0x13D4, kStickRY = 0x13D6, kStickRLen = 0x13D8;
constexpr float     kStickMax = 128.0f;         // the stick length's full deflection (setInterfaceAnlgInfo: walk >= 80, run >= 120)
bool pad_combo_held(uintptr_t pl) {
    return pl && pad_combo && (at<uint32_t>(pl, kPadBtnOn) & pad_combo) == pad_combo;
}

constexpr float kPi = 3.14159265f;
inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
inline float wrap_pi(float a) { while (a > kPi) a -= 2.0f * kPi; while (a < -kPi) a += 2.0f * kPi; return a; }

// once per camera frame: held = the right button (the keyboard's player) or the pad combination (his own pad) down;
// toggle = each press flips it (kept through a pause / the menu)
bool aim_button(uintptr_t pl, uint8_t& toggled, uint8_t& button_last) {
    const bool allowed = aim_allowed();
    if (requested(pl)) {                        // a plugin's move holds the aim (no toggle)
        button_last = allowed;
        return allowed;
    }
    const bool down = allowed && (mod_enabled && (test_aim_phase(pl) != 0 || (mouse_here(pl) && (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                                                  (use_pad && pad_combo_held(pl))));
    const bool pressed = down && !button_last;
    button_last = down;
    if (!toggle_aim) return down;
    if (pressed) toggled = !toggled;
    return allowed && toggled;
}

// aiming right now: his gameplay camera aimed within the last 100 ms (a cutscene camera isn't one of them, and then
// nothing aims) and the inputs still count. Under netplay the tick's (take_recorded_aim: from his input).
bool aiming(const TpsAim* s) {
    if (frame_hooks::ticks_driven()) return s && mod_enabled && s->was_aiming;
    return s && s->was_aiming && aim_allowed() && GetTickCount64() - s->cam_ms < 100;
}

// What the ticks aim with (the turns, the shots, the virtual lock-on, the spine, the charge): the aim as it is now
// (offline his camera's, aim_apply; under netplay the tick's from his input) and his gun button.
struct Sim {
    bool aiming = false;
    bool fire = false;           // the left mouse button: the gun
    float yaw = 0.0f;            // his aim's yaw (the stick turns with it)
    float aim[3] = {};           // the aim point
};
Sim sim_of(uintptr_t pl, const TpsAim& s) {
    Sim out;
    out.aiming = aiming(&s);
    net_input::Aim a;
    if (net_input::aim(pl, a)) out.fire = out.aiming && a.fire != 0;
    else out.fire = out.aiming && mouse_of(pl) && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    out.yaw = s.yaw;
    std::memcpy(out.aim, s.aim, sizeof out.aim);
    return out;
}

void mouse_delta(int& dx, int& dy) {
    dx = dy = 0;
    const uintptr_t main = *(uintptr_t*)sMain_ptr;
    if (!main) return;
    const uintptr_t mouse = *(uintptr_t*)(main + kMouse);
    if (!mouse) return;
    dx = *(int*)(mouse + kMouseDx);
    dy = *(int*)(mouse + kMouseDy);
}

// One frame's turn of an aim: this machine's mouse (when it is this player's) and his right stick (degrees per frame,
// scaled past the dead zone); `read` false keeps the aim, only clamped.
void turn_aim(uintptr_t pl, float& yaw, float& pitch, bool read) {
    int dx = 0, dy = 0;
    float pad_yaw = 0.0f, pad_pitch = 0.0f;
    if (read) {
        if (mouse_here(pl)) mouse_delta(dx, dy);
        const float len = at<float>(pl, kStickRLen);
        if (use_pad && len > pad_deadzone) {
            const float m = clampf((len - pad_deadzone) / (kStickMax - pad_deadzone), 0.0f, 1.0f) * pad_speed_deg * kPi / 180.0f;
            const float h = at<int16_t>(pl, kStickRX) / len, v = -at<int16_t>(pl, kStickRY) / len;   // right +, up +
            pad_yaw   = (pad_invert_x ? h : -h) * m;   // right lowers the game's yaw
            // a plugin's aim (the bow) has the controller's Y the other way round (the user, 2026-12-19: "invert Y axis
            // for controller aim")
            const bool invert_pitch = pad_invert_y != requested(pl);
            pad_pitch = (invert_pitch ? -v : v) * m;
        }
    }
    yaw   += (invert_x ? dx : -dx) * sensitivity + pad_yaw;   // the game's yaw grows to the left on screen
    pitch += (invert_y ? dy : -dy) * sensitivity + pad_pitch;
    pitch  = clampf(pitch, -pitch_down_deg * kPi / 180.0f, pitch_up_deg * kPi / 180.0f);
    if (yaw > kPi) yaw -= 2.0f * kPi;
    if (yaw < -kPi) yaw += 2.0f * kPi;
}

// The shoulder camera of an aim at the player: its look direction, the pivot over the player and where the camera sits
// with nothing in the way.
struct Shoulder { glm::vec3 fwd, pivot, eye_free; };
Shoulder shoulder_of(uintptr_t pl, float yaw, float pitch) {
    const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), spi = std::sin(pitch);
    Shoulder sh;
    sh.fwd = glm::vec3(sy * cp, spi, cy * cp);
    const glm::vec3 right(-cy, 0.0f, sy);       // screen right at this yaw (the game's yaw grows to the left: seen in-game)
    sh.pivot = glm::vec3(at<MtVector3>(pl, pl::mPos)) + glm::vec3(0.0f, height, 0.0f);
    sh.eye_free = sh.pivot + right * shoulder - sh.fwd * distance;
    return sh;
}

// The shoulder camera written at `cam`'s position / target / up fields. Camera collision: the line pivot -> camera in
// the camera channels (walls the game's own camera stops at, and the camera-stop walls); on a hit the camera comes in
// to collision_margin before it, at once, and eases back out (`first`: at once either way). `ease` false: the pull-in
// as it is (a view only this machine has, online).
void write_camera(uintptr_t cam, uintptr_t off_pos, uintptr_t off_target, uintptr_t off_up, TpsAim& s, const Shoulder& sh,
                  bool first, bool ease) {
    if (ease) {
        float want = 1.0f;
        if (cam_collision) {
            MtLineSegment cs;
            cs.p0 = sh.pivot;
            cs.p1 = sh.eye_free;
            CollParam cp = line_param(COLL_CAMERA | COLL_CAMERASTOP);
            LineResult ch{};
            const float len = glm::length(sh.eye_free - sh.pivot);
            if (len > 1.0f && find_intersection(&cp, &cs, true, &ch))
                want = clampf((glm::length(glm::vec3(ch.hitPos) - sh.pivot) - collision_margin) / len, 0.05f, 1.0f);
        }
        if (first || want < s.cam_frac) s.cam_frac = want;
        else s.cam_frac += (want - s.cam_frac) * 0.15f;
    }
    const glm::vec3 eye = sh.pivot + (sh.eye_free - sh.pivot) * s.cam_frac;
    at<MtVector3>(cam, off_pos)    = eye;
    at<MtVector3>(cam, off_target) = eye + sh.fwd * 1000.0f;
    at<MtVector3>(cam, off_up)     = glm::vec3(0.0f, 1.0f, 0.0f);
}

// The aim point: the crosshair ray from the pivot's depth on (not from the eye: a wall behind the player would catch
// it), in the bullets' collision channel; the far end when it hits nothing. From the free camera position: pulled in,
// the camera still looks along the same line.
void aim_point(TpsAim& s, const Shoulder& sh) {
    MtLineSegment seg;
    seg.p0 = sh.eye_free + sh.fwd * distance;
    seg.p1 = sh.eye_free + sh.fwd * range;
    CollParam param = line_param(COLL_SHELL);
    LineResult hit{};
    s.hit = find_intersection(&param, &seg, false, &hit);
    const glm::vec3 aim = s.hit ? glm::vec3(hit.hitPos) : glm::vec3(seg.p1);
    s.aim[0] = aim.x; s.aim[1] = aim.y; s.aim[2] = aim.z;
    at<MtVector3>((uintptr_t)s.fake, kTargetPos) = aim;
}

// Online the camera line runs in the ticks, so the aim can't come from this machine's mouse there: each player's input
// carries his aim (sample_aim on his machine: the button, the mouse / stick's turn), and the tick takes it here, with
// the aim point from it, before anything reads it. delta_frame = kCamFresh: his camera has yet to follow (a fresh pull-in).
constexpr uint32_t kCamFresh = 0xFFFFFFFEu;
void take_recorded_aim(uintptr_t pl, TpsAim& s) {
    net_input::Aim a;
    if (!net_input::aim(pl, a)) return;
    if (!mod_enabled || !a.aiming) {
        s.was_aiming = 0;
        return;
    }
    if (!s.was_aiming) s.delta_frame = kCamFresh;
    s.was_aiming = 1;
    s.yaw = a.yaw;
    s.pitch = a.pitch;
    aim_point(s, shoulder_of(pl, s.yaw, s.pitch));
}

void hand_target(uintptr_t pl, TpsAim& s, const Sim& a) {   // the bullets read it; updatePtr drops it (no live parent) between ticks
    at<MtVector3>((uintptr_t)s.fake, kTargetPos) = glm::vec3(a.aim[0], a.aim[1], a.aim[2]);
    at<uintptr_t>(pl, kpLockTarget) = (uintptr_t)s.fake;
}

void release(uintptr_t pl, TpsAim& s) {         // letting go: no fake left behind for melee homing to find
    if (at<uintptr_t>(pl, kpLockTarget) == (uintptr_t)s.fake) {
        at<uintptr_t>(pl, kpLockTarget) = 0;
        at<uintptr_t>(pl, kpLockTargetParent) = 0;
    }
}

// Free aim: aiming without the lock-on button. Holding it, the game's lock-on target and the code built on it (the
// lock-on camera, the HUD, the lock-on update) take over: they expect an actor behind the target, and handing them the
// fake (no actor) crashed. The guns then aim at the locked enemy as usual; the camera stays the shoulder camera.
constexpr uint32_t BTN_LOCKON = 0x10;
// (TpsAim::virtual_bit: the lock-on bit in his mBtnOn is ours this tick, the virtual lock-on below)
bool free_aim(uintptr_t pl, const TpsAim* s) {
    return s && !requested(pl) && sim_of(pl, *s).aiming && (!(at<uint32_t>(pl, pl::mBtnOn) & BTN_LOCKON) || s->virtual_bit);
}

// The virtual lock-on: while free-aiming, the moves see the lock-on button held, with the crosshair point as the target
// (getLockOnTarget hands out the fake; checkCmdLever's directions, setLockOnTargetAngle's turns and the moves' homing all
// read it). The bit goes into mInterface.mBtnOn at the entry of uPlayer::executeCommandCheck 0x805920, after
// updateLockOn (main 0x7A83A0: the real lock-on never sees it, so no enemy is locked and the lock-on camera / HUD stay
// off) and is taken out again in the post-action tick, after checkAction and moveAction: in that window the lock-on
// commands (CND_POSE: lock-on + forward / back + melee ...), Nero's lock-on rows (checkAtckSub / checkAtckEtcSub /
// checkDevilTriggerAtck) and Dante's Trickster dash read it as held. The jumps' rolls / back flips read the copy of
// mBtnOn that the jump-cancel slot took when the press was buffered (uPlayer::updateMotCancel 0x803320, at the top of
// main, before the bit goes in: mMotCncl[k].mBtnOn +0xC; checkJumpBegin tests mMotCncl[C_JUMP]'s), so the bit is put into
// every buffered slot's copy as well.
// Nero's grabs need an enemy behind their target (Snatch and Buster store its actor: setSnatchParam, checkTarget,
// mpAtckTarget from checkAtckSub), so those callers get what the game gives without lock-on: the Snatch and the
// mpAtckTarget store the soft target; changeAutoAtckIdGrab and setBusterAngleNearEnemy nothing (their lock-on branch,
// which measures the Buster's reach against the lock-on target only, then falls through to the no-lock-on pick of the
// nearest enemy in reach, so the Buster grabs again instead of always snatching). uPlDanteShl016 keeps the target's
// actor too.
constexpr uintptr_t kLockPTarget = 0x3080, kLockPInter = 0x3088, kLockPInterLong = 0x3090;   // mLockOn (+0x3070) +0x10 / +0x18 / +0x20
constexpr uintptr_t kTargetModel = 0x08;        // cLockOnTarget::mpModel
constexpr uintptr_t kMotCncl = 0x30C0, kMotCnclSize = 0x2C, kMotCnclReserve = 0x08, kMotCnclBtnOn = 0x0C;   // cMotCancel[8]
struct Range { uintptr_t lo, hi; };
constexpr Range kSoftTargetCallers[] = {
    { 0x7E5B00, 0x7E5CAB },   // uPlayerNero::checkAtckSub (stores mpAtckTarget for the grabs)
    { 0x7F9FA0, 0x7FA174 },   // uPlayerNero::moveAtckRightHandLongGrab (Snatch)
    { 0x7FA190, 0x7FA47D },   // uPlayerNero::moveAtckRightHandLongAirGrab
    { 0x82EB00, 0x82F16F },   // uPlNeroShl003::updateCnst (the Snatch arm)
    { 0x81D750, 0x81DE70 },   // uPlDanteShl016::main
};
constexpr Range kNoTargetCallers[] = {
    { 0x7EAB50, 0x7EACB5 },   // uPlayerNero::changeAutoAtckIdGrab (Buster or Snatch)
    { 0x7FABA0, 0x7FAD08 },   // uPlayerNero::setBusterAngleNearEnemy
};
template <size_t N> bool in_ranges(const Range (&rs)[N], uintptr_t ret) {
    for (const Range& r : rs) if (ret >= r.lo && ret < r.hi) return true;
    return false;
}

// A gun action is running: the shot (12, counted by the gun counter: setActionAtck adds to mAtckLongCnt for gun rows and
// zeroes it for melee ones) or the gun pose (13 / 16, the pose walk 15-17). Only those keep the chest-first aim (the
// body held within body_turn_deg, the chest twisting); everything else (melee, Trickster, rolls ...) turns fully toward
// the crosshair point, as toward a lock-on target.
bool gun_action(uintptr_t pl) {
    const int upper = at<int>(pl, kBdyUpperNo);
    if (upper == 12) return at<uint8_t>(pl, pl::mAtckLongCnt) != 0;
    return upper == 13 || upper == 16 || pose_walk(pl);
}


// the yaw from the player to the aim point (the camera sits off to the side, so not the camera's own yaw)
float aim_yaw(uintptr_t pl, const Sim& s) {
    const glm::vec3 p = at<MtVector3>(pl, pl::mPos);
    const float dx = s.aim[0] - p.x, dz = s.aim[2] - p.z;
    return (dx * dx + dz * dz) > 1.0f ? std::atan2(dx, dz) : s.yaw;
}

// Chest first: the body only turns by what the spine can't take. The facing that keeps the aim within body_turn_deg of
// it, from `now`: `now` itself while inside the limit, else the aim yaw minus the limit on the aim's side.
float body_yaw_for(uintptr_t pl, const Sim& s, float now) {
    const float aim = aim_yaw(pl, s);
    const float d = wrap_pi(aim - now), lim = body_turn_deg * kPi / 180.0f;
    if (std::fabs(d) <= lim) return now;
    return wrap_pi(aim - (d > 0.0f ? lim : -lim));
}

// What the body would face before the chest-first limit: where the stick points while it's pushed (the run moves along
// the facing, so a body held at its old facing walked up to body_turn_deg off the crosshair while the gun pose / a shot
// re-ran the turn every tick), else the facing it has.
float base_yaw(uintptr_t pl) {
    return at<int>(pl, pl::mAnlgPow) != 0 ? at<float>(pl, pl::mAnlgRadian) : at<float>(pl, pl::mRotateNow);
}

void rotate_request(uintptr_t pl, float target, float max_step) {
    const uintptr_t ctrl = pl + kRotateCtrl;
    uintptr_t saved = 0;
    _asm {
        pushad
        mov saved, esp
        mov eax, ctrl
        movss xmm3, target
        push max_step
        call fn_rotateRequest
        mov esp, saved
        popad
    }
}

// Charge shots. The gun charge is three input commands (uPlayer::commandTbl 0xC3E328): 0x21 / 0x24 / 0x26 = a gun
// press, then a hold (CMD_TYPE_TAME) of 60 / 240 / 420 frames that fires on release. Their state is the kSPlCmd entries
// of mPlCmd[85] (+0x2190, 20 bytes: step +0, status +1, cmdFlag +0xD, tame +0x10 = the frames held); the charge effects
// (uPlayerNero::updateChargeShotEffect 0x7E8180, Dante's likewise, from movePlayerBefore at the top of the tick) read
// the three cmdFlags' bit 0 as the level and 0x21's tame as the time. The mouse isn't the pad, so executeCommandCheck
// sees no hold and clears them every tick; the pre-check tick (after it) writes the held time back with step 0 (the
// game's check then only clears it, it can never fire from a pad that isn't held) and, on release, sets the reached
// level's mCmdFlag bit, so the game's own charge row starts.
constexpr uintptr_t kPlCmd = 0x2190, kPlCmdSize = 20, kCmdStep = 0x0, kCmdStatus = 0x1, kCmdCmdFlag = 0xD, kCmdTame = 0x10;
constexpr uintptr_t kCmdFlagWords = 0x2184;     // mCmdFlag[3]: bit = CMD_ID, read by checkAtck this tick
struct ChargeLevel { uint32_t cmd; float frames; };
constexpr ChargeLevel kCharge[3] = { { 0x21, 60.0f }, { 0x24, 240.0f }, { 0x26, 420.0f } };

void write_charge(uintptr_t pl, float frames) {
    for (const ChargeLevel& c : kCharge) {
        const uintptr_t s = pl + kPlCmd + kPlCmdSize * c.cmd;
        at<uint8_t>(s, kCmdStep) = 0;
        at<uint8_t>(s, kCmdStatus) = 0;
        at<float>(s, kCmdTame) = frames;
        at<uint8_t>(s, kCmdCmdFlag) = frames >= c.frames ? 1 : 0;
    }
}

// The stick follows the shoulder camera. The stick's world yaw (mInterface.mAnlg.radian +0x1420) is built by
// uPlayer::setInterfaceAnlgInfo 0x7A9550 as mCamAngl.now + the stick's angle; uPlayer::setCameraAngle 0x7ABCB0 (top of
// main) takes now from the camera, except while mCamAngl.isHold (+0x16FC: then holdAng +0x1700), and the stick angle is
// the held one while mPeripheral.mIsHold (+0x1404): the game keeps running the same way through a camera cut. Aiming,
// the camera is the mouse's, so a held direction ran on the old heading after a camera whip; it is rebuilt here from
// the shoulder camera's yaw and the live stick (mPeripheral.mAnlgL.radian +0x13C4) and the holds dropped.
constexpr uintptr_t kAnlgRadian = 0x1420, kCamAnglNow = 0x16F4, kCamAnglIsHold = 0x16FC, kPeriIsHold = 0x1404, kStickRadian = 0x13C4;
void live_stick(uintptr_t pl, const Sim& s) {
    at<float>(pl, kCamAnglNow) = s.yaw;
    at<bool>(pl, kCamAnglIsHold) = false;
    at<bool>(pl, kPeriIsHold) = false;
    if (at<int>(pl, pl::mAnlgPow) != 0) at<float>(pl, kAnlgRadian) = wrap_pi(s.yaw + at<float>(pl, kStickRadian));
}

// Pre-check tick (after executeCommandCheck, before checkAction): the stick on the shoulder camera; the fake target
// back in mpLockTarget (updatePtr dropped it); the left button is the gun button (press, hold); the charge as above.
// Melee goes through as usual (with the virtual lock-on: the lock-on moves toward the crosshair).
// The GUI's Capture: the pad buttons pressed together until all are let go, on any player's pad (the first to press).
bool     g_capturing = false;
uint32_t g_capture_bits = 0;
uintptr_t g_capture_player = 0;

void precheck_tick(uintptr_t pl) {
    TpsAim* sp = aim_of(pl);
    if (!sp) return;
    TpsAim& s = *sp;
    unscale_walk(pl, s);                        // last tick's strafe speed out of mVel before anything reads it
    if (g_capturing && (!g_capture_player || g_capture_player == pl)) {
        const uint32_t bits = at<uint32_t>(pl, kPadBtnOn);
        if (bits) { g_capture_bits |= bits; g_capture_player = pl; }
        else if (g_capture_bits) { pad_combo = g_capture_bits; g_capture_bits = 0; g_capture_player = 0; g_capturing = false; }
    }
    take_recorded_aim(pl, s);                   // online: his aim from his input
    const Sim a = sim_of(pl, s);
    if (!a.aiming || requested(pl)) { release(pl, s); s.lmb_last = 0; s.charge = 0.0f; return; }   // a plugin's: camera only
    live_stick(pl, a);
    if (free_aim(pl, sp)) hand_target(pl, s, a);
    else release(pl, s);
    // The gun up while aiming: the game's own gun pose. checkPoseBegin 0x803990 starts it (setActionPose: action 13)
    // while mPose.stat (+0x16D0) is 1, the weapon can pose and mActLimit allows (0x10); checkPoseRunBegin 0x803A40 turns
    // it into the pose walk (15 -> 16 / 17: the strafing walk) when moving; checkPoseEnd 0x8039F0 ends it once stat is 0,
    // which uPlayer::main sets when the hold timer (+0x16D4) runs out without lock-on held. So stat and the timer are
    // held up while aiming, and the gun counter kept at 1 (the pose aims up / down only "in battle": mAtckLongCnt or
    // enemies around; checkPoseBegin zeroes it). Not on the wall run (its own pose hooks keep the run's legs).
    if (gun_pose && at<int>(pl, pl::mBdyActionLowerNo) != 0x18) {
        at<int>(pl, kPoseStat) = 1;
        if (at<float>(pl, kPoseHoldTimer) < 30.0f) at<float>(pl, kPoseHoldTimer) = 30.0f;
        const int upper = at<int>(pl, kBdyUpperNo);
        if (upper >= 13 && upper <= 17 && at<uint8_t>(pl, pl::mAtckLongCnt) == 0) at<uint8_t>(pl, pl::mAtckLongCnt) = 1;
    }
    // the left mouse button is the gun button (the keyboard's player); a pad's own gun button needs nothing (its hold
    // charges natively)
    const bool lmb = a.fire;
    if (lmb) at<uint32_t>(pl, pl::mBtnOn) |= BTN_GUN;
    if (lmb && !s.lmb_last) { at<uint32_t>(pl, pl::mBtnTrg) |= BTN_GUN; s.charge = 0.0f; }
    if (charge_shots) {
        if (lmb) {
            s.charge += at<float>(pl, pl::m_delta_time);
            write_charge(pl, s.charge);
        } else if (s.lmb_last) {                // released: the highest level reached fires
            for (int i = 2; i >= 0; --i)
                if (s.charge >= kCharge[i].frames) {
                    at<uint32_t>(pl, kCmdFlagWords + 4 * (kCharge[i].cmd >> 5)) |= 1u << (kCharge[i].cmd & 31);
                    break;
                }
            s.charge = 0.0f;
            write_charge(pl, 0.0f);
        }
    }
    s.lmb_last = lmb;
}

// After the state functions (cRotateCtrl::update runs after this, 0x7A862F): a bullet made this tick sets up from the
// target, and the facing is held to the aim. Whatever this tick asked the body to turn to (mRotate.mTarget while
// mIsMove: a shot, the gun pose, Dante's setNearEmAngl toward the nearest enemy, any move's own turn), or the facing
// itself, is cut back to within body_turn_deg of the aim, so nothing swings the body (and the chest on it) off the
// crosshair; inside the limit the chest covers the rest. Walking outside a gun action is left to the game, whose run
// moves along the facing.
void post_action_tick(uintptr_t pl) {
    TpsAim* sp = aim_of(pl);
    if (!sp) return;
    TpsAim& s = *sp;
    if (s.virtual_bit) {                        // the virtual lock-on's window ends: the camera, the HUD and next tick's
        at<uint32_t>(pl, pl::mBtnOn) &= ~BTN_LOCKON;   // updateLockOn see the button as it is
        s.virtual_bit = 0;
    }
    if (requested(pl)) { scale_walk(pl, s, false); return; }   // a plugin's move: it turns him itself
    const Sim a = sim_of(pl, s);
    scale_walk(pl, s, a.aiming && pose_walk(pl));   // the strafe speed (also off again once not aiming / not walking)
    if (!a.aiming) return;
    if (at<int>(pl, pl::mBdyActionLowerNo) != 0x18) inertial_gun_blend(pl);   // the wall run blends its own shots
    if (!free_aim(pl, sp)) { release(pl, s); return; }   // lock-on held: the game's target and turns
    hand_target(pl, s, a);
    if (!gun_action(pl)) return;                // not the gun: the move's own turns (toward the crosshair point)
    if (pose_walk(pl)) return;                  // the pose walk faces the aim and strafes: the game's own turn
    const bool stick = at<int>(pl, pl::mAnlgPow) != 0;
    const float goal = stick ? base_yaw(pl)
                     : at<bool>(pl, pl::mRotateIsMove) ? at<float>(pl, pl::mRotateTarget) : at<float>(pl, pl::mRotateNow);
    const float want = body_yaw_for(pl, a, goal);
    const float from = stick ? at<float>(pl, pl::mRotateNow) : goal;   // pushed: turn toward the stick ourselves (the gun
    if (want != from) rotate_request(pl, want, turn_speed_deg * kPi / 180.0f);   // pose's own turn faces its target)
}

// SpineAim asks: while aiming, the spine twists toward the aim, all of it on spine joints 1 / 2 (the arms hang off 2;
// a share on the neck only turned the head and the gun fell short), within their limits and slew, measured against the
// body's facing, which is what the shot and pose motions aim along (against the chest, the shots' side-on stances threw
// the gun off); the body follows only past body_turn_deg.
bool spine_provider(uintptr_t pl, spine_aim::Request& out) {
    const TpsAim* s = spine_twist ? aim_of(pl) : nullptr;
    if (!s || !free_aim(pl, s)) return false;
    // the gun, or standing / walking / running (base actions 0-5) with no attack: not during melee, dashes, rolls, jumps
    const bool neutral = at<int>(pl, pl::mBdyActionLowerNo) <= 5 && at<int>(pl, kBdyUpperNo) != 12;
    if (!gun_action(pl) && !neutral) return false;
    out.aim = true;
    out.wanted_set = true;
    out.wanted_yaw = aim_yaw(pl, sim_of(pl, *s));
    out.ref_facing = true;
    out.aim_arms = true;
    return true;
}

} // namespace

// The shoulder camera, written into the active camera at the entry of uDevilCamera::sync 0x52EAC0, which builds the view
// matrix and the frustum from uCamera::mCameraPos / mTargetPos / mCameraUp (+0x30 / +0x40 / +0x50): there for the boss
// cameras only. The normal and the fixed / rail rooms are uCameraCtrl, whose controller (cCameraPlayer, or a
// cCameraRailBase: Pan / Rail / RailEm025 / RailEm026 / Normal) computes the view each frame from its own previous
// position (smoothing, wall checks); writing the camera object under it fought the controller (seen in-game), so for
// those the controller's output is replaced instead (its cCameraBase +0x10 / +0x20 / +0x30, after its Main ran): the
// next frame's smoothing then starts from the shoulder view, and letting go glides back.
constexpr uintptr_t kCameraCtrlVtbl = 0xBC6C20;    // uCameraCtrl::vftable
constexpr uintptr_t kCamMain        = 0x417A10;    // cCameraPlayer::Main (thiscall, no arguments), vtable slot 0xB986B0
constexpr uintptr_t kRailMain       = 0x428400;    // cCameraRailBase::Main, the fixed / rail controllers' slot 5
constexpr uintptr_t kRailSlots[6]   = { 0xB98B34, 0xB98B74, 0xB98BB4, 0xB98BF4, 0xB98C34, 0xB98C74 };   // RailBase, Pan, Rail, RailEm025, RailEm026, Normal
constexpr uintptr_t kCtlPos = 0x10, kCtlTarget = 0x20, kCtlUp = 0x30;    // cCameraBase::mCameraPos / mTargetPos / mCameraUp

static uintptr_t viewport0_camera() {
    const uintptr_t main = *(uintptr_t*)sMain_ptr;
    if (!main) return 0;
    const sCamera* cam = *(sCamera**)(main + 0x10358);
    return cam ? (uintptr_t)cam->viewports[0].mpCamera : 0;
}

// a move's view's entry (aim_apply): the game's view when it began, as an offset from him and a direction, per player
struct EnterFrom { uintptr_t player = 0; glm::vec3 offset{0.0f}; glm::vec3 dir{0.0f, 0.0f, 1.0f}; uint64_t start_frame = 0; float yaw = 0.0f; };
static EnterFrom g_enter_from[4];
static const EnterFrom& enter_from(uintptr_t pl, uintptr_t cam, uintptr_t off_pos, uintptr_t off_target, bool record) {
    EnterFrom* slot = &g_enter_from[0];
    for (EnterFrom& entry : g_enter_from) {
        if (entry.player == pl) { slot = &entry; break; }
        if (!entry.player) slot = &entry;
    }
    if (record || slot->player != pl) {
        const glm::vec3 eye = glm::vec3(at<MtVector3>(cam, off_pos));
        const glm::vec3 look = glm::vec3(at<MtVector3>(cam, off_target)) - eye;
        slot->player = pl;
        slot->offset = eye - glm::vec3(at<MtVector3>(pl, pl::mPos));
        slot->dir = glm::length(look) > 1e-3f ? glm::normalize(look) : glm::vec3(0.0f, 0.0f, 1.0f);
        slot->start_frame = plugins::frame_number();
        slot->yaw = std::atan2(slot->dir.x, slot->dir.z);
    }
    return *slot;
}

// The shoulder camera written at `cam`'s position / target / up fields; the aim point from it. A camera runs with its
// own player as mpPlayer (co-op's context: players 2-4's cameras update in theirs), so each aiming player's own camera
// becomes his shoulder camera, turned by his right stick (and the mouse for the keyboard's player).
static void aim_apply(uintptr_t cam, uintptr_t off_pos, uintptr_t off_target, uintptr_t off_up) {
    const uintptr_t pl = (uintptr_t)devil4_sdk::get_local_player();
    TpsAim* sp = aim_of(pl);
    if (!sp) return;
    TpsAim& s = *sp;
    if (frame_hooks::ticks_driven()) {          // online: the tick took his aim from his input; the camera follows it
        if (!aiming(sp)) return;
        const bool first = s.delta_frame == kCamFresh;
        s.delta_frame = 0;
        write_camera(cam, off_pos, off_target, off_up, s, shoulder_of(pl, s.yaw, s.pitch), first, true);
        return;
    }
    const bool button = aim_button(pl, s.toggled, s.button_last);
    if (!button) {
        if (s.was_aiming) release(pl, s);
        s.was_aiming = 0;
        return;
    }
    // with the mod off nothing runs here once a move's request is over, so was_aiming stays on from it: the next request
    // then went on with the last one's yaw instead of coming in behind him (Ryu's Ninpo; the user, 2026-12-26)
    if (s.was_aiming && requested(pl) && GetTickCount64() - s.cam_ms >= kRequestMs) s.was_aiming = 0;
    if (!s.was_aiming) {                        // start from where the game's camera looks
        const glm::vec3 d = glm::vec3(at<MtVector3>(cam, off_target)) - glm::vec3(at<MtVector3>(cam, off_pos));
        s.yaw   = std::atan2(d.x, d.z);
        s.pitch = 0.0f;
        s.enter = requested(pl) ? 0.0f : 1.0f;
        enter_from(pl, cam, off_pos, off_target, true);
    }
    const bool read = g_frame != s.delta_frame;  // once per rendered frame: some boss cameras run sync several times a frame
    s.delta_frame = g_frame;
    turn_aim(pl, s.yaw, s.pitch, read);
    // a move's view (request_view: NG3 Ryu's Ninpo aim) swings round behind him and eases in from the game's camera over
    // kEnterFrames, as letting go glides back (it snapped in: the user, 2026-12-22)
    // timed in game frames (plugins::frame_number; g_frame here only moves with on_frame, which a window in the
    // background skips)
    constexpr float kEnterFrames = 14.0f;
    if (s.enter < 1.0f) {
        const EnterFrom& from = enter_from(pl, cam, off_pos, off_target, false);
        s.enter = std::min(1.0f, (float)(plugins::frame_number() - from.start_frame) / kEnterFrames);
        const float t = s.enter, eased = t * t * (3.0f - 2.0f * t);
        s.yaw = from.yaw + std::remainder(at<float>(pl, pl::mRotateNow) - from.yaw, 6.2831853f) * eased;   // round to his back
    }
    const Shoulder sh = shoulder_of(pl, s.yaw, s.pitch);
    write_camera(cam, off_pos, off_target, off_up, s, sh, !s.was_aiming, true);
    if (s.enter < 1.0f) {
        // from the game's view as it was at the entry, held relative to him (the controller's own output each frame
        // already starts from the last blended view, so blending from it compounded: the swing took ~6 frames, not 14)
        const EnterFrom& from = enter_from(pl, cam, off_pos, off_target, false);
        const glm::vec3 game_eye = glm::vec3(at<MtVector3>(pl, pl::mPos)) + from.offset;
        const float t = s.enter, eased = t * t * (3.0f - 2.0f * t);
        const glm::vec3 eye = glm::mix(game_eye, glm::vec3(at<MtVector3>(cam, off_pos)), eased);
        const glm::vec3 dir = glm::normalize(glm::mix(from.dir, sh.fwd, eased));
        at<MtVector3>(cam, off_pos) = eye;
        at<MtVector3>(cam, off_target) = eye + dir * 1000.0f;
    }
    aim_point(s, sh);
    s.was_aiming = 1;
    s.cam_ms = GetTickCount64();
}

// net_input's aim, online: this machine's player's, sampled once per presented frame at the input capture, outside the
// ticks: his aim button and the turn his mouse and right stick give it, as aim_apply turns it offline, and the left
// mouse button. Its own state here: the ticks' (his UPlayerExt) is rewound with them.
struct LocalAim { float yaw = 0.0f, pitch = 0.0f; uint8_t was = 0, toggled = 0, button_last = 0; };
LocalAim g_local;
static void sample_aim(uintptr_t pl, net_input::Aim& out) {
    if (!mod_enabled || !aim_of(pl) || !aim_button(pl, g_local.toggled, g_local.button_last)) {
        g_local.was = 0;
        return;
    }
    if (!g_local.was) {                         // start from where his view looks
        const uintptr_t cam = viewport0_camera();
        const glm::vec3 d = cam ? glm::vec3(at<MtVector3>(cam, kCamTarget)) - glm::vec3(at<MtVector3>(cam, kCamPos)) : glm::vec3(0.0f);
        g_local.yaw = (d.x * d.x + d.z * d.z) > 1e-6f ? std::atan2(d.x, d.z) : at<float>(pl, pl::mRotateNow);
        g_local.pitch = 0.0f;
    }
    turn_aim(pl, g_local.yaw, g_local.pitch, true);
    g_local.was = 1;
    out.aiming = 1;
    out.fire = test_aim_phase(pl) == 2 || (mouse_here(pl) && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
    out.yaw = g_local.yaw;
    out.pitch = g_local.pitch;
}

// From the uDevilCamera::sync hook: the boss cameras. sync builds the view with MtMatrix::setLookAtRH 0x8B9470
// (target@eax = +0x50, eye@ecx = +0x30, up@edi = +0x40) and then rolls it by uDevilCamera::mRoll (+0xC0). A boss camera
// computes each frame from its own previous position (locked onto the boss); written over for good, it carried on from
// the shoulder view and swung about a strange axis (seen in-game). So it only lends its fields for the build: they are
// saved here and given back when sync returns (detour_sync swaps sync's return address for sync_return_stub), with the
// roll zeroed meanwhile. The view and frustum stay the shoulder camera's.
constexpr uintptr_t kCamRoll = 0xC0;
static uintptr_t s_lent_cam = 0;
static uint8_t   s_lent_fields[0x30];          // +0x30 .. +0x5F: position, up, target
static float     s_lent_roll = 0.0f;
bool __stdcall aim_camera(uintptr_t cam) {         // true = fields lent, give them back on return
    if ((!mod_enabled && !any_requested()) || !cam || cam != viewport0_camera() || *(uintptr_t*)cam == kCameraCtrlVtbl) return false;
    uint8_t saved[0x30];
    std::memcpy(saved, (void*)(cam + kCamPos), sizeof saved);
    const float roll = at<float>(cam, kCamRoll);
    const uintptr_t pl = (uintptr_t)devil4_sdk::get_local_player();   // the player the camera ran for
    TpsAim* s = aim_of(pl);
    if (frame_hooks::ticks_driven()) {          // online: this machine's view only, the tick's aim and pull-in
        if (!aiming(s)) return false;
        write_camera(cam, kCamPos, kCamTarget, kCamUp, *s, shoulder_of(pl, s->yaw, s->pitch), false, false);
    } else {
        aim_apply(cam, kCamPos, kCamTarget, kCamUp);
        if (!s || !s->was_aiming || !aim_allowed()) return false;   // not aiming: nothing was written
    }
    std::memcpy(s_lent_fields, saved, sizeof saved);
    s_lent_roll = roll;
    s_lent_cam = cam;
    at<float>(cam, kCamRoll) = 0.0f;
    return true;
}
void __stdcall give_back_camera() {
    if (!s_lent_cam) return;
    std::memcpy((void*)(s_lent_cam + kCamPos), s_lent_fields, sizeof s_lent_fields);
    at<float>(s_lent_cam, kCamRoll) = s_lent_roll;
    s_lent_cam = 0;
}

// the gameplay controllers' Main, then the shoulder camera over their output
void __fastcall camera_player(uintptr_t ctl, uintptr_t) {
    ((void(__thiscall*)(uintptr_t))kCamMain)(ctl);
    if (mod_enabled || any_requested()) aim_apply(ctl, kCtlPos, kCtlTarget, kCtlUp);
}
void __fastcall camera_rail(uintptr_t ctl, uintptr_t) {
    ((void(__thiscall*)(uintptr_t))kRailMain)(ctl);
    if (mod_enabled || any_requested()) aim_apply(ctl, kCtlPos, kCtlTarget, kCtlUp);
}

// uDevilCamera::sync 0x52EAC0 (this@ecx, no stack arguments, plain ret): the shoulder camera first. When aim_camera lent
// the boss camera's fields, sync's return address is swapped for sync_return_stub, which gives them back and then
// returns where sync would have (sync isn't re-entered: the boss syncs call it one after another). The 6 bytes replaced
// are `push ebp; mov ebp, esp; and esp, -16`.
static uintptr_t s_sync_ret = 0;
naked void sync_return_stub() {
    _asm {
        push dword ptr [s_sync_ret] // where sync was returning to
        pushad
        call give_back_camera
        popad
        ret
    }
}
naked void detour_sync() {
    _asm {
        pushad
        push ecx
        call aim_camera             // __stdcall: pops its argument; al = lent
        test al, al
        popad                       // flags kept
        jz go
        push eax
        mov eax, [esp + 4]          // sync's return address
        mov [s_sync_ret], eax
        mov eax, offset sync_return_stub
        mov [esp + 4], eax
        pop eax
    go:
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [jmp_ret_sync]
    }
}

// uPlayer::getLockOnTarget(this@ecx, bool a2, bool a3, uActor* exclude) 0x820AE0 (thiscall, retn 0Ch): his fake target
// while that player aims; for the grabs (by the return address, see TpsAim::virtual_bit) under the virtual lock-on,
// what the game returns without lock-on (a2: a3 == 1 the long soft target, else the soft target; !a2: mLockOn.pTarget,
// which no real lock-on set), or nothing for the Buster's pick. kRunOriginal = the game's own code. The 6 bytes
// replaced are `mov eax, [ecx+140Ch]`.
constexpr uintptr_t kRunOriginal = 0xFFFFFFFFu;
static uintptr_t __stdcall lock_pick(uintptr_t pl, uintptr_t ret, uint32_t a2, uint32_t a3, uintptr_t exclude) {
    TpsAim* s = aim_of(pl);
    if (!s || !free_aim(pl, s)) return kRunOriginal;
    const bool none = in_ranges(kNoTargetCallers, ret), soft = in_ranges(kSoftTargetCallers, ret);
    if (!none && !soft) return (uintptr_t)s->fake;
    if (!s->virtual_bit) return kRunOriginal;   // the bit is the real one's (it isn't held: free_aim): the game's own path
    if (none) return 0;
    const uintptr_t t = !(uint8_t)a2 ? at<uintptr_t>(pl, kLockPTarget)
                      : (uint8_t)a3 == 1 ? at<uintptr_t>(pl, kLockPInterLong) : at<uintptr_t>(pl, kLockPInter);
    if (exclude && t && at<uintptr_t>(t, kTargetModel) == exclude) return 0;
    return t;
}
static uintptr_t s_lock_pick = 0;
naked void detour_lock() {
    _asm {
        pushad
        push dword ptr [esp + 44]   // exclude (above the 8 saved registers, the return address, a2, a3)
        push dword ptr [esp + 44]   // a3
        push dword ptr [esp + 44]   // a2
        push dword ptr [esp + 44]   // the return address
        push ecx
        call lock_pick              // __stdcall: pops its 5 arguments; eax = the target, or kRunOriginal
        mov [s_lock_pick], eax
        popad
        cmp dword ptr [s_lock_pick], 0xFFFFFFFF
        je original
        mov eax, [s_lock_pick]
        ret 0x0C
    original:
        mov eax, [ecx + 0x140C]
        jmp dword ptr [jmp_ret_lock]
    }
}

// uPlayer::executeCommandCheck 0x805920 (this@esi), its entry: the virtual lock-on's bit goes in (see TpsAim::virtual_bit).
// The 5 bytes replaced are `xorps xmm0, xmm0; push ebx; push ebp`.
static void __stdcall lock_bit_on(uintptr_t pl) {
    TpsAim* s = aim_of(pl);
    if (!s) return;
    if (s->virtual_bit) {                       // last tick's never came out (no post-action tick): out first
        at<uint32_t>(pl, pl::mBtnOn) &= ~BTN_LOCKON;
        s->virtual_bit = 0;
    }
    if (!virtual_lockon || (at<uint32_t>(pl, pl::mBtnOn) & BTN_LOCKON) || !free_aim(pl, s)) return;
    at<uint32_t>(pl, pl::mBtnOn) |= BTN_LOCKON;
    s->virtual_bit = 1;
    for (int k = 0; k < 8; ++k) {               // the buffered presses' copies (the rolls read the jump's)
        const uintptr_t c = pl + kMotCncl + kMotCnclSize * k;
        if (at<bool>(c, kMotCnclReserve)) at<uint32_t>(c, kMotCnclBtnOn) |= BTN_LOCKON;
    }
}
naked void detour_cmd() {
    _asm {
        pushad
        push esi
        call lock_bit_on            // __stdcall: pops its argument
        popad
        xorps xmm0, xmm0
        push ebx
        push ebp
        jmp dword ptr [jmp_ret_cmd]
    }
}

// sub_808600 (uPlDanteShl001's target check: its shooter's mpLockTarget, read directly every frame) reads the target's
// model (+0x08) unchecked, and the fake target has none (its actor is null on purpose): Dante's shot crashed there
// while he aimed. 0x808624 `mov eax, [edi+8]; mov eax, [eax+4]` (6 bytes): a null model fails the check (0x80863B, the
// function's own "no": xor al, al), as a target out of range does.
uintptr_t jmp_ret_model = 0x80862A;
uintptr_t jmp_no_model = 0x80863B;
naked void detour_target_model() {
    _asm {
        mov eax, [edi + 8]
        test eax, eax
        jz no_model
        mov eax, [eax + 4]
        jmp dword ptr [jmp_ret_model]
    no_model:
        jmp dword ptr [jmp_no_model]
    }
}

// uPlayer::setLockOnTargetAngle_2 0x820CE0 (target@eax, this@esi, 3 stack arguments): turns the actor toward the
// target's +0x10 (snap or cRotateCtrl::request). For the fake target it gets a turn point instead, along the facing
// that keeps the aim within body_turn_deg (chest first). The 6 bytes replaced are `push ebp; mov ebp, esp;
// and esp, -16`.
static uintptr_t __stdcall turn_point(uintptr_t target, uintptr_t pl) {
    const TpsAim* s = aim_of(pl);
    if (!s || target != (uintptr_t)s->fake) return target;
    if (pose_walk(pl)) return target;           // the pose walk: the body faces the aim, the legs strafe
    if (!gun_action(pl)) return target;         // not the gun: face the crosshair point, as a lock-on target (melee,
                                                // Trickster: its lever direction is measured against this turn)
    const float yaw = body_yaw_for(pl, sim_of(pl, *s), base_yaw(pl));
    const glm::vec3 p = at<MtVector3>(pl, pl::mPos);
    at<MtVector3>((uintptr_t)g_turn, kTargetPos) = p + glm::vec3(std::sin(yaw), 0.0f, std::cos(yaw)) * 100.0f;
    return (uintptr_t)g_turn;
}
static uintptr_t s_turn_target = 0;
naked void detour_turn() {
    _asm {
        pushad
        push esi
        push eax
        call turn_point             // __stdcall: pops both; eax = the target to turn toward
        mov [s_turn_target], eax
        popad
        mov eax, [s_turn_target]
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        jmp dword ptr [jmp_ret_turn]
    }
}

} // namespace tps

// ---------------------------------------------------------------------------------------------------------------
using namespace tps;

std::optional<std::string> ThirdPersonAim::on_initialize() {
    const uintptr_t fn_player = (uintptr_t)&camera_player, fn_rail = (uintptr_t)&camera_rail;
    install_patch_absolute(0xB986B0, patch_player, (const char*)&fn_player, 4);   // cCameraPlayer::vftable slot 5
    for (int i = 0; i < 6; ++i)                                                    // the fixed / rail controllers' slot 5
        install_patch_absolute(kRailSlots[i], patch_rail[i], (const char*)&fn_rail, 4);
    if (!install_hook_absolute(0x52EAC0, hook_sync, &detour_sync, &jmp_ret_sync, 6)) {   // the boss cameras
        spdlog::error("ThirdPersonAim: failed to hook uDevilCamera::sync (0x52EAC0)");
        return "Failed to init ThirdPersonAim (camera hook)";
    }
    if (!install_hook_absolute(0x820AE0, hook_lock, &detour_lock, &jmp_ret_lock, 6)) {
        spdlog::error("ThirdPersonAim: failed to hook uPlayer::getLockOnTarget (0x820AE0)");
        return "Failed to init ThirdPersonAim (lock-on hook)";
    }
    if (!install_hook_absolute(0x820CE0, hook_turn, &detour_turn, &jmp_ret_turn, 6)) {
        spdlog::error("ThirdPersonAim: failed to hook uPlayer::setLockOnTargetAngle_2 (0x820CE0)");
        return "Failed to init ThirdPersonAim (turn hook)";
    }
    if (!install_hook_absolute(0x808624, hook_model, &detour_target_model, &jmp_ret_model, 6)) {
        spdlog::error("ThirdPersonAim: failed to hook the Dante shell's target check (0x808624)");
        return "Failed to init ThirdPersonAim (shell target hook)";
    }
    if (!install_hook_absolute(0x805920, hook_cmd, &detour_cmd, &jmp_ret_cmd, 5)) {
        spdlog::error("ThirdPersonAim: failed to hook uPlayer::executeCommandCheck (0x805920)");
        return "Failed to init ThirdPersonAim (virtual lock-on hook)";
    }
    if (!player_ext::hook_installed) {                  // each player's aim lives in his UPlayerExt
        if (!install_hook_absolute(player_ext::kSetupSite, hook_ext_setup, &player_ext::detour_setup, &player_ext::jmp_ret_setup, 6) ||
            !install_hook_absolute(player_ext::kDtorSite, hook_ext_dtor, &player_ext::detour_dtor, &player_ext::jmp_ret_dtor, 6)) {
            spdlog::error("ThirdPersonAim: failed to hook uPlayer::setup / ~uPlayer (player_ext)");
            return "Failed to init ThirdPersonAim (player_ext)";
        }
        player_ext::hook_installed = true;
    }
    spine_aim::add_provider(&spine_provider);           // the chest leads the aim
    net_input::set_aim_source(&sample_aim);             // online, each player's aim travels with his input
    if (!input_commands::hook_installed) {
        if (!install_hook_absolute(0x7A83B5, hook_pre, &input_commands::detour, &input_commands::jmp_ret, 8)) {
            spdlog::error("ThirdPersonAim: failed to hook uPlayer::main after executeCommandCheck (0x7A83B5)");
            return "Failed to init ThirdPersonAim (pre-check hook)";
        }
        input_commands::hook_installed = true;
    }
    input_commands::add_tick(&precheck_tick);
    if (!input_commands::post_hook_installed) {
        if (!install_hook_absolute(0x7A8453, hook_post, &input_commands::detour_post, &input_commands::jmp_ret_post, 8)) {
            spdlog::error("ThirdPersonAim: failed to hook uPlayer::main after moveAction (0x7A8453)");
            return "Failed to init ThirdPersonAim (post-action hook)";
        }
        input_commands::post_hook_installed = true;
    }
    input_commands::add_post_tick(&post_action_tick);
    return Mod::on_initialize();
}

// API 44 aim_view: the request (renewed every tick of the move) and the crosshair point once the camera aims
void tps::request_view(uintptr_t pl, bool crosshair) {
    if (!pl) return;
    const ULONGLONG now = GetTickCount64();
    ViewRequest* slot = nullptr;
    for (ViewRequest& request : g_view_requests)
        if (request.player == pl) { slot = &request; break; }
    if (!slot)
        for (ViewRequest& request : g_view_requests)
            if (!request.player || now - request.at >= kRequestMs) { slot = &request; break; }
    if (!slot) return;
    slot->player = pl;
    slot->at = now;
    slot->crosshair = crosshair;
}
bool tps::view_point(uintptr_t pl, float out[3]) {
    const TpsAim* s = aim_of(pl);
    if (!s || !requested(pl) || !aiming(s)) return false;
    out[0] = s->aim[0]; out[1] = s->aim[1]; out[2] = s->aim[2];
    return true;
}

void ThirdPersonAim::on_frame(fmilliseconds& dt) {
    ++g_frame;
    if ((!mod_enabled && !any_requested()) || !crosshair) return;
    // each aiming player's crosshair in the middle of his view (the whole screen without a split; a view in
    // ViewportWindow's window, or none on screen, gets none)
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const ImU32 white = IM_COL32(255, 255, 255, 230), black = IM_COL32(0, 0, 0, 160);
    const float gap = 4.0f, len = 9.0f;
    const ImVec2 dirs[4] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
    for (int i = 0; i < player_info::count(); ++i) {
        const TpsAim* s = aim_of(player_info::player(i));
        float r[4];
        if (!aiming(s) || !player_info::view_rect(i, r) || !crosshair_wanted(player_info::player(i))) continue;
        const ImVec2 c(size.x * (r[0] + r[2]) * 0.5f, size.y * (r[1] + r[3]) * 0.5f);
        for (const ImVec2& d : dirs) {
            const ImVec2 a(c.x + d.x * gap, c.y + d.y * gap), b(c.x + d.x * (gap + len), c.y + d.y * (gap + len));
            dl->AddLine(a, b, black, 4.0f);
            dl->AddLine(a, b, white, 2.0f);
        }
        dl->AddCircleFilled(c, 2.0f, s->hit ? IM_COL32(255, 80, 80, 230) : white);
    }
}

void ThirdPersonAim::on_gui_frame(int display) {
    if (display != DISPLAY_SYSTEM_A) return;
    ImGui::Checkbox(_("Third-person aim"), &mod_enabled);
    ImGui::SameLine();
    help_marker(_("Hold the right mouse button to aim over the shoulder with the mouse; the left mouse button fires the gun. "
                  "The bullets, the body turn and the up / down aim go to where the crosshair points (a red dot: it is on a "
                  "surface). In co-op every player aims with his own gamepad (the combination below and his right stick), and "
                  "the player with the keyboard also with the mouse; each gets the shoulder camera and crosshair in his own view. "
                  "Online each player aims with his own mouse or pad."));
    if (!mod_enabled) return;
    ImGui::Indent(lineIndent);
    ImGui::Checkbox(_("Toggle aim"), &toggle_aim);
    ImGui::SameLine();
    help_marker(_("Off: aim while the right mouse button (or the gamepad combination) is held. On: each press turns aiming on or off."));
    ImGui::Checkbox(_("Mouse"), &use_mouse);
    ImGui::SameLine();
    help_marker(_("Right mouse button aims, the mouse turns the camera, the left button fires (and charges while held). In co-op "
                  "the mouse belongs to the player with the keyboard (Coop's Keyboard setting)."));
    ImGui::SameLine();
    ImGui::Checkbox(_("Gamepad"), &use_pad);
    ImGui::SameLine();
    help_marker(_("The button combination below aims, the right stick turns the camera; the gun button fires and charges as usual. "
                  "In co-op each player uses his own pad, with the same combination."));
    if (use_pad) {
        ImGui::Text(_("Aim combination: %s (pad bits %08X)"), pad_combo ? _("set") : _("none"), pad_combo);
        ImGui::SameLine();
        if (g_capturing) {
            ImGui::Text(_("- press the buttons together, then let go (%08X)"), g_capture_bits);
            ImGui::SameLine();
            if (ImGui::Button(_("Cancel"))) { g_capturing = false; g_capture_bits = 0; g_capture_player = 0; }
        } else {
            if (ImGui::Button(_("Capture"))) { g_capturing = true; g_capture_bits = 0; g_capture_player = 0; }
            ImGui::SameLine();
            if (ImGui::Button(_("Clear"))) pad_combo = 0;
        }
        ImGui::SameLine();
        help_marker(_("Capture, then on a gamepad (in co-op, any player's: the first to press) press every button of the "
                      "combination together and let go: those buttons, all held, aim. The buttons still do their own thing in the game, so pick ones that don't get in the way (the "
                      "stick clicks, say). Leave lock-on out: holding lock-on while aiming hands the target back to the game."));
        ImGui::SliderFloat(_("Right stick speed"), &pad_speed_deg, 0.5f, 10.0f, "%.1f");
        ImGui::SameLine();
        help_marker(_("Degrees per frame the camera turns at full deflection."));
        ImGui::SliderFloat(_("Right stick dead zone"), &pad_deadzone, 0.0f, 100.0f, "%.0f");
        ImGui::SameLine();
        help_marker(_("Stick deflection (0-128) below which the camera doesn't turn."));
        ImGui::Checkbox(_("Invert stick X"), &pad_invert_x);
        ImGui::SameLine();
        ImGui::Checkbox(_("Invert stick Y"), &pad_invert_y);
    }
    ImGui::SliderFloat(_("Mouse sensitivity"), &sensitivity, 0.0005f, 0.01f, "%.4f");
    ImGui::Checkbox(_("Invert X"), &invert_x);
    ImGui::SameLine();
    ImGui::Checkbox(_("Invert Y"), &invert_y);
    ImGui::SliderFloat(_("Camera distance"), &distance, 50.0f, 600.0f, "%.0f");
    ImGui::SliderFloat(_("Camera height"), &height, 50.0f, 300.0f, "%.0f");
    ImGui::SliderFloat(_("Shoulder offset"), &shoulder, -150.0f, 150.0f, "%.0f");
    ImGui::SameLine();
    help_marker(_("Centimetres to the right of the character; negative puts the camera over the left shoulder."));
    ImGui::SliderFloat(_("Aim range"), &range, 1000.0f, 20000.0f, "%.0f");
    ImGui::SliderFloat(_("Look up limit"), &pitch_up_deg, 10.0f, 89.0f, "%.0f");
    ImGui::SliderFloat(_("Look down limit"), &pitch_down_deg, 10.0f, 89.0f, "%.0f");
    ImGui::Checkbox(_("Crosshair"), &crosshair);
    ImGui::Checkbox(_("Camera collision"), &cam_collision);
    ImGui::SameLine();
    help_marker(_("The camera comes in front of walls between it and the character instead of looking through them, and eases "
                  "back out when the way is clear."));
    if (cam_collision) ImGui::SliderFloat(_("Collision margin"), &collision_margin, 0.0f, 60.0f, "%.0f");
    ImGui::SliderFloat(_("Strafe speed"), &strafe_speed, 1.0f, 2.5f, "%.2fx");
    ImGui::SameLine();
    help_marker(_("How much faster than the game's gun-pose walk the strafing walk goes while aiming (its steps play faster to "
                  "match). 1 = the game's own pace."));
    ImGui::Checkbox(_("Aim counts as lock-on"), &virtual_lockon);
    ImGui::SameLine();
    help_marker(_("While aiming, moves treat the crosshair point as a locked-on target: lock-on + direction + melee moves (Stinger, "
                  "High Time ...), directional dodges and rolls, Trickster dashes and the moves' homing go by the crosshair. The "
                  "real lock-on (camera, HUD, enemy switching) stays off. Nero's Snatch and Buster still reach for the enemy the "
                  "game picks, since they need an enemy to grab."));
    ImGui::Checkbox(_("Gun up while aiming"), &gun_pose);
    ImGui::SameLine();
    help_marker(_("Aiming holds the game's gun pose: the gun stays raised between shots and, moving, the character walks in the "
                  "gun pose's strafing walk facing the crosshair. Guns that have no pose (Coyote-A, Pandora) keep their usual "
                  "stance. Not on the wall run."));
    ImGui::SliderFloat(_("Gun blend (frames)"), &gun_blend, 0.0f, 20.0f, "%.0f");
    ImGui::SameLine();
    help_marker(_("While aiming, the gun's upper-body motions (raising it, each shot, back to the pose) cut in at full strength and "
                  "the gap from the old pose fades out over this many frames, so the recoil plays out and nothing snaps. 0 = the "
                  "game's own blends."));
    ImGui::Checkbox(_("Charge shots"), &charge_shots);
    ImGui::SameLine();
    help_marker(_("Holding the left mouse button charges the gun as holding the gun button does (Blue Rose levels at 1, 4 and 7 "
                  "seconds; Ebony & Ivory's charge shot), with the game's charge effects; letting go fires the charge shot. "
                  "The levels you haven't unlocked don't fire. Not on the wall run, which has no charge shots."));
    ImGui::Checkbox(_("Chest leads the aim"), &spine_twist);
    ImGui::SameLine();
    help_marker(_("The spine twists toward the aim (on its lower and upper spine joints, within their limits) and the body turns "
                  "only when the aim is more than the body-turn angle off its facing."));
    ImGui::SliderFloat(_("Body turn angle"), &body_turn_deg, 0.0f, 90.0f, "%.0f");
    ImGui::SameLine();
    help_marker(_("Degrees between the aim and the body's facing before the body turns. 0 = the body always faces the aim. Keep it "
                  "within what the spine can twist: 20 + 25 = 45 degrees on its lower and upper joints."));
    ImGui::SliderFloat(_("Body turn speed"), &turn_speed_deg, 1.0f, 90.0f, "%.0f");
    ImGui::SameLine();
    help_marker(_("Degrees per frame the body turns while standing still (the game's own gun turn is 24)."));
    ImGui::Checkbox(_("Readout"), &readout);
    ImGui::SameLine();
    help_marker(_("Debug lines per player: the aim, the aim point, the body's facing against the aim, the charge."));
    if (readout) {
        for (int i = 0; i < player_info::count(); ++i) {
            const uintptr_t pl = player_info::player(i);
            const TpsAim* s = aim_of(pl);
            if (!s) { ImGui::Text("P%d: no aim state (set up before dmc4_hook loaded?)", i + 1); continue; }
            ImGui::Text("P%d%s: aiming %s | yaw %.1f pitch %.1f | aim (%.0f, %.0f, %.0f) %s | target handed %s | camera out %.2f | charge %.0f",
                        i + 1, player_info::has_keyboard(pl) ? " (keyboard)" : "", aiming(s) ? "yes" : "no",
                        s->yaw * 180.0f / kPi, s->pitch * 180.0f / kPi, s->aim[0], s->aim[1], s->aim[2], s->hit ? "hit" : "far",
                        at<uintptr_t>(pl, kpLockTarget) == (uintptr_t)s->fake ? "yes" : "no", s->cam_frac, s->charge);
            ImGui::Text("    facing %.0f | aim yaw %.0f | aim off the facing %.0f | upper %d lower %d",
                        at<float>(pl, pl::mRotateNow) * 180.0f / kPi, aim_yaw(pl, sim_of(pl, *s)) * 180.0f / kPi,
                        wrap_pi(aim_yaw(pl, sim_of(pl, *s)) - at<float>(pl, pl::mRotateNow)) * 180.0f / kPi, at<int>(pl, kBdyUpperNo),
                        at<int>(pl, pl::mBdyActionLowerNo));
        }
        spine_aim::draw_readout(player_info::keyboard_player());
    }
    ImGui::Unindent(lineIndent);
}

void ThirdPersonAim::on_config_load(const utility::Config& cfg) {
    mod_enabled    = cfg.get<bool>("tps_aim").value_or(mod_enabled);
    sensitivity    = cfg.get<float>("tps_sensitivity").value_or(sensitivity);
    invert_x       = cfg.get<bool>("tps_invert_x").value_or(invert_x);
    invert_y       = cfg.get<bool>("tps_invert_y").value_or(invert_y);
    distance       = cfg.get<float>("tps_distance").value_or(distance);
    height         = cfg.get<float>("tps_height").value_or(height);
    shoulder       = cfg.get<float>("tps_shoulder").value_or(shoulder);
    range          = cfg.get<float>("tps_range").value_or(range);
    pitch_up_deg   = cfg.get<float>("tps_pitch_up").value_or(pitch_up_deg);
    pitch_down_deg = cfg.get<float>("tps_pitch_down").value_or(pitch_down_deg);
    crosshair      = cfg.get<bool>("tps_crosshair").value_or(crosshair);
    toggle_aim     = cfg.get<bool>("tps_toggle").value_or(toggle_aim);
    cam_collision  = cfg.get<bool>("tps_cam_collision").value_or(cam_collision);
    collision_margin = cfg.get<float>("tps_collision_margin").value_or(collision_margin);
    gun_pose       = cfg.get<bool>("tps_gun_pose").value_or(gun_pose);
    strafe_speed   = cfg.get<float>("tps_strafe_speed").value_or(strafe_speed);
    gun_blend      = cfg.get<float>("tps_gun_blend").value_or(gun_blend);
    use_mouse      = cfg.get<bool>("tps_mouse").value_or(use_mouse);
    use_pad        = cfg.get<bool>("tps_pad").value_or(use_pad);
    pad_combo      = (uint32_t)cfg.get<int>("tps_pad_combo").value_or((int)pad_combo);
    pad_speed_deg  = cfg.get<float>("tps_pad_speed").value_or(pad_speed_deg);
    pad_deadzone   = cfg.get<float>("tps_pad_deadzone").value_or(pad_deadzone);
    pad_invert_x   = cfg.get<bool>("tps_pad_invert_x").value_or(pad_invert_x);
    pad_invert_y   = cfg.get<bool>("tps_pad_invert_y").value_or(pad_invert_y);
    readout        = cfg.get<bool>("tps_readout").value_or(readout);
    virtual_lockon = cfg.get<bool>("tps_virtual_lockon").value_or(virtual_lockon);
    charge_shots   = cfg.get<bool>("tps_charge").value_or(charge_shots);
    spine_twist    = cfg.get<bool>("tps_spine_twist").value_or(spine_twist);
    body_turn_deg  = cfg.get<float>("tps_body_turn").value_or(body_turn_deg);
    turn_speed_deg = cfg.get<float>("tps_turn_speed").value_or(turn_speed_deg);
}

void ThirdPersonAim::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("tps_aim", mod_enabled);
    cfg.set<float>("tps_sensitivity", sensitivity);
    cfg.set<bool>("tps_invert_x", invert_x);
    cfg.set<bool>("tps_invert_y", invert_y);
    cfg.set<float>("tps_distance", distance);
    cfg.set<float>("tps_height", height);
    cfg.set<float>("tps_shoulder", shoulder);
    cfg.set<float>("tps_range", range);
    cfg.set<float>("tps_pitch_up", pitch_up_deg);
    cfg.set<float>("tps_pitch_down", pitch_down_deg);
    cfg.set<bool>("tps_crosshair", crosshair);
    cfg.set<bool>("tps_toggle", toggle_aim);
    cfg.set<bool>("tps_cam_collision", cam_collision);
    cfg.set<float>("tps_collision_margin", collision_margin);
    cfg.set<bool>("tps_gun_pose", gun_pose);
    cfg.set<float>("tps_strafe_speed", strafe_speed);
    cfg.set<float>("tps_gun_blend", gun_blend);
    cfg.set<bool>("tps_mouse", use_mouse);
    cfg.set<bool>("tps_pad", use_pad);
    cfg.set<int>("tps_pad_combo", (int)pad_combo);
    cfg.set<float>("tps_pad_speed", pad_speed_deg);
    cfg.set<float>("tps_pad_deadzone", pad_deadzone);
    cfg.set<bool>("tps_pad_invert_x", pad_invert_x);
    cfg.set<bool>("tps_pad_invert_y", pad_invert_y);
    cfg.set<bool>("tps_readout", readout);
    cfg.set<bool>("tps_virtual_lockon", virtual_lockon);
    cfg.set<bool>("tps_charge", charge_shots);
    cfg.set<bool>("tps_spine_twist", spine_twist);
    cfg.set<float>("tps_body_turn", body_turn_deg);
    cfg.set<float>("tps_turn_speed", turn_speed_deg);
}
