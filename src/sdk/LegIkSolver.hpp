#pragma once
// The foot IK's maths, with nothing of the game in it: the steps and numbers of Vibed\FootIK\README.md, which is the
// spec (Albam's preview is a port of it, checked against vectors Vibed\FootIK\leg_ik_vectors.cpp writes). FootIk.cpp feeds it.
// Game space: cm, Y up, frames.
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <algorithm>
#include <cmath>

namespace leg_ik {

struct Settings {
    float sole = 12.0f;                               // the ankle joint over the sole, standing
    float look_up = 45.0f, look_down = 45.0f;         // where the floor is looked for, round the character's height
    float leg_share = 0.985f;                         // of thigh + shin
    float hip_share = 0.3f, hip_max = 30.0f, hip_ease = 4.0f;
    float hip_rise = 30.0f, hip_level = 10.0f;        // back up: on uneven floor (or the hips bob every step), on level or none
    float level = 3.0f;                               // cm off his height a floor may be and still be level
    float settle = 3.0f;
    float swing_reach = 60.0f;                        // a swinging foot takes on the floor's height within this of the ground
    float jump_base = 3.0f, jump_slope = 1.2f;
    float tilt_max = 35.0f, tilt_full = 15.0f, tilt_none = 22.0f;     // degrees
    float lock_max = 8.0f;
};

enum Mode { FREE = 0, PLANT = 1, SWING = 2 };

struct FootIn {
    glm::vec3 hip{0}, knee{0}, ankle{0}, toe{0};      // the motion's, world
    glm::quat thigh{1, 0, 0, 0}, shin{1, 0, 0, 0}, foot{1, 0, 0, 0};   // world rotations
    bool on = false;                                  // the motion's planted bit
    bool floor = false, drawn = false;                // a floor under the ankle; from the drawn stage, not the collision
    float h = 0.0f, h_toe = 0.0f;                     // its height under the ankle, under the toe joint
    glm::vec3 normal{0, 1, 0};
};
struct In {
    float dt = 1.0f;
    float height = 0.0f;                              // the character's position, y
    bool grounded = true;
    FootIn foot[2];
};
struct FootState {
    float offset = 0.0f, rest = 0.0f;
    glm::quat tilt{1, 0, 0, 0};
    int mode = FREE;
    float floor_was = 0.0f;
    bool had_floor = false;
    glm::vec3 place_was{0};
    glm::vec3 lock{0}, slide{0};
    bool locked = false;
};
struct State {
    float drop = 0.0f;
    FootState foot[2];
};
struct FootOut {
    glm::quat thigh{1, 0, 0, 0}, shin{1, 0, 0, 0}, foot{1, 0, 0, 0};   // world rotations
    glm::vec3 knee{0}, ankle{0};
};
struct Out {
    bool changed = false;                             // false = leave the pose as it is
    float drop = 0.0f;
    FootOut foot[2];
};

inline const glm::vec3 kUp{0.0f, 1.0f, 0.0f};

inline glm::quat shortest_arc(const glm::vec3& from, const glm::vec3& to) {   // unit vectors
    const float cosine = glm::dot(from, to);
    if (cosine < -0.99999f) {
        glm::vec3 axis = glm::cross(from, std::fabs(from.x) < 0.9f ? glm::vec3(1, 0, 0) : glm::vec3(0, 0, 1));
        return glm::angleAxis(3.14159265f, glm::normalize(axis));
    }
    const glm::vec3 axis = glm::cross(from, to);
    return glm::normalize(glm::quat(1.0f + cosine, axis.x, axis.y, axis.z));
}

// step 3: the rotation a planted foot wants
inline glm::quat wanted_tilt(const FootIn& foot, const Settings& set) {
    glm::vec3 along = foot.toe - foot.ankle;
    along.y = 0.0f;
    const float length = glm::length(along);
    if (length < 1.0f) return glm::quat(1, 0, 0, 0);
    along /= length;
    const glm::vec3 across = glm::cross(kUp, along);
    const float ny = std::max(foot.normal.y, 0.2f);
    const float rise = (foot.h_toe - foot.h) / length;                  // along the foot
    const float roll = -glm::dot(foot.normal, across) / ny;             // rise per cm across it
    const glm::vec3 normal = glm::normalize(kUp - along * rise - across * roll);
    const float slope = glm::degrees(std::acos(std::clamp(normal.y, -1.0f, 1.0f)));
    float angle = std::min(slope, set.tilt_max);
    if (!foot.drawn) angle *= std::clamp((set.tilt_none - slope) / (set.tilt_none - set.tilt_full), 0.0f, 1.0f);
    if (angle < 0.01f) return glm::quat(1, 0, 0, 0);
    return glm::angleAxis(glm::radians(angle), glm::normalize(glm::cross(kUp, normal)));
}

// steps 2 to 4 and 6: once a tick
inline void advance(State& state, const In& in, const Settings& set) {
    const float keep = std::exp(-in.dt / set.settle);
    float need = 0.0f, lowest = 0.0f;
    bool planted = false, uneven = false;
    for (int side = 0; side < 2; ++side) {
        const FootIn& foot = in.foot[side];
        FootState& now = state.foot[side];
        const int mode = !in.grounded || !foot.floor ? FREE : foot.on ? PLANT : SWING;
        const float delta = foot.h - in.height;
        if (mode != FREE && std::fabs(delta) > set.level) uneven = true;
        float want = 0.0f, share = 1.0f;                            // share: how near the ground the foot is
        if (mode == PLANT) want = delta;
        else if (mode == SWING) {
            const float lifted = std::max(0.0f, foot.ankle.y - in.height - set.sole);
            const float near_floor = std::clamp(1.0f - lifted / set.swing_reach, 0.0f, 1.0f);
            share = near_floor * near_floor * (3.0f - 2.0f * near_floor);
            want = std::max(delta * share, delta - lifted);
        }
        const float travel = glm::length(glm::vec2(foot.ankle.x - now.place_was.x, foot.ankle.z - now.place_was.z));
        const bool jumped = foot.floor && now.had_floor &&
                            std::fabs(foot.h - now.floor_was) > set.jump_base + set.jump_slope * travel;
        const bool entered = mode == PLANT && now.mode != PLANT;
        if (mode != now.mode || jumped) now.rest = now.offset - want;
        now.rest *= keep;
        now.offset = want + now.rest;

        const glm::quat tilt = mode == PLANT ? wanted_tilt(foot, set) : glm::quat(1, 0, 0, 0);
        now.tilt = glm::normalize(glm::slerp(now.tilt, tilt, 1.0f - keep));

        if (entered && set.lock_max > 0.0f) {
            now.lock = foot.ankle + now.slide;                      // where it is drawn as it lands
            now.locked = true;
        }
        if (mode != PLANT) now.locked = false;
        if (now.locked) {
            glm::vec3 hold = now.lock - foot.ankle;
            hold.y = 0.0f;
            if (glm::length(hold) > set.lock_max) now.locked = false;
            else now.slide = hold;
        }
        if (!now.locked) now.slide *= keep;

        now.mode = mode;
        now.had_floor = foot.floor;
        now.floor_was = foot.h;
        now.place_was = foot.ankle;

        if (mode != FREE) {                                         // a foot coming down brings the hips down with it
            const glm::vec3 target = foot.ankle + now.slide + kUp * now.offset;
            const float leg = glm::length(foot.knee - foot.hip) + glm::length(foot.ankle - foot.knee);
            const float reach = std::max(set.leg_share * leg, glm::length(foot.ankle - foot.hip));
            const float x = foot.hip.x - target.x, z = foot.hip.z - target.z;
            const float over = foot.hip.y - (target.y + std::sqrt(std::max(0.0f, reach * reach - x * x - z * z)));
            need = std::max(need, over * share);
            if (mode == PLANT) {
                lowest = planted ? std::min(lowest, now.offset) : now.offset;
                planted = true;
            }
        }
    }
    need = std::max(need, set.hip_share * std::max(0.0f, -lowest));
    need = std::clamp(need, 0.0f, set.hip_max);
    state.drop += (need - state.drop) * (1.0f - std::exp(-in.dt / (need > state.drop ? set.hip_ease : uneven ? set.hip_rise : set.hip_level)));
}

// the rotation that takes the bone `from` with its plane's side axis onto `to` with its own (all unit, side _|_ bone)
inline glm::quat frame_turn(const glm::vec3& from, const glm::vec3& side_from, const glm::vec3& to, const glm::vec3& side_to) {
    const glm::mat3 a(from, side_from, glm::cross(from, side_from)), b(to, side_to, glm::cross(to, side_to));
    return glm::normalize(glm::quat_cast(b * glm::transpose(a)));
}

// steps 5 and 7: every pose pass
inline Out solve(const State& state, const In& in, const Settings& set) {
    Out out;
    out.drop = state.drop;
    out.changed = state.drop > 0.05f;
    for (const FootState& foot : state.foot)
        if (std::fabs(foot.offset) > 0.05f || glm::length(foot.slide) > 0.05f || std::fabs(foot.tilt.w) < 0.9999999f)
            out.changed = true;
    for (int side = 0; side < 2; ++side) {
        const FootIn& foot = in.foot[side];
        const FootState& now = state.foot[side];
        FootOut& to = out.foot[side];
        to.thigh = foot.thigh; to.shin = foot.shin; to.foot = foot.foot; to.knee = foot.knee; to.ankle = foot.ankle;
        if (!out.changed) continue;
        const glm::vec3 hip = foot.hip - kUp * state.drop;
        const glm::vec3 target = foot.ankle + now.slide + kUp * now.offset;
        const float l1 = glm::length(foot.knee - foot.hip), l2 = glm::length(foot.ankle - foot.knee);
        const float straight = glm::length(foot.ankle - foot.hip);
        const float reach = std::max(set.leg_share * (l1 + l2), straight);
        const float far_off = glm::length(target - hip);
        if (l1 < 1.0f || l2 < 1.0f || straight < 1.0f || far_off < 1.0f) continue;
        const float d = std::clamp(far_off, std::fabs(l1 - l2) + 1.0f, reach);
        const glm::vec3 u0 = (foot.ankle - foot.hip) / straight, u = (target - hip) / far_off;
        glm::vec3 v0 = foot.knee - foot.hip;
        v0 -= u0 * glm::dot(v0, u0);
        if (glm::length(v0) < 0.5f) {                               // straight: it would bend the way the foot points
            v0 = foot.toe - foot.ankle;
            v0 -= u0 * glm::dot(v0, u0);
        }
        if (glm::length(v0) < 1e-3f) continue;
        v0 = glm::normalize(v0);
        const glm::vec3 v = glm::normalize(shortest_arc(u0, u) * v0);
        const float cosine = std::clamp((l1 * l1 + d * d - l2 * l2) / (2.0f * l1 * d), -1.0f, 1.0f);
        to.knee = hip + l1 * (cosine * u + std::sqrt(1.0f - cosine * cosine) * v);
        to.ankle = hip + d * u;
        const glm::vec3 side0 = glm::normalize(glm::cross(u0, v0)), side1 = glm::normalize(glm::cross(u, v));
        // the animated bones lie in the plane only up to the straight leg's fallback: take the side axis off them
        const auto turn = [&](const glm::vec3& from, const glm::vec3& onto) {
            const glm::vec3 a = glm::normalize(side0 - from * glm::dot(side0, from));
            const glm::vec3 b = glm::normalize(side1 - onto * glm::dot(side1, onto));
            return frame_turn(from, a, onto, b);
        };
        to.thigh = glm::normalize(turn((foot.knee - foot.hip) / l1, (to.knee - hip) / l1) * foot.thigh);
        to.shin = glm::normalize(turn((foot.ankle - foot.knee) / l2, glm::normalize(to.ankle - to.knee)) * foot.shin);
        to.foot = glm::normalize(now.tilt * foot.foot);
    }
    return out;
}

} // namespace leg_ik
