#include "BladePath.hpp"
#include "Devil4.hpp"
#include "FrameHooks.hpp"
#include "../dev/debug_server/Memory.hpp"
#include "sUnit.hpp"
#include "TestSwitch.hpp"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <cstring>
#include <vector>

namespace blade_path {
namespace {

template <typename T> T& at(uintptr_t object, uintptr_t offset) { return *reinterpret_cast<T*>(object + offset); }

// cCollisionGroup: +0x98 what it hangs on (+0xDC the model its shapes follow), +0x40 the shape that touched
constexpr uintptr_t kGroupOwner = 0x98, kOwnerModel = 0xDC, kGroupStruck = 0x40;
// the shape: +0x4 its .col entry (+0x4 the joint's number), its joint's world matrix of now and of its last update (rows)
constexpr uintptr_t kShapeEntry = 0x04, kEntryJoint = 0x04, kShapeNow = 0x40, kShapeBefore = 0xC0, kShapeHasBefore = 0x108;
// uModel
constexpr uintptr_t kJointCount = 0x2E0, kJoints = 0x2E4, kJointTable = 0x2E8, kJointSize = 0x90, kJointWorld = 0x50;
constexpr int kPlayerLine = 13, kMostModels = 8, kMostJoints = 255;

// A player's shapes are updated twice a tick (uCollisionMgr::updateWorldMatrix 0x50D090, again after the push out of walls and
// enemies), so their "last update" is only that push: where the joints of his model were at the end of the last tick is kept
struct Pose { uintptr_t model; uint64_t frame; std::vector<float> joints; };
Pose g_poses[kMostModels];

void on_frame(void*) {
    sUnit* units = devil4_sdk::get_sUnit();
    if (!units) return;
    const uint64_t now = frame_hooks::frames();
    int kept = 0, walked = 0;
    for (cUnit* unit = reinterpret_cast<cUnit*>(units->mMoveLine[kPlayerLine].mTop); unit && kept < kMostModels && walked < 256;
         unit = unit->mp_next_unit, ++walked) {
        const uintptr_t model = reinterpret_cast<uintptr_t>(unit);
        // (by the game's class tree: a plugin's character has a vtable of its own)
        const uintptr_t dti = debug_server::mem::dti_of(model);
        if (!dti || !debug_server::mem::dti_is_a(dti, "uplayer")) continue;
        const uint32_t count = at<uint32_t>(model, kJointCount);
        const uintptr_t joints = at<uintptr_t>(model, kJoints);
        if (!joints || !count || count > kMostJoints) continue;
        Pose& pose = g_poses[kept++];
        pose.model = model;
        pose.frame = now;
        pose.joints.resize(count * 16);
        for (uint32_t joint = 0; joint < count; ++joint)
            std::memcpy(&pose.joints[joint * 16], reinterpret_cast<const void*>(joints + joint * kJointSize + kJointWorld), 64);
    }
}

const Pose* pose_of(uintptr_t model) {
    for (const Pose& pose : g_poses) if (model && pose.model == model && frame_hooks::frames() - pose.frame <= 2) return &pose;
    return nullptr;
}
// the joint's world matrix in that pose, by its number
const float* joint_then(const Pose& pose, int number) {
    const uint8_t* table = at<const uint8_t*>(pose.model, kJointTable);
    if (number < 0 || number > 255 || !table) return nullptr;
    const size_t joint = table[number];
    return joint * 16 + 16 <= pose.joints.size() ? &pose.joints[joint * 16] : nullptr;
}

// how a point fixed to a joint moved, from its matrices then and now
bool carried(const float* point, const float* now, const float* before, float* path) {
    float there[3];                                       // the point, on the joint
    for (int row = 0; row < 3; ++row) {
        const float* side = now + 4 * row;
        const float length = side[0] * side[0] + side[1] * side[1] + side[2] * side[2];
        if (length < 1e-6f) return false;
        there[row] = ((point[0] - now[12]) * side[0] + (point[1] - now[13]) * side[1] + (point[2] - now[14]) * side[2]) / length;
    }
    for (int axis = 0; axis < 3; ++axis)
        path[axis] = point[axis] - (there[0] * before[axis] + there[1] * before[4 + axis] + there[2] * before[8 + axis] + before[12 + axis]);
    return true;
}

// Many of a player's cuts hit with a shape on his body rather than on the blade: the weapon in his right hand (joint 150, the
// blade along its +Z), where it is nearest to the point
constexpr int kWeaponJoint = 150;
constexpr float kBladeLength = 110.0f, kStill = 15.0f;    // cm; cm a tick: a shape slower than this isn't the blade
bool weapon_path(const Pose& pose, const float* point, float* path) {
    const float* before = joint_then(pose, kWeaponJoint);
    if (!before) return false;
    const uint8_t* table = at<const uint8_t*>(pose.model, kJointTable);
    const float* now = reinterpret_cast<const float*>(at<uintptr_t>(pose.model, kJoints) + table[kWeaponJoint] * kJointSize + kJointWorld);
    const float length = now[8] * now[8] + now[9] * now[9] + now[10] * now[10];
    if (length < 1e-6f) return false;
    const float along = ((point[0] - now[12]) * now[8] + (point[1] - now[13]) * now[9] + (point[2] - now[14]) * now[10]) / length;
    const float reach = std::clamp(along, 0.0f, kBladeLength);
    const float on_blade[3] = {now[12] + now[8] * reach, now[13] + now[9] * reach, now[14] + now[10] * reach};
    return carried(on_blade, now, before, path);
}

} // namespace

bool install() {
    static const bool installed = frame_hooks::install() && frame_hooks::add(frame_hooks::FRAME_END, &on_frame, nullptr, "BladePath") > 0;
    return installed;
}

void through(uintptr_t group, const float* point, float* path) {
    std::fill(path, path + 3, 0.0f);
    const uintptr_t shape = group ? at<uintptr_t>(group, kGroupStruck) : 0, owner = group ? at<uintptr_t>(group, kGroupOwner) : 0;
    if (!shape) return;
    const Pose* pose = pose_of(owner ? at<uintptr_t>(owner, kOwnerModel) : 0);
    const uintptr_t entry = at<uintptr_t>(shape, kShapeEntry);
    const float* before = pose ? joint_then(*pose, entry ? at<int32_t>(entry, kEntryJoint) : -1)
                               : at<uint8_t>(shape, kShapeHasBefore) ? &at<float>(shape, kShapeBefore) : nullptr;   // a shell, an enemy
    static const bool log = test_switch("DMC4_BLADE_LOG") != nullptr;
    if (log) {
        const uintptr_t model = owner ? at<uintptr_t>(owner, kOwnerModel) : 0;
        spdlog::info("BladePath: owner {:x} model {:x} (vtable {:x}) pose {} joint {} | kept {:x} at {} of {}", owner, model, model ? at<uint32_t>(model, 0) : 0,
                     pose != nullptr, entry ? at<int32_t>(entry, kEntryJoint) : -1, g_poses[0].model, g_poses[0].frame, frame_hooks::frames());
    }
    if (before) carried(point, &at<float>(shape, kShapeNow), before, path);
    if (!pose || path[0] * path[0] + path[1] * path[1] + path[2] * path[2] > kStill * kStill) return;
    float weapon[3];
    if (weapon_path(*pose, point, weapon)) std::copy(weapon, weapon + 3, path);
}

} // namespace blade_path
