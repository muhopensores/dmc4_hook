#include "ModelAttach.hpp"
#include "Devil4.hpp"
#include "SwordBlur.hpp"
#include <cmath>
#include <cstring>

namespace model_attach {

namespace {
// DX9 (model_attachments.md)
constexpr uintptr_t kDtiRModel        = 0x00EADF48;   // rModel::DTI
constexpr uintptr_t fn_ctor           = 0x005226F0;   // uDevil4Model::uDevil4Model(this@ecx), retn
constexpr uintptr_t fn_setModel       = 0x009E6D70;   // uModel::setModel(this@ecx, rModel*), retn 4: resets every joint's constraint
constexpr uintptr_t fn_move           = 0x00522CA0;   // uDevil4Model::move(this@ecx): motion, local, world pass
constexpr uintptr_t kVtbl             = 0x00BC8B38;   // uDevil4Model::vftable, 32 slots
constexpr uintptr_t kNullsub          = 0x00507330;
constexpr uintptr_t kCnsMatrixVtbl    = 0x00B9919C;
constexpr size_t    kModelSize        = 0xEA0;
// uModel / uCoord
constexpr uintptr_t kFlags = 0x04, kTransMode = 0x06, kParent = 0x18, kParentNo = 0x1C, kPos = 0x30, kQuat = 0x40, kScale = 0x50;
constexpr uintptr_t kLightGroup = 0x130, kShadowCast = 0x134, kShadowRecv = 0x138, kPriorityBias = 0x294;
constexpr uintptr_t kJointNum = 0x2E0, kpJoint = 0x2E4, kJointTable = 0x2E8, kCameraTrans = 0xD08;
constexpr uintptr_t kJointSize = 0x90, kJNo = 0x07, kJCns = 0x0C, kJWmat = 0x50;
constexpr uintptr_t kRModelJointNum = 0x64;
constexpr uintptr_t kActorTrans = 0x12DC;             // uActor::mbActorTrans: the players draw only while it is 1
constexpr uint32_t  ATTR_DRAW = 0x800, ATTR_VISIBLE = 0x4000;
// our block after the model: [0xEA0, 0xEC0) the fields below, then one cCnsMatrix (0x70) per joint
constexpr uintptr_t kOwner = 0xEA0, kMode = 0xEA4, kCount = 0xEA8, kTag = 0xEAC, kActor = 0xEB0, kCns = 0xEC0, kCnsSize = 0x70;
constexpr uintptr_t kBlur = 0xEB4, kBlurOn = 0xEB8;   // its sword blur (sdk/SwordBlur) and whether it's drawing
constexpr uintptr_t kOwnerVtbl = 0xEBC;               // its owner's vtable when it was made: another one = the memory is something else's
constexpr uint32_t  kTagValue = 0x5458454D;           // "MEXT"
// RIGID: a joint's slot holds a follow block (follow_joint) instead: our vtable (cCnsMatrix's, adjust replaced), the
// offset, the blend, the owner's joint number, a tag; +0x60 the source (the owner joint's mWmat), re-bound each frame
constexpr uintptr_t kFollowPos = 0x20, kFollowBlend = 0x2C, kFollowOwnerJoint = 0x30, kFollowTag = 0x34, kFollowSource = 0x60;
constexpr uint32_t  kFollowTagValue = 0x574C4F46;     // "FOLW"
constexpr int       kSlotAdjust = 5, kCnsVtblSlots = 18;
// RIGID: a rope's joints (set_rope): each joint's slot holds a block with its place (12 floats: the x / y / z axes and
// the position) at +0x20, worked out each frame from the Rope that follows the constraint blocks
constexpr uintptr_t kRopePlace = 0x20;
constexpr uint32_t  kRopeTagValue = 0x45504F52;       // "ROPE", in kFollowTag's place
constexpr int       kPlaceFloats = 12;
struct Rope {
    int first_joint, joint_count, owner_joint, on;
    float offset[3], end[3], sag, wave, phase;
};

template <class T> T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

uintptr_t g_vtbl[32];
bool g_vtbl_ready = false;
uintptr_t g_follow_vtbl[kCnsVtblSlots], g_rope_vtbl[kCnsVtblSlots];
bool g_follow_vtbl_ready = false, g_rope_vtbl_ready = false;

Rope& rope_of(uintptr_t self) { return at<Rope>(self, kCns + at<uint32_t>(self, kCount) * kCnsSize); }
float* rope_places(uintptr_t self) { return reinterpret_cast<float*>(&rope_of(self) + 1); }   // kPlaceFloats a joint index

// adjust (thiscall(joint, model), retn 8; __fastcall with a dummy edx): the joint's FK position moved toward the source
// joint's point, its rotation kept
void __fastcall follow_adjust(uintptr_t self, int, uintptr_t joint, uintptr_t) {
    const float* source = at<const float*>(self, kFollowSource);
    const float blend = at<float>(self, kFollowBlend);
    if (!source || blend <= 0.0f) return;
    const float* offset = &at<float>(self, kFollowPos);
    float* world = &at<float>(joint, kJWmat);
    for (int axis = 0; axis < 3; ++axis) {
        const float target = offset[0] * source[axis] + offset[1] * source[4 + axis] + offset[2] * source[8 + axis] + source[12 + axis];
        world[12 + axis] += (target - world[12 + axis]) * (blend > 1.0f ? 1.0f : blend);
    }
}

void bind_follow_joints(uintptr_t self, uintptr_t owner) {   // RIGID: the follow blocks onto their joints, sources re-bound
    const uint32_t count = at<uint32_t>(self, kJointNum), owner_count = at<uint32_t>(owner, kJointNum);
    const uintptr_t joints = at<uintptr_t>(self, kpJoint), owner_joints = at<uintptr_t>(owner, kpJoint);
    const uint8_t* owner_table = at<const uint8_t*>(owner, kJointTable);
    if (!joints) return;
    for (uint32_t index = 0; index < count && index < at<uint32_t>(self, kCount); ++index) {
        const uintptr_t block = self + kCns + index * kCnsSize;
        if (at<uint32_t>(block, kFollowTag) != kFollowTagValue) continue;
        uintptr_t& slot = at<uintptr_t>(joints + index * kJointSize, kJCns);
        if (slot && slot != block) continue;                  // a chain (or another constraint) holds it
        const int owner_joint = at<int>(block, kFollowOwnerJoint);
        const uint8_t owner_index = (owner_table && owner_joint >= 0 && owner_joint < 256) ? owner_table[owner_joint] : 0xFF;
        at<uintptr_t>(block, kFollowSource) =
            (owner_joints && owner_index != 0xFF && owner_index < owner_count) ? owner_joints + owner_index * kJointSize + kJWmat : 0;
        slot = block;
    }
}

// adjust of a rope's joint: the whole place, nothing of its FK
void __fastcall rope_adjust(uintptr_t self, int, uintptr_t joint, uintptr_t) {
    const float* place = at<const float*>(self, kRopePlace);
    if (!place) return;
    float* world = &at<float>(joint, kJWmat);
    for (int row = 0; row < 4; ++row)
        for (int axis = 0; axis < 3; ++axis) world[row * 4 + axis] = place[row * 3 + axis];
}

struct Point { float x, y, z; };
Point cross(const Point& a, const Point& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Point unit(const Point& a, const Point& otherwise) {
    const float length = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
    return length > 1e-4f ? Point{a.x / length, a.y / length, a.z / length} : otherwise;
}

// the rope's joints laid from the owner's joint to its end: hanging by sag, rippling by wave (none at the two ends)
void bind_rope(uintptr_t self, uintptr_t owner) {
    const Rope& rope = rope_of(self);
    if (!rope.on) return;
    const uint8_t* table = at<const uint8_t*>(self, kJointTable);
    const uint8_t* owner_table = at<const uint8_t*>(owner, kJointTable);
    const uintptr_t joints = at<uintptr_t>(self, kpJoint), owner_joints = at<uintptr_t>(owner, kpJoint);
    if (!table || !owner_table || !joints || !owner_joints) return;
    const uint8_t owner_index = owner_table[rope.owner_joint];
    if (owner_index == 0xFF || owner_index >= at<uint32_t>(owner, kJointNum)) return;
    const float* source = &at<float>(owner_joints + owner_index * kJointSize, kJWmat);
    float start[3];
    for (int axis = 0; axis < 3; ++axis)
        start[axis] = rope.offset[0] * source[axis] + rope.offset[1] * source[4 + axis] + rope.offset[2] * source[8 + axis] + source[12 + axis];
    const Point along = {rope.end[0] - start[0], rope.end[1] - start[1], rope.end[2] - start[2]};
    const Point ahead = unit(along, {0.0f, 0.0f, 1.0f});
    const Point side = unit(cross({0.0f, 1.0f, 0.0f}, ahead), {1.0f, 0.0f, 0.0f});
    const Point over = cross(ahead, side);
    constexpr float kPi = 3.14159265f, kRipples = 2.0f;   // turns of the ripple along the rope
    const auto point_at = [&](float share) {
        const float hang = -4.0f * rope.sag * share * (1.0f - share);
        const float ripple = rope.wave * std::sin(kPi * share), turn = 2.0f * kPi * kRipples * share + rope.phase;
        const float across = ripple * std::cos(turn), up = ripple * std::sin(turn);
        return Point{start[0] + along.x * share + side.x * across + over.x * up,
                     start[1] + along.y * share + side.y * across + over.y * up + hang,
                     start[2] + along.z * share + side.z * across + over.z * up};
    };
    const uint32_t count = at<uint32_t>(self, kJointNum);
    for (int number = 0; number < rope.joint_count; ++number) {
        const uint8_t index = table[rope.first_joint + number];
        if (index == 0xFF || index >= count || index >= at<uint32_t>(self, kCount)) continue;
        const uintptr_t block = self + kCns + index * kCnsSize;
        if (at<uint32_t>(block, kFollowTag) != kRopeTagValue) continue;
        uintptr_t& slot = at<uintptr_t>(joints + index * kJointSize, kJCns);
        if (slot && slot != block) continue;                  // another constraint holds it
        const float share = (float)number / (float)(rope.joint_count - 1), step = 0.5f / (float)(rope.joint_count - 1);
        const Point before = point_at(std::fmax(share - step, 0.0f)), after = point_at(std::fmin(share + step, 1.0f));
        const Point axis_z = unit({after.x - before.x, after.y - before.y, after.z - before.z}, ahead);
        const Point axis_x = unit(cross({0.0f, 1.0f, 0.0f}, axis_z), side), axis_y = cross(axis_z, axis_x);
        const Point position = point_at(share);
        const Point rows[4] = {axis_x, axis_y, axis_z, position};
        float* place = rope_places(self) + index * kPlaceFloats;
        std::memcpy(place, rows, sizeof rows);
        at<const float*>(block, kRopePlace) = place;
        slot = block;
    }
}

void detach_joints(uintptr_t self) {                    // our constraints off the model's joints (others' left alone)
    const uint32_t n = at<uint32_t>(self, kJointNum);
    const uintptr_t joints = at<uintptr_t>(self, kpJoint);
    if (!joints) return;
    const uintptr_t lo = self + kCns, hi = lo + at<uint32_t>(self, kCount) * kCnsSize;
    for (uint32_t i = 0; i < n; ++i) {
        uintptr_t& c = at<uintptr_t>(joints + i * kJointSize, kJCns);
        if (c >= lo && c < hi) c = 0;
    }
}

bool derives_from_actor(uintptr_t unit) {
    static uintptr_t s_yes[16] = {}, s_no[16] = {};
    MtDTI* dti = devil4_sdk::get_DTI((void*)unit);
    for (uintptr_t d : s_yes) if (d == (uintptr_t)dti) return true;
    for (uintptr_t d : s_no)  if (d == (uintptr_t)dti) return false;
    bool yes = false;
    for (uintptr_t d = (uintptr_t)dti; d && !yes; d = at<uintptr_t>(d, 0x10)) {   // MtDTI: +4 name, +0x10 parent
        const char* name = at<const char*>(d, 0x04);
        if (name && std::strcmp(name, "uActor") == 0) yes = true;
    }
    uintptr_t* table = yes ? s_yes : s_no;
    for (int i = 0; i < 16; ++i) if (!table[i]) { table[i] = (uintptr_t)dti; break; }
    return yes;
}

// moveAfter (vtbl[8]): owner check, visibility, the skin constraints, then the model's own update.
void __fastcall move_after(uintptr_t self, uintptr_t) {
    const uintptr_t owner = at<uintptr_t>(self, kOwner);
    const uint32_t ostate = owner ? (at<uint32_t>(owner, kFlags) & 7) : 0;
    // the owner is dying (its memory lasts through states 3 / 4), or gone and its memory used again
    if (!owner || (ostate != 1 && ostate != 2) || at<uintptr_t>(owner, 0) != at<uintptr_t>(self, kOwnerVtbl)) {
        despawn(self);
        return;
    }
    // visibility follows the owner: drawn and visible, and for an actor its "draw me" flag
    const uint32_t of = at<uint32_t>(owner, kFlags);
    bool visible = (of & (ATTR_DRAW | ATTR_VISIBLE)) == (ATTR_DRAW | ATTR_VISIBLE);
    if (visible && at<uint32_t>(self, kActor)) visible = at<uint8_t>(owner, kActorTrans) == 1;
    uint32_t& sf = at<uint32_t>(self, kFlags);
    sf = visible ? (sf | ATTR_VISIBLE) : (sf & ~ATTR_VISIBLE);
    // the passes it draws in (sUnit::draw needs TransMode & the pass's mode) are the owner's, as the players keep their
    // sub-models': setDrawMode (vtbl slot 123, Nero 0x7E3C80 / Dante 0x7B6A20) writes the body's byte and theirs, 0x0F at
    // setup, 0x0B during a freeze effect. The ctor's 0x27 casts no shadow and draws in the 0x20 pass the body skips.
    at<uint8_t>(self, kTransMode) = at<uint8_t>(owner, kTransMode);
    if (at<int>(self, kMode) == SKIN) {
        const uint32_t n = at<uint32_t>(self, kJointNum), on = at<uint32_t>(owner, kJointNum);
        const uintptr_t joints = at<uintptr_t>(self, kpJoint), ojoints = at<uintptr_t>(owner, kpJoint);
        const uint8_t* otable = at<const uint8_t*>(owner, kJointTable);
        const uintptr_t lo = self + kCns, hi = lo + at<uint32_t>(self, kCount) * kCnsSize;
        if (joints && ojoints && otable) {
            for (uint32_t i = 0; i < n && i < at<uint32_t>(self, kCount); ++i) {
                const uintptr_t jp = joints + i * kJointSize;
                uintptr_t& c = at<uintptr_t>(jp, kJCns);
                if (c && (c < lo || c >= hi)) continue;            // a chain (or another constraint) holds it
                const uint8_t oi = otable[at<uint8_t>(jp, kJNo)];
                const uintptr_t cns = lo + i * kCnsSize;
                if (oi == 0xFF || oi >= on) { if (c == cns) c = 0; continue; }   // the owner lacks it: plain FK
                at<uintptr_t>(cns, 0x60) = ojoints + oi * kJointSize + kJWmat;     // re-bound each frame: an owner setModel
                c = cns;                                                          // frees its joints, a chain dtor clears ours
            }
        }
    }
    else {
        bind_follow_joints(self, owner);
        bind_rope(self, owner);
    }
    ((void(__fastcall*)(uintptr_t, int))fn_move)(self, 0);
    if (const uintptr_t blur = at<uintptr_t>(self, kBlur)) sword_blur::update(blur, owner, at<uint32_t>(self, kBlurOn));
}

void init_cns(uintptr_t c) {
    std::memset((void*)c, 0, kCnsSize);
    at<uintptr_t>(c, 0x00) = kCnsMatrixVtbl;
    at<float>(c, 0x04) = 1.0f;        // blend weight
    at<float>(c, 0x0C) = 0.02f;       // blend velocity
    at<float>(c, 0x10) = 1.0f;        // blend
    at<float>(c, 0x14) = 1.0f;        // rate
    at<uint8_t>(c, 0x19) = 1;         // mEnable
    float* m = &at<float>(c, 0x20);   // mOfsMat = identity: the source matrix verbatim
    m[0] = m[5] = m[10] = m[15] = 1.0f;
    // +0x60 mpMat (bound per frame), +0x64 mMode 0 = the whole matrix
}
} // namespace

uintptr_t spawn(uintptr_t owner, const char* mod_path, Mode mode, int joint, const Offset* offset, int line) {
    if (!owner || !mod_path || !*mod_path || line < 0 || line > 31) return 0;
    // never on a dying unit: it is deleted within two move passes, the new model's first look at it can come after that
    // (2026-12-27: a plugin hung a killed ninja's gun on him again, a crash in uCoord::updateWorldMatrix 0xA33812)
    const uint32_t owner_state = at<uint32_t>(owner, kFlags) & 7;
    if (owner_state != 1 && owner_state != 2) return 0;
    const uintptr_t r = (uintptr_t)devil4_sdk::get_stuff_from_files((MtDTI*)kDtiRModel, (char*)mod_path, 1);
    if (!r) return 0;
    const uint32_t n = at<uint32_t>(r, kRModelJointNum);
    const size_t size = kCns + (size_t)n * kCnsSize + sizeof(Rope) + (size_t)n * kPlaceFloats * sizeof(float);
    const uintptr_t self = (uintptr_t)devil4_sdk::mt_allocate_heap(size, 16);
    if (!self) { devil4_sdk::release_resource((cResource*)r); return 0; }
    std::memset((void*)self, 0, size);
    ((void(__fastcall*)(uintptr_t, int))fn_ctor)(self, 0);
    ((void(__fastcall*)(uintptr_t, int, uintptr_t))fn_setModel)(self, 0, r);   // takes its own reference
    devil4_sdk::release_resource((cResource*)r);
    if (!g_vtbl_ready) {                       // no move-pass update; the moveAfter pass keeps it attached and updates it
        std::memcpy(g_vtbl, (const void*)kVtbl, sizeof(g_vtbl));
        g_vtbl[6] = kNullsub;
        g_vtbl[8] = (uintptr_t)&move_after;
        g_vtbl_ready = true;
    }
    at<uintptr_t>(self, 0) = (uintptr_t)g_vtbl;
    at<uintptr_t>(self, kOwner) = owner;
    at<uintptr_t>(self, kOwnerVtbl) = at<uintptr_t>(owner, 0);
    at<int>(self, kMode) = mode;
    at<uint32_t>(self, kCount) = n;
    at<uint32_t>(self, kTag) = kTagValue;
    at<uint32_t>(self, kActor) = derives_from_actor(owner) ? 1 : 0;
    // the owner's look: draw passes (kept in step in move_after), light / shadow groups, the players' parts' draw
    // priority, no camera fade
    at<uint8_t>(self, kTransMode)    = at<uint8_t>(owner, kTransMode);
    at<uint32_t>(self, kLightGroup)  = at<uint32_t>(owner, kLightGroup);
    at<uint32_t>(self, kShadowCast)  = at<uint32_t>(owner, kShadowCast);
    at<uint32_t>(self, kShadowRecv)  = at<uint32_t>(owner, kShadowRecv);
    at<int>(self, kPriorityBias)     = -100;
    at<uint8_t>(self, kCameraTrans)  = 0;
    at<uintptr_t>(self, kParent) = owner;
    if (mode == RIGID) {
        const Offset o = offset ? *offset : Offset{};
        at<int>(self, kParentNo) = joint;
        float* p = &at<float>(self, kPos);   p[0] = o.pos[0];   p[1] = o.pos[1];   p[2] = o.pos[2];
        float* q = &at<float>(self, kQuat);  q[0] = o.quat[0];  q[1] = o.quat[1];  q[2] = o.quat[2];  q[3] = o.quat[3];
        float* s = &at<float>(self, kScale); s[0] = o.scale[0]; s[1] = o.scale[1]; s[2] = o.scale[2];
    } else {
        at<int>(self, kParentNo) = -1;       // the root (and culling) follow the owner, as the coat's
        for (uint32_t i = 0; i < n; ++i) init_cns(self + kCns + i * kCnsSize);
    }
    devil4_sdk::sUnit_spawn((void*)self, line);
    return self;
}

void despawn(uintptr_t model) {
    if (!is_attachment(model)) return;
    detach_joints(model);
    if (const uintptr_t blur = at<uintptr_t>(model, kBlur)) {   // (a room change kills both: this runs only on a despawn)
        sword_blur::kill(blur);
        at<uintptr_t>(model, kBlur) = 0;
    }
    at<uintptr_t>(model, kOwner) = 0;
    at<uintptr_t>(model, kParent) = 0;
    uint32_t& f = at<uint32_t>(model, kFlags);
    if ((f & 7) == 1 || (f & 7) == 2) f = (f & ~7u) | 3;   // dying: sUnit runs the deleting destructor (it frees the block)
}

void set_parent(uintptr_t model, uintptr_t parent, int joint) {
    if (!is_attachment(model) || at<int>(model, kMode) != RIGID || !parent) return;
    at<uintptr_t>(model, kParent) = parent;
    at<int>(model, kParentNo) = joint;
}

bool follow_joint(uintptr_t model, int joint_no, int owner_joint, const float* pos, float blend) {
    if (!is_attachment(model) || at<int>(model, kMode) != RIGID || joint_no < 0 || joint_no > 255) return false;
    const uint8_t* table = at<const uint8_t*>(model, kJointTable);
    const uint32_t count = at<uint32_t>(model, kJointNum);
    if (!table || !at<uintptr_t>(model, kpJoint)) return false;
    const uint8_t index = table[joint_no];
    if (index == 0xFF || index >= count || index >= at<uint32_t>(model, kCount)) return false;
    if (!g_follow_vtbl_ready) {
        std::memcpy(g_follow_vtbl, (const void*)kCnsMatrixVtbl, sizeof(g_follow_vtbl));
        g_follow_vtbl[kSlotAdjust] = (uintptr_t)&follow_adjust;
        g_follow_vtbl_ready = true;
    }
    const uintptr_t block = model + kCns + index * kCnsSize;
    if (at<uint32_t>(block, kFollowTag) != kFollowTagValue) {
        init_cns(block);
        at<uintptr_t>(block, 0x00) = (uintptr_t)g_follow_vtbl;
        at<uint32_t>(block, kFollowTag) = kFollowTagValue;
    }
    float* offset = &at<float>(block, kFollowPos);
    for (int axis = 0; axis < 3; ++axis) offset[axis] = pos ? pos[axis] : 0.0f;
    at<float>(block, kFollowBlend) = blend;
    at<int>(block, kFollowOwnerJoint) = owner_joint;
    return true;
}

bool set_rope(uintptr_t model, int first_joint, int joint_count, int owner_joint, const float* offset, const float* end,
              float sag, float wave, float phase) {
    if (!is_attachment(model) || at<int>(model, kMode) != RIGID) return false;
    Rope& rope = rope_of(model);
    const uint8_t* table = at<const uint8_t*>(model, kJointTable);
    const uintptr_t joints = at<uintptr_t>(model, kpJoint);
    const uint32_t count = at<uint32_t>(model, kJointNum);
    if (!table || !joints) return false;
    if (!end) {   // off: the joints back to their FK places
        if (!rope.on) return true;
        rope.on = 0;
        for (int number = 0; number < rope.joint_count; ++number) {
            const uint8_t index = table[rope.first_joint + number];
            if (index == 0xFF || index >= count || index >= at<uint32_t>(model, kCount)) continue;
            const uintptr_t block = model + kCns + index * kCnsSize;
            uintptr_t& slot = at<uintptr_t>(joints + index * kJointSize, kJCns);
            if (at<uint32_t>(block, kFollowTag) == kRopeTagValue && slot == block) slot = 0;
        }
        return true;
    }
    if (first_joint < 0 || joint_count < 2 || first_joint + joint_count > 255 || owner_joint < 0 || owner_joint > 255) return false;
    if (rope.on && (rope.first_joint != first_joint || rope.joint_count != joint_count))
        set_rope(model, 0, 0, 0, nullptr, nullptr, 0.0f, 0.0f, 0.0f);
    if (!g_rope_vtbl_ready) {
        std::memcpy(g_rope_vtbl, (const void*)kCnsMatrixVtbl, sizeof(g_rope_vtbl));
        g_rope_vtbl[kSlotAdjust] = (uintptr_t)&rope_adjust;
        g_rope_vtbl_ready = true;
    }
    int found = 0;
    for (int number = 0; number < joint_count; ++number) {
        const uint8_t index = table[first_joint + number];
        if (index == 0xFF || index >= count || index >= at<uint32_t>(model, kCount)) continue;
        ++found;
        const uintptr_t block = model + kCns + index * kCnsSize;
        if (at<uint32_t>(block, kFollowTag) == kRopeTagValue) continue;
        init_cns(block);
        at<uintptr_t>(block, 0x00) = (uintptr_t)g_rope_vtbl;
        at<uint32_t>(block, kFollowTag) = kRopeTagValue;
        at<const float*>(block, kRopePlace) = nullptr;
    }
    if (!found) return false;
    rope.first_joint = first_joint;
    rope.joint_count = joint_count;
    rope.owner_joint = owner_joint;
    for (int axis = 0; axis < 3; ++axis) {
        rope.offset[axis] = offset ? offset[axis] : 0.0f;
        rope.end[axis] = end[axis];
    }
    rope.sag = sag;
    rope.wave = wave;
    rope.phase = phase;
    rope.on = 1;
    return true;
}

bool is_skin_constraint(uintptr_t model, uintptr_t constraint) {
    if (!is_attachment(model) || at<int>(model, kMode) != SKIN) return false;
    const uintptr_t lo = model + kCns;
    return constraint >= lo && constraint < lo + at<uint32_t>(model, kCount) * kCnsSize;
}

bool add_sword_blur(uintptr_t model, const char* efl, const sword_blur::Level* levels, int level_count) {
    if (!is_attachment(model) || at<uintptr_t>(model, kBlur) || !at<uintptr_t>(model, kOwner)) return false;
    const uintptr_t blur = sword_blur::create(model, at<uintptr_t>(model, kOwner), efl, levels, level_count);
    at<uintptr_t>(model, kBlur) = blur;
    at<uint32_t>(model, kBlurOn) = 0;
    return blur != 0;
}

bool is_attachment(uintptr_t model) { return model && at<uintptr_t>(model, 0) == (uintptr_t)g_vtbl && at<uint32_t>(model, kTag) == kTagValue; }
uintptr_t owner_of(uintptr_t model) { return is_attachment(model) ? at<uintptr_t>(model, kOwner) : 0; }

} // namespace model_attach
