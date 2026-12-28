#include "FootIk.hpp"
#include "Collision.hpp"
#include "LegIkSolver.hpp"
#include "PlayerClasses.hpp"
#include "Rollback.hpp"
#include "SpineAim.hpp"
#include "uPlayer.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

#undef naked
#define naked __declspec(naked)

namespace foot_ik {
namespace {

template <typename T> T& at(uintptr_t base, uintptr_t offset) { return *reinterpret_cast<T*>(base + offset); }

// cLegIkCtrl::update (eax = the ankle joint, edi = the cCnsIK, [ebp + 8] = the controller)
// `push 0x955940` (5 bytes): xmm1 = the look's lower end (y), stored just after
constexpr uintptr_t kRayEnd = 0x7B0BC8;
// `addss xmm0, [12.0]` (8 bytes): the floor is over 1 cm off the character's height, the ankle's target follows with weight
// 1 (fld1); kNoPull = the level floor's branch: `fldz`, weight 0. The footstep comes after either
constexpr uintptr_t kTarget = 0x7B0D34;

constexpr uintptr_t kHolder = 0x18, kPlace = 0x30, kTurn = 0x40;               // uCoord: mpParent, mPos, mQuat
constexpr uintptr_t kJointNum = 0x2E0, kJoints = 0x2E4, kJointTable = 0x2E8;   // uModel
constexpr uintptr_t kJointSize = 0x90, kJointParent = 0x05, kJointQuat = 0x20, kJointTrans = 0x40;   // uModel::Joint
constexpr uintptr_t kActStat = offsetof(uPlayer, mActStat);
constexpr uintptr_t kRightLeg = 0x17A0, kLeftLeg = 0x19B0, kLegOn = 0x04;      // cLegIkCtrl, its switch (the motion's bit)
// 0 from uPlayer::main on, 1 from uPlayer::moveEx on, once the stage has put him back on the floor: when IKMessage works
constexpr uintptr_t kCheckIk = offsetof(uPlayer, mCheckIK);
constexpr uint32_t kAirborne = 2;                                              // AST_JUMP
constexpr int kMaxCharacters = 64, kSlots = 16, kPoked = 7;
constexpr int kLegJoints[2][4] = { { 14, 15, 16, 17 }, { 18, 19, 20, 21 } };   // thigh, shin, foot, toe; right, left
constexpr float kToeStep = 25.0f;                                              // a toe's floor further off isn't its foot's

float g_sole[kMaxCharacters] = {};
std::unique_ptr<FunctionHook> g_ray_hook, g_target_hook;
uintptr_t g_ray_original = 0, g_target_original = 0, g_no_pull = 0x7B0D30;
int g_state = 0;   // 0 not tried, 1 in, -1 failed

struct Slot {
    uintptr_t model = 0;
    uint32_t last_seen = 0;
    uint32_t steps = 0, solved_step = 0;         // motion steps seen, the one the state was last advanced for
    leg_ik::State before, state;                 // at the start of this motion step, and after its last pose pass
    // the joints changed: joint 0's translation, then thigh / shin / foot of each leg: before and after
    float base[kPoked][4] = {}, written[kPoked][4] = {};
    bool poked = false;
};
Slot g_slots[kSlots];
uint32_t g_clock = 0;

// DMC4_FOOT_IK_LOG set: every pose pass in the log
bool log_passes() {
    static const bool wanted = [] { char value[4]; return GetEnvironmentVariableA("DMC4_FOOT_IK_LOG", value, sizeof value) != 0; }();
    return wanted;
}

float sole_of(uintptr_t model) {
    const int character = model ? player_classes::class_of(model) : -1;
    return character >= 0 && character < kMaxCharacters ? g_sole[character] : 0.0f;
}

Slot* find_slot(uintptr_t model) {
    for (Slot& slot : g_slots) if (slot.model == model) return &slot;
    return nullptr;
}
Slot& slot_for(uintptr_t model) {
    if (Slot* slot = find_slot(model)) return *slot;
    Slot* oldest = &g_slots[0];
    for (Slot& slot : g_slots) {
        if (!slot.model) { oldest = &slot; break; }
        if (slot.last_seen < oldest->last_seen) oldest = &slot;
    }
    *oldest = Slot{};
    oldest->model = model;
    oldest->steps = 1;
    return *oldest;
}

uintptr_t joint_of(uintptr_t model, uint32_t number) {
    const auto* table = at<const uint8_t*>(model, kJointTable);
    const uintptr_t joints = at<uintptr_t>(model, kJoints);
    if (!table || !joints || number > 254) return 0;
    const uint32_t index = table[number];
    return index == 255 || index >= at<uint32_t>(model, kJointNum) ? 0 : joints + index * kJointSize;
}

glm::quat read_quat(uintptr_t address) {
    const float* q = reinterpret_cast<const float*>(address);
    return glm::quat(q[3], q[0], q[1], q[2]);
}
glm::vec3 read_vec(uintptr_t address) {
    const float* v = reinterpret_cast<const float*>(address);
    return glm::vec3(v[0], v[1], v[2]);
}
void write_quat(uintptr_t address, const glm::quat& turn) {
    float* q = reinterpret_cast<float*>(address);
    q[0] = turn.x; q[1] = turn.y; q[2] = turn.z; q[3] = turn.w;
}

struct Frame { glm::quat turn{ 1, 0, 0, 0 }; glm::vec3 place{ 0 }; };

// a joint's world frame this tick, down its parents from the character's own (the world pass hasn't run yet)
bool world_frame(uintptr_t model, uintptr_t joint, Frame& out) {
    const uintptr_t joints = at<uintptr_t>(model, kJoints);
    const uint32_t count = at<uint32_t>(model, kJointNum);
    uintptr_t chain[32];
    int length = 0;
    for (uintptr_t now = joint;;) {
        if (length == 32) return false;
        chain[length++] = now;
        const uint32_t parent = at<uint8_t>(now, kJointParent);
        if (parent == 255) break;
        if (parent >= count) return false;
        now = joints + parent * kJointSize;
    }
    out.turn = read_quat(model + kTurn);
    out.place = read_vec(model + kPlace);
    while (length--) {
        out.place += out.turn * read_vec(chain[length] + kJointTrans);
        out.turn = out.turn * read_quat(chain[length] + kJointQuat);
    }
    return true;
}

bool look(float x, float z, float top, float bottom, float& height, glm::vec3& normal) {
    MtLineSegment segment{};
    segment.p0.x = x; segment.p0.y = top; segment.p0.z = z;
    segment.p1.x = x; segment.p1.y = bottom; segment.p1.z = z;
    collision::CollParam param = collision::line_param(collision::COLL_PLAYER);
    collision::LineResult hit{};
    if (!collision::find_intersection(&param, &segment, false, &hit)) return false;
    const MtVector3 up = collision::tri_normal(&hit);
    normal = glm::vec3(up.x, up.y, up.z);
    height = hit.hitPos.y;
    return std::isfinite(height) && normal.y > 0.1f;
}

void find_floor(leg_ik::FootIn& foot, float height, const leg_ik::Settings& set) {
    foot.floor = look(foot.ankle.x, foot.ankle.z, height + set.look_up, height - set.look_down, foot.h, foot.normal);
    if (!foot.floor) return;
    glm::vec3 toe_normal;
    if (!look(foot.toe.x, foot.toe.z, height + set.look_up, height - set.look_down - kToeStep, foot.h_toe, toe_normal) ||
        std::fabs(foot.h_toe - foot.h) > kToeStep)
        foot.h_toe = foot.h - (foot.normal.x * (foot.toe.x - foot.ankle.x) + foot.normal.z * (foot.toe.z - foot.ankle.z)) / foot.normal.y;
}

void __stdcall ray_end(const uPlayer::cLegIkCtrl* leg, float* end_y) {
    const uintptr_t model = reinterpret_cast<uintptr_t>(leg->mpParent);
    if (sole_of(model) > 0.0f) *end_y = std::min(*end_y, at<float>(model, kPlace + 4) - leg_ik::Settings{}.look_down);
}

int __stdcall ours(const uPlayer::cLegIkCtrl* leg) {
    return sole_of(reinterpret_cast<uintptr_t>(leg->mpParent)) > 0.0f ? 1 : 0;
}

naked void detour_ray_end() {
    __asm {
        sub esp, 44h
        movups [esp], xmm0
        movups [esp + 10h], xmm1
        movups [esp + 20h], xmm2
        movups [esp + 30h], xmm3
        mov [esp + 40h], eax
        lea eax, [esp + 10h]
        push eax
        push dword ptr [ebp + 8]
        call ray_end
        mov eax, [esp + 40h]
        movups xmm0, [esp]
        movups xmm1, [esp + 10h]
        movups xmm2, [esp + 20h]
        movups xmm3, [esp + 30h]
        add esp, 44h
        jmp dword ptr [g_ray_original]
    }
}

// esi = the controller, two pushed arguments on the stack, xmm0 = the floor's height
naked void detour_target() {
    __asm {
        push ecx
        sub esp, 4
        movss [esp], xmm0
        push esi
        call ours
        movss xmm0, [esp]
        add esp, 4
        pop ecx
        test eax, eax
        jz stock
        jmp dword ptr [g_no_pull]
    stock:
        jmp dword ptr [g_target_original]
    }
}

} // namespace

void undo(uintptr_t model) {
    Slot* slot = model ? find_slot(model) : nullptr;
    if (!slot || !slot->poked) return;
    slot->poked = false;
    const auto put_back = [&](uint32_t number, uintptr_t offset, int index, size_t bytes) {
        const uintptr_t joint = joint_of(model, number);
        // only what still holds our value: a track may have written the joint since
        if (joint && std::memcmp(&at<float>(joint, offset), slot->written[index], bytes) == 0)
            std::memcpy(&at<float>(joint, offset), slot->base[index], bytes);
    };
    put_back(0, kJointTrans, 0, 12);
    for (int side = 0; side < 2; ++side)
        for (int bone = 0; bone < 3; ++bone) put_back(kLegJoints[side][bone], kJointQuat, 1 + side * 3 + bone, 16);
}

void step(uintptr_t model) {
    if (Slot* slot = model ? find_slot(model) : nullptr) ++slot->steps;
}

void apply(uintptr_t model) {
    const float sole = sole_of(model);
    if (sole <= 0.0f || g_state <= 0) return;
    const bool final_pass = at<uint8_t>(model, kCheckIk) != 0;
    if (log_passes()) spdlog::info("FootIk: {:x} pass, y {:.2f}, check {}", model, at<float>(model, kPlace + 4), final_pass);
    if (!final_pass) return;
    leg_ik::Settings set;
    set.sole = sole;
    leg_ik::In in;
    in.dt = std::clamp(at<float>(model, offsetof(uPlayer, m_delta_time)), 0.0f, 4.0f);
    in.height = at<float>(model, kPlace + 4);
    // held by something (uCoord's parent), his place is in its frame: the legs go back to the motion's
    in.grounded = (at<uint32_t>(model, kActStat) & kAirborne) == 0 && !at<uintptr_t>(model, kHolder);

    const uintptr_t root = joint_of(model, 0);
    uintptr_t joints[2][4];
    Frame above[2];                                  // what each thigh hangs from
    if (!root) return;
    const uintptr_t first = at<uintptr_t>(model, kJoints);
    for (int side = 0; side < 2; ++side) {
        Frame frames[4];
        for (int bone = 0; bone < 4; ++bone) {
            joints[side][bone] = joint_of(model, kLegJoints[side][bone]);
            if (!joints[side][bone] || !world_frame(model, joints[side][bone], frames[bone])) return;
            if (bone && first + at<uint8_t>(joints[side][bone], kJointParent) * kJointSize != joints[side][bone - 1]) return;
        }
        const uint32_t parent = at<uint8_t>(joints[side][0], kJointParent);
        if (parent == 255 || !world_frame(model, first + parent * kJointSize, above[side])) return;
        leg_ik::FootIn& foot = in.foot[side];
        foot.hip = frames[0].place; foot.knee = frames[1].place; foot.ankle = frames[2].place; foot.toe = frames[3].place;
        foot.thigh = frames[0].turn; foot.shin = frames[1].turn; foot.foot = frames[2].turn;
        foot.on = at<uint8_t>(model, (side ? kLeftLeg : kRightLeg) + kLegOn) != 0;
    }

    Slot& slot = slot_for(model);
    slot.last_seen = ++g_clock;
    // The pose pass runs more than once a tick (a shot; one in uPlayer::main, his height still lowered by the ground snap,
    // 20 cm x the rate): each starts from the tick's first state, so the last one, at his true height, is what counts
    if (slot.steps != slot.solved_step) {
        slot.solved_step = slot.steps;
        slot.before = slot.state;
    }
    slot.state = slot.before;
    for (leg_ik::FootIn& foot : in.foot) if (in.grounded) find_floor(foot, in.height, set);
    leg_ik::advance(slot.state, in, set);
    if (log_passes()) spdlog::info("FootIk: dt {:.2f} drop {:.2f} offsets {:.2f} {:.2f} floor {} {:.2f} {} {:.2f}", in.dt, slot.state.drop,
                                   slot.state.foot[0].offset, slot.state.foot[1].offset, in.foot[0].floor, in.foot[0].h, in.foot[1].floor, in.foot[1].h);
    const leg_ik::Out out = leg_ik::solve(slot.state, in, set);
    if (!out.changed) return;
    for (const leg_ik::FootOut& foot : out.foot)
        if (!std::isfinite(foot.thigh.w + foot.shin.w + foot.foot.w + out.drop)) { slot.state = slot.before = leg_ik::State{}; return; }

    const auto keep = [&](uintptr_t address, int index, size_t bytes, float* into) {
        std::memcpy(into, reinterpret_cast<const void*>(address), bytes);
    };
    keep(root + kJointTrans, 0, 12, slot.base[0]);
    const uint32_t root_parent = at<uint8_t>(root, kJointParent);
    Frame over_root;
    over_root.turn = read_quat(model + kTurn);
    if (root_parent != 255 && !world_frame(model, first + root_parent * kJointSize, over_root)) return;
    const glm::vec3 lower = glm::inverse(over_root.turn) * glm::vec3(0.0f, -out.drop, 0.0f);
    for (int axis = 0; axis < 3; ++axis) at<float>(root, kJointTrans + axis * 4) += lower[axis];
    keep(root + kJointTrans, 0, 12, slot.written[0]);
    for (int side = 0; side < 2; ++side) {
        const leg_ik::FootOut& foot = out.foot[side];
        const glm::quat locals[3] = { glm::inverse(above[side].turn) * foot.thigh, glm::inverse(foot.thigh) * foot.shin,
                                      glm::inverse(foot.shin) * foot.foot };
        for (int bone = 0; bone < 3; ++bone) {
            const int index = 1 + side * 3 + bone;
            const uintptr_t address = joints[side][bone] + kJointQuat;
            keep(address, index, 16, slot.base[index]);
            write_quat(address, glm::normalize(locals[bone]));
            keep(address, index, 16, slot.written[index]);
        }
    }
    slot.poked = true;
}

void set_sole(int character, float sole) {
    if (character >= 0 && character < kMaxCharacters) g_sole[character] = std::max(0.0f, sole);
}

bool install() {
    if (g_state) return g_state > 0;
    if (!spine_aim::install()) { g_state = -1; return false; }
    auto ray = std::make_unique<FunctionHook>(kRayEnd, (void*)&detour_ray_end);
    auto target = std::make_unique<FunctionHook>(kTarget, (void*)&detour_target);
    if (!ray->create() || !target->create()) {
        spdlog::error("FootIk: no hooks at {:x} / {:x} (cLegIkCtrl::update)", kRayEnd, kTarget);
        g_state = -1;
        return false;
    }
    g_ray_original = ray->get_original();
    g_target_original = target->get_original();
    g_ray_hook = std::move(ray);
    g_target_hook = std::move(target);
    rollback::add_range("FootIk slots", g_slots, sizeof g_slots);   // they move the joints hitboxes hang from
    rollback::add_range("FootIk clock", &g_clock, sizeof g_clock);
    g_state = 1;
    spdlog::info("FootIk: a class's own foot IK is in");
    return true;
}

} // namespace foot_ik
