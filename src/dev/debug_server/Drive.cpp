#include "Tools.hpp"
#include "Server.hpp"
#include "Memory.hpp"
#include "../../sdk/Cam.hpp"
#include "../../sdk/Players.hpp"
#include "../../sdk/FrameHooks.hpp"
#include "../../sdk/Devil4.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// move_to and camera (the user, 2026-11-30: "a helper for pathing the character independent of the camera ... same for
// camera, just give yourself free cam"; a free camera might misbehave under RTX Remix).
//
// move_to walks player 1 through world points with the game's own movement (animations, collision, slopes): every
// game frame the left stick is the way to the next point in the frame of the main view's camera (its forward on the
// ground from mCameraPos -> mTargetPos, its right from sCamera viewport 0's view matrix, x sign(P00) as PostFX does),
// turned by a correction learnt from where the player actually went (the angle between the way he was sent and the way
// he moved, once he runs straight), so a camera that maps the stick another way (a boss camera, this free camera)
// still gets him there. Input.cpp writes the stick after sDevil4Pad::move (stick_override), as the input tool's.
//
// camera puts the game's own free camera unit (uFreeCamera) on the main view and holds it at a place or following a
// player until released (see the camera section).

namespace debug_server {
namespace {

using namespace mem;

constexpr uintptr_t kCameraInstance = 0x00E552D4;   // sCamera::mpInstance
constexpr uintptr_t kCamFov = 0x24, kCamPos = 0x30, kCamUp = 0x40, kCamTarget = 0x50;
constexpr uintptr_t kActorPos = 0x30;               // uActor mPos (the feet)

struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 v3_of(const json& j, const char* what, bool ground = false) {
    if (!j.is_array() || !(j.size() == 3 || (ground && j.size() == 2)))
        throw std::runtime_error(std::string(what) + (ground ? ": [x, z] or [x, y, z]" : ": [x, y, z]"));
    if (j.size() == 2) return V3{j[0].get<float>(), 0.0f, j[1].get<float>()};
    return V3{j[0].get<float>(), j[1].get<float>(), j[2].get<float>()};
}
json js(const V3& v) { return json::array({v.x, v.y, v.z}); }

uintptr_t main_camera() {   // sCamera viewport 0's camera (the main view)
    const uintptr_t s = rd_ptr(kCameraInstance);
    if (!s) return 0;
    const auto* sc = reinterpret_cast<const sCamera*>(s);
    return rd_ptr(reinterpret_cast<uintptr_t>(&sc->viewports[0].mpCamera));
}

bool player_pos(int index, V3& out) {
    const uintptr_t p = player_info::player(index);
    return p && rd(p + kActorPos, out);
}

// ---- move_to ----

float ang(float ux, float uz, float vx, float vz) { return std::atan2(ux * vz - uz * vx, ux * vx + uz * vz); }

struct Move {
    std::vector<V3> points;
    float radius = 40.0f, speed = 1.0f;
    int max_frames = 1200;
    int index = 0, frames = 0;
    bool active = false;
    std::string result;            // "reached", "stuck", "timeout", "stopped", "no player"
    float theta = 0.0f;            // the mapping's correction (rad)
    bool has_last = false;
    V3 last{};
    float want_x = 0, want_z = 0;  // last frame's wanted way (unit, ground)
    int straight = 0;              // frames the wanted way has held still
    float best = 1e30f;            // the closest to the current point so far
    int best_frame = 0;
    V3 end{};
};
std::mutex g_move_mutex;
Move g_move;   // guarded

void finish(Move& m, const char* why, const V3& at) {
    m.active = false;
    m.result = why;
    m.end = at;
    stick_override(false, 0.0f, 0.0f);
}

void move_frame() {
    std::lock_guard<std::mutex> lock(g_move_mutex);
    Move& m = g_move;
    if (!m.active) return;
    V3 cur;
    if (!player_pos(0, cur)) { finish(m, "no player", V3{}); return; }
    ++m.frames;
    // learn the mapping: the way he moved against the way he was sent, once that way has held and he runs
    if (m.has_last && m.straight >= 8) {
        const float mx = cur.x - m.last.x, mz = cur.z - m.last.z;
        if (std::hypot(mx, mz) > 2.0f) {
            const float e = ang(m.want_x, m.want_z, mx, mz);
            m.theta = std::remainder(m.theta + 0.15f * e, 6.2831853f);
        }
    }
    m.last = cur;
    m.has_last = true;
    // the point to make for
    const V3* p = &m.points[m.index];
    float dx = p->x - cur.x, dz = p->z - cur.z, dist = std::hypot(dx, dz);
    while (dist < m.radius) {
        if (m.index + 1 >= (int)m.points.size()) { finish(m, "reached", cur); return; }
        ++m.index;
        p = &m.points[m.index];
        dx = p->x - cur.x, dz = p->z - cur.z, dist = std::hypot(dx, dz);
        m.best = 1e30f;
        m.best_frame = m.frames;
    }
    if (m.frames > m.max_frames) { finish(m, "timeout", cur); return; }
    if (dist < m.best - 15.0f) { m.best = dist; m.best_frame = m.frames; }
    if (m.frames - m.best_frame > 120) { finish(m, "stuck", cur); return; }
    const float wx = dx / dist, wz = dz / dist;
    m.straight = (std::fabs(ang(m.want_x, m.want_z, wx, wz)) < 0.05f) ? m.straight + 1 : 0;
    m.want_x = wx;
    m.want_z = wz;
    // the camera's ground frame
    const uintptr_t cam = main_camera();
    const uintptr_t s = rd_ptr(kCameraInstance);
    V3 cp, ct;
    if (!cam || !s || !rd(cam + kCamPos, cp) || !rd(cam + kCamTarget, ct)) { stick_override(false, 0, 0); return; }
    float fx = ct.x - cp.x, fz = ct.z - cp.z;
    const float fl = std::hypot(fx, fz);
    if (fl < 1e-3f) { stick_override(false, 0, 0); return; }
    fx /= fl;
    fz /= fl;
    const auto* sc = reinterpret_cast<const sCamera*>(s);
    MtMatrix V{}, P{};
    rd(reinterpret_cast<uintptr_t>(&sc->viewports[0].mViewMat), V);
    rd(reinterpret_cast<uintptr_t>(&sc->viewports[0].mProjMat), P);
    float rx = V.m1.x, rz = V.m3.x;
    const float rl = std::hypot(rx, rz);
    if (rl > 1e-3f) {
        const float sgn = P.m1.x < 0.0f ? -1.0f : 1.0f;
        rx = rx / rl * sgn;
        rz = rz / rl * sgn;
    } else {   // looking straight down: right = forward turned a quarter
        rx = fz;
        rz = -fx;
    }
    // sent way = wanted way turned back by the learnt correction
    const float c = std::cos(-m.theta), sn = std::sin(-m.theta);
    const float sx = wx * c - wz * sn, sz = wx * sn + wz * c;
    float stick_x = sx * rx + sz * rz, stick_y = sx * fx + sz * fz;
    const float sl = std::hypot(stick_x, stick_y);
    if (sl > 1e-4f) { stick_x /= sl; stick_y /= sl; }
    // the full stick to the end: eased below ~0.5 it didn't move Nero, and walks stopped ~90 cm short (2026-11-30)
    stick_override(true, stick_x * m.speed, stick_y * m.speed);
}

json move_status_locked(const Move& m) {
    V3 cur;
    const bool have = player_pos(0, cur);
    return json{{"active", m.active}, {"result", m.result.empty() ? json() : json(m.result)}, {"point", m.index},
                {"points", m.points.size()}, {"frames", m.frames}, {"position", have ? js(cur) : json()},
                {"correction_deg", m.theta * 57.29578f}};
}

bool wait_until(const std::function<bool()>& done, double seconds) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (!done()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

json move_to_tool(const json& a) {
    if (a.value("stop", false)) {
        std::lock_guard<std::mutex> lock(g_move_mutex);
        if (g_move.active) finish(g_move, "stopped", V3{});
        return move_status_locked(g_move);
    }
    std::vector<V3> pts;
    if (a.contains("path")) {
        if (!a["path"].is_array() || a["path"].empty()) throw std::runtime_error("path: a list of [x, z] or [x, y, z] points");
        for (const json& p : a["path"]) pts.push_back(v3_of(p, "path point", true));
    } else if (a.contains("to")) {
        pts.push_back(v3_of(a["to"], "to", true));
    } else {
        std::lock_guard<std::mutex> lock(g_move_mutex);
        return move_status_locked(g_move);   // no arguments: the state
    }
    if (!player_info::player(0)) throw std::runtime_error("no player (move_to needs a mission's room)");
    const double timeout = std::clamp(a.value("timeout", 20.0), 1.0, 300.0);
    {
        std::lock_guard<std::mutex> lock(g_move_mutex);
        Move m;
        m.points = std::move(pts);
        m.radius = std::clamp(a.value("radius", 40.0f), 5.0f, 2000.0f);
        m.speed = std::clamp(a.value("speed", 1.0f), 0.5f, 1.0f);
        m.max_frames = static_cast<int>(timeout * 60.0);
        m.theta = g_move.theta;   // the last run's correction is a good start (same camera, same mapping)
        m.active = true;
        g_move = std::move(m);
    }
    if (!a.value("wait", true)) {
        std::lock_guard<std::mutex> lock(g_move_mutex);
        return move_status_locked(g_move);
    }
    wait_until([] {
        std::lock_guard<std::mutex> lock(g_move_mutex);
        return !g_move.active;
    }, timeout + 5.0);
    std::lock_guard<std::mutex> lock(g_move_mutex);
    if (g_move.active) finish(g_move, "timeout", V3{});
    return move_status_locked(g_move);
}

// ---- camera ----
//
// The game's own free camera unit (uFreeCamera, constructor 0x9197A0, added to move line 0x17 as DebugCam does) is put on
// the main view (sCamera viewport 0's mpCamera) in place of the game's camera, which keeps running underneath (the stick
// still maps through it) and goes back on release. Writing the game's camera itself didn't work: the place written at
// the end of the frame never reached the view (2026-11-30), uDevilCamera keeping its own view matrix.

constexpr uintptr_t kFreeCamCtor = 0x9197A0;   // uFreeCamera's constructor (stdcall, returns the unit)
constexpr uintptr_t kUnitMgr = 0x00E552CC;     // the unit manager devil4_sdk::spawn_or_something adds to
constexpr int kFreeCamLine = 0x17;             // a camera move line (DebugCam's)

struct Cam {
    bool on = false;
    int follow = -1;           // a player index, -1 = a fixed place
    V3 pos, target;            // fixed place, or offsets from the followed player's feet
    float fov = 0.0f;          // degrees, 0 = the free camera's own (copied from the game's when made)
    uintptr_t free_cam = 0;    // our uFreeCamera
    uintptr_t game_cam = 0;    // viewport 0's own camera, put back on release
    uint32_t gen = 0;          // load_gen when made: a room change drops it (its units go)
};
std::mutex g_cam_mutex;
Cam g_cam;   // guarded

uintptr_t viewport0_slot() {
    const uintptr_t s = rd_ptr(kCameraInstance);
    if (!s) return 0;
    return reinterpret_cast<uintptr_t>(&reinterpret_cast<const sCamera*>(s)->viewports[0].mpCamera);
}

void cam_forget(Cam& c) {
    c.on = false;
    c.free_cam = 0;
    c.game_cam = 0;
}

void cam_release(Cam& c) {
    if (c.free_cam && c.gen == load_gen()) {
        const uintptr_t slot = viewport0_slot();
        if (slot && rd_ptr(slot) == c.free_cam && c.game_cam) safe_write(slot, &c.game_cam, sizeof(uintptr_t));
        uint32_t flags = 0;
        if (rd(c.free_cam + 4, flags) && (flags & 7) < 3) {
            flags = (flags & ~7u) | 3u;    // BEFLAG_PRE_DELETE: sUnit deletes it
            safe_write(c.free_cam + 4, &flags, 4);
        }
    }
    cam_forget(c);
}

void cam_frame() {
    std::lock_guard<std::mutex> lock(g_cam_mutex);
    Cam& c = g_cam;
    if (!c.on) return;
    if (c.gen != load_gen()) { cam_forget(c); return; }   // a room change: the camera goes with its line
    const uintptr_t slot = viewport0_slot();
    if (!slot) return;
    const uintptr_t now = rd_ptr(slot);
    if (now != c.free_cam) {     // the game put a camera there (a cutscene, a camera change): ours goes back on top
        if (now) c.game_cam = now;
        safe_write(slot, &c.free_cam, sizeof(uintptr_t));
    }
    V3 pos = c.pos, target = c.target;
    if (c.follow >= 0) {
        V3 feet;
        if (!player_pos(c.follow, feet)) return;
        pos = V3{feet.x + c.pos.x, feet.y + c.pos.y, feet.z + c.pos.z};
        target = V3{feet.x + c.target.x, feet.y + c.target.y, feet.z + c.target.z};
    }
    const V3 up{0.0f, 1.0f, 0.0f};
    safe_write(c.free_cam + kCamPos, &pos, sizeof pos);
    safe_write(c.free_cam + kCamUp, &up, sizeof up);
    safe_write(c.free_cam + kCamTarget, &target, sizeof target);
    if (c.fov > 0.0f) safe_write(c.free_cam + kCamFov, &c.fov, sizeof(float));
}

json camera_state_locked(const Cam& c) {
    json out{{"free", c.on}};
    const uintptr_t cam = c.on ? c.free_cam : main_camera();
    V3 p, t;
    float fov = 0;
    if (cam && rd(cam + kCamPos, p) && rd(cam + kCamTarget, t) && rd(cam + kCamFov, fov)) {
        out["pos"] = js(p);
        out["target"] = js(t);
        out["fov"] = fov;
    }
    if (c.on) {
        if (c.follow >= 0) out["follow"] = c.follow + 1;
        out["free_camera"] = hex(c.free_cam);
        out["game_camera"] = hex(c.game_cam);
    }
    return out;
}

json camera_tool(const json& a) {
    std::lock_guard<std::mutex> lock(g_cam_mutex);
    Cam& c = g_cam;
    if (c.on && c.gen != load_gen()) cam_forget(c);
    if (a.value("release", false)) {
        cam_release(c);
        return camera_state_locked(c);
    }
    const bool fixed = a.contains("pos") || a.contains("target");
    const bool follow = a.contains("follow");
    if (!fixed && !follow) {
        if (a.contains("fov") && c.on) c.fov = std::clamp(a["fov"].get<float>(), 5.0f, 150.0f);
        return camera_state_locked(c);   // no place given: the state
    }
    if (fixed && follow) throw std::runtime_error("pos / target or follow, not both");
    const uintptr_t game = c.on ? c.game_cam : main_camera();
    if (!game) throw std::runtime_error("no main camera (camera needs a room)");
    V3 gp, gt, gu;
    rd(game + kCamPos, gp);
    rd(game + kCamTarget, gt);
    rd(game + kCamUp, gu);
    if (fixed) {   // a missing one keeps what the view has now
        c.pos = a.contains("pos") ? v3_of(a["pos"], "pos") : (c.on && c.follow < 0 ? c.pos : gp);
        c.target = a.contains("target") ? v3_of(a["target"], "target") : (c.on && c.follow < 0 ? c.target : gt);
        c.follow = -1;
    } else {
        const int who = a["follow"].get<int>();
        if (who < 1 || who > 4 || !player_info::player(who - 1)) throw std::runtime_error("follow: a player 1-4 in the stage");
        c.follow = who - 1;
        c.pos = a.contains("offset") ? v3_of(a["offset"], "offset") : V3{0.0f, 180.0f, -350.0f};
        c.target = a.contains("look") ? v3_of(a["look"], "look") : V3{0.0f, 100.0f, 0.0f};
    }
    c.fov = a.contains("fov") ? std::clamp(a["fov"].get<float>(), 5.0f, 150.0f) : 0.0f;
    if (!c.on) {
        using Ctor = void*(__stdcall*)();
        void* cam = reinterpret_cast<Ctor>(kFreeCamCtor)();
        if (!cam) throw std::runtime_error("uFreeCamera's constructor returned nothing");
        devil4_sdk::spawn_or_something(reinterpret_cast<void*>(kUnitMgr), static_cast<MtObject*>(cam), kFreeCamLine);
        c.free_cam = reinterpret_cast<uintptr_t>(cam);
        // start as the game's camera looks: its place, up and lens (far, near, aspect, fov at uCamera +0x18)
        safe_write(c.free_cam + kCamPos, &gp, sizeof gp);
        safe_write(c.free_cam + kCamTarget, &gt, sizeof gt);
        safe_write(c.free_cam + kCamUp, &gu, sizeof gu);
        float lens[4];
        if (rd(game + 0x18, lens)) safe_write(c.free_cam + 0x18, lens, sizeof lens);
        c.game_cam = game;
        c.gen = load_gen();
        c.on = true;
    }
    json out = camera_state_locked(c);
    out["note"] = "the view moves there from the next frame";
    return out;
}

json obj(std::initializer_list<std::pair<const char*, json>> props) {
    json p = json::object();
    for (const auto& [k, v] : props) p[k] = v;
    return json{{"type", "object"}, {"properties", p}};
}
json prop(const char* type, const char* description) { return json{{"type", type}, {"description", description}}; }

} // namespace

void drive_frame() {
    cam_frame();
    move_frame();
}

void register_drive() {
    json point = json{{"type", "array"}, {"description", "[x, z] or [x, y, z], game cm (y isn't used)"}};
    json place = json{{"type", "array"}, {"description", "[x, y, z], game cm"}};
    add_tool({"move_to",
              "Walk player 1 to a world point (to) or through points (path) with the game's own movement: the left stick "
              "is steered every frame toward the next point, whatever the camera does (it learns how the stick maps from "
              "where the player goes). Returns when the last point is within radius, the player is stuck (no progress "
              "for 2 s) or the timeout passes, unless wait = false. stop = true cancels; no arguments = the state.",
              obj({{"to", point}, {"path", json{{"type", "array"}, {"items", point}, {"description", "points in order"}}},
                   {"radius", prop("number", "cm from a point counts as there (default 40)")},
                   {"speed", prop("number", "stick 0.5-1 (default 1)")},
                   {"timeout", prop("number", "seconds (default 20)")}, {"wait", prop("boolean", "default true")},
                   {"stop", prop("boolean", "cancel the walk")}}),
              false, move_to_tool, true});
    add_tool({"camera",
              "Free camera: hold the main view at pos looking at target (game cm; a missing one keeps the camera's), or "
              "follow a player (follow 1-4) from offset (default [0, 180, -350]) looking at look (default [0, 100, 0]), "
              "both from the player's feet in world axes; fov in degrees (default: the camera's own). Written every frame "
              "until release = true; the game's camera runs underneath. No place given = the camera's state. Under RTX "
              "Remix a free camera may misbehave.",
              obj({{"pos", place}, {"target", place}, {"follow", prop("integer", "player 1-4")},
                   {"offset", place}, {"look", place}, {"fov", prop("number", "degrees")},
                   {"release", prop("boolean", "give the view back")}}),
              true, camera_tool, true});
}

} // namespace debug_server
