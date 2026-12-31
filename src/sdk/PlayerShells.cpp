#include "PlayerShells.hpp"
#include "CharacterFiles.hpp"
#include "Collision.hpp"
#include "Custom.hpp"
#include "Devil4.hpp"
#include "MtMath.hpp"
#include "PlayerClasses.hpp"
#include "Rollback.hpp"
#include "uCollisionMgr.hpp"
#include <spdlog/spdlog.h>
#include <windows.h>
#include <cmath>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace player_shells {
namespace {

constexpr uintptr_t kDtiAtk = 0xE57498, kDtiCol = 0xE575F8, kDtiModel = 0xEADF48;
constexpr uintptr_t kCollMgrDtor = 0x50B480;   // uCollisionMgr::~ (ecx)
constexpr uintptr_t kSetColAtk = 0x50CA60;     // .col group (eax) + .atk entry (stack), unique id (edx), manager (stack); retn 8
constexpr int kLine = 0x12;                    // the shell line (Nero's, Dante's and SE's shells)
constexpr int kSlots = 512;
constexpr int kMaxGroups = 16;                 // a shell's groups kept for clear_collision (older ones end by their life)
constexpr int kMaxFx = 4;                      // following effects kept per shell (they fade when it ends)
constexpr float kLinger = 30.0f;               // frames an ended shell stays for its effects to fade (they follow it)

template <typename T> T& at(uintptr_t p, uintptr_t off) { return *reinterpret_cast<T*>(p + off); }

// the handle table (a rollback range: a rewind brings back the units and this with them)
struct Slot {
    uintptr_t unit;
    uint32_t gen;
};
Slot g_slots[kSlots];
CRITICAL_SECTION g_cs;
bool g_cs_ready = false;
struct Lock {
    Lock() { EnterCriticalSection(&g_cs); }
    ~Lock() { LeaveCriticalSection(&g_cs); }
};
void init_lock() {
    static LONG once = 0;
    if (InterlockedCompareExchange(&once, 1, 0) == 0) {
        InitializeCriticalSection(&g_cs);
        g_cs_ready = true;
    }
    while (!g_cs_ready) Sleep(0);
}

std::deque<Class> g_classes;                   // appended at plugin init, read by every tick (stable addresses)

// the shell data files, loaded once per path and kept (the managers take their own references)
struct Data {
    std::string col, atk;
    uintptr_t col_res = 0, atk_res = 0;
};
std::deque<Data> g_data;
const Data* data_for(const std::string& col, const std::string& atk) {
    if (col.empty() || atk.empty()) return nullptr;
    Lock lock;
    for (const Data& d : g_data)
        if (d.col == col && d.atk == atk) return d.col_res && d.atk_res ? &d : nullptr;
    Data d;
    d.col = col;
    d.atk = atk;
    d.col_res = (uintptr_t)devil4_sdk::get_stuff_from_files((MtDTI*)kDtiCol, (char*)col.c_str(), 1);
    d.atk_res = (uintptr_t)devil4_sdk::get_stuff_from_files((MtDTI*)kDtiAtk, (char*)atk.c_str(), 1);
    if (!d.col_res || !d.atk_res) spdlog::warn("PlayerShells: shell data {} / {} didn't load", col, atk);
    g_data.push_back(d);
    return d.col_res && d.atk_res ? &g_data.back() : nullptr;
}

struct Adopted { uintptr_t unit, owner; };
constexpr int kMostAdopted = 64;
Adopted g_adopted[kMostAdopted] = {};
uint32_t g_next_adopted = 0;

bool alive(uintptr_t u) {                       // a unit still moving (states 3 / 4 = dying, its memory still there)
    const uint32_t s = u ? at<uint32_t>(u, 4) & 7 : 0;
    return s == 1 || s == 2;
}

// ---- small math (MT row vectors: a matrix's rows are its axes, then the translation) ----
void quat_to_rows(const float q[4], float r[9]) {   // rows = the rotated x, y, z axes
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    r[0] = 1 - 2 * (y * y + z * z); r[1] = 2 * (x * y + z * w);     r[2] = 2 * (x * z - y * w);
    r[3] = 2 * (x * y - z * w);     r[4] = 1 - 2 * (x * x + z * z); r[5] = 2 * (y * z + x * w);
    r[6] = 2 * (x * z + y * w);     r[7] = 2 * (y * z - x * w);     r[8] = 1 - 2 * (x * x + y * y);
}
void rows_to_quat(const float r[9], float q[4]) {
    const float tr = r[0] + r[4] + r[8];
    if (tr > 0.0f) {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s; q[0] = (r[5] - r[7]) / s; q[1] = (r[6] - r[2]) / s; q[2] = (r[1] - r[3]) / s;
    } else if (r[0] > r[4] && r[0] > r[8]) {
        const float s = std::sqrt(1.0f + r[0] - r[4] - r[8]) * 2.0f;
        q[3] = (r[5] - r[7]) / s; q[0] = 0.25f * s; q[1] = (r[3] + r[1]) / s; q[2] = (r[6] + r[2]) / s;
    } else if (r[4] > r[8]) {
        const float s = std::sqrt(1.0f + r[4] - r[0] - r[8]) * 2.0f;
        q[3] = (r[6] - r[2]) / s; q[0] = (r[3] + r[1]) / s; q[1] = 0.25f * s; q[2] = (r[7] + r[5]) / s;
    } else {
        const float s = std::sqrt(1.0f + r[8] - r[0] - r[4]) * 2.0f;
        q[3] = (r[1] - r[3]) / s; q[0] = (r[6] + r[2]) / s; q[1] = (r[7] + r[5]) / s; q[2] = 0.25f * s;
    }
    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n > 0.0f) for (int i = 0; i < 4; ++i) q[i] /= n;
}
float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
void norm3(float* v) {
    const float n = std::sqrt(dot3(v, v));
    if (n > 1e-6f) { v[0] /= n; v[1] /= n; v[2] /= n; }
}

// a model's joints: +0x2E0 count, +0x2E4 array of 0x90-byte joints, each world matrix at +0x50
constexpr uintptr_t kJointNum = 0x2E0, kpJoint = 0x2E4, kJointSize = 0x90, kJWmat = 0x50;
const float* joint_wmat(uintptr_t model, int i) {
    if (!model || i < 0 || i >= (int)at<uint32_t>(model, kJointNum)) return nullptr;
    const uintptr_t j = at<uintptr_t>(model, kpJoint);
    return j ? &at<float>(j + i * kJointSize, kJWmat) : nullptr;
}

constexpr uintptr_t kWorkRateUpdate = 0x463C50;   // cWorkRate::update (vtable +0x14), thiscall

struct Shell : CustomUnit<Shell> {
    uCollisionMgr coll;
    uint32_t handle = 0;
    int cls = -1;
    uintptr_t owner = 0;
    const Data* data = nullptr;                // its .col / .atk (the owner character's <shells>, or spawn_with's)
    uintptr_t model_res = 0;
    bool coll_ready = false, dead = false, destroyed = false, moving = false, wall_test = false;
    bool animated = false;                     // play_motion: its model's motion runs each tick (uModel::moveMotion)
    float vel[3] = {};
    uintptr_t stuck = 0;
    int stuck_joint = -1;
    float local_pos[3] = {};
    float local_rot[9] = {};
    cCollisionGroup* groups[kMaxGroups] = {};
    int next_group = 0;
    uintptr_t fx[kMaxFx] = {};
    float linger = -1.0f;                      // >= 0: ended, waiting for its effects to fade

    Shell(int cls_, uintptr_t owner_, const float* pos, float yaw) : cls(cls_), owner(owner_) {
        std::memset(&coll, 0, sizeof(coll));
        custom_utils::uCollisionMgrCons(&coll);
        this->mActorType = 5;                  // a shell
        this->mWorkRate.mType = 9;
        if (!(this->mWorkRate.mWorkRate > 0.0f)) this->mWorkRate.mWorkRate = 1.0f;   // (tick() now runs its update)
        this->mWorkRate.mpModel = reinterpret_cast<uDevil4Model*>(this);
        this->mPos.x = pos[0]; this->mPos.y = pos[1]; this->mPos.z = pos[2];
        mt_yaw_quat(yaw, this->mQuat);
    }
    static size_t fields_offset() { return (sizeof(Shell) + 15) & ~(size_t)15; }
    void* fields() { return (char*)this + fields_offset(); }
    const Class* def() const { return cls >= 0 && cls < (int)g_classes.size() ? &g_classes[cls] : nullptr; }

    void end_effects() {
        for (uintptr_t& e : fx) {
            if (e && devil4_sdk::check_exists_in_moveline((void*)e, 0x14)) devil4_sdk::effect_cleanup(e);
            e = 0;
        }
    }
    void finish() {                            // now (the owner gone, the room ending)
        if (dead) return;
        dead = true;
        end_effects();
        die();
    }
    void wind_down() {                         // end(): the effects fade first
        if (dead) return;
        bool any = false;
        for (uintptr_t e : fx) any = any || e;
        if (!any) { finish(); return; }
        dead = true;
        end_effects();
        moving = false;
        stuck = 0;
        if (coll_ready) {
            for (cCollisionGroup*& g : groups) {
                if (g && custom_utils::group_in_table(&coll, g)) at<float>((uintptr_t)g, 0x14C) = 0.0f;
                g = nullptr;
            }
        }
        uint32_t& f = at<uint32_t>((uintptr_t)this, 4);
        f &= ~0x4000u;                         // hidden
        linger = kLinger;
    }
    void notify_destroy() {
        if (destroyed) return;
        destroyed = true;
        if (const Class* c = def(); c && c->destroy) c->destroy(handle, fields(), c->user);
    }
    void startup() {}
    void tick() {
        // the frame time as uShell::move (0x82E9F0) makes it before uActor::move: cWorkRate's update (0x463C50) sets
        // m_delta_time = the line's delta x the game / player rates (type 9) x its own multiplier (set_speed). Without
        // it a plugin shell ran at the line's delta whatever the rates (slow time, the player rate) said
        if (!this->mWorkRate.mpModel) this->mWorkRate.mpModel = reinterpret_cast<uDevil4Model*>(this);
        reinterpret_cast<void(__thiscall*)(cWorkRate*)>(kWorkRateUpdate)(&this->mWorkRate);
        if (linger >= 0.0f) {                  // ended: its effects fade, then it goes
            linger -= this->m_delta_time;
            if (animated) move_motion();
            custom_utils::updateLmat(this);
            custom_utils::updateWmat(this);
            if (linger < 0.0f || !alive(owner)) die();
            return;
        }
        if (dead) return;
        if (!alive(owner)) { finish(); return; }
        const float dt = this->m_delta_time;
        if (const Class* c = def(); c && c->update) c->update(handle, fields(), dt, c->user);
        if (dead) return;
        if (stuck) follow();
        else if (moving) move(dt);
        if (animated) move_motion();
        custom_utils::updateLmat(this);
        custom_utils::updateWmat(this);
        if (coll_ready) custom_utils::collide(&coll);
    }
    // uModel::moveMotion 0x9F89D0 (__stdcall, the model): the frame advances and the joints take the motion's pose, as
    // uDevil4Model::move 0x522D81 does before the matrices (a shell's tick replaces that move)
    void move_motion() {
        constexpr uintptr_t kMoveMotion = 0x009F89D0;
        reinterpret_cast<void(__stdcall*)(void*)>(kMoveMotion)(this);
    }
    void move(float dt) {
        float from[3] = {this->mPos.x, this->mPos.y, this->mPos.z};
        float to[3] = {from[0] + vel[0] * dt, from[1] + vel[1] * dt, from[2] + vel[2] * dt};
        if (wall_test) {
            // the game's own shell cast (uPlShl::updatePos 0x830650 / SE 0xA37550): type 0x7F, filter COLL_SHELL, one-sided,
            // so a ceiling met from above (its back) is passed and the floor / a facing wall stop it
            collision::CollParam param = collision::line_param(collision::COLL_SHELL);
            MtLineSegment seg{{from[0], from[1], from[2]}, {to[0], to[1], to[2]}};
            collision::LineResult hit{};
            if (collision::find_intersection(&param, &seg, false, &hit)) {
                this->mPos.x = hit.hitPos.x; this->mPos.y = hit.hitPos.y; this->mPos.z = hit.hitPos.z;
                moving = false;
                const float p[3] = {hit.hitPos.x, hit.hitPos.y, hit.hitPos.z};
                const float n[3] = {hit.hitPlane.x, hit.hitPlane.y, hit.hitPlane.z};
                if (const Class* c = def(); c && c->wall) c->wall(handle, fields(), p, n, c->user);
                return;
            }
        }
        this->mPos.x = to[0]; this->mPos.y = to[1]; this->mPos.z = to[2];
    }
    void follow() {
        const float* m = alive(stuck) ? joint_wmat(stuck, stuck_joint) : nullptr;
        if (!m) { stuck = 0; stuck_joint = -1; return; }   // gone: let go where it is
        float scale[3];
        for (int k = 0; k < 3; ++k) scale[k] = std::sqrt(dot3(m + 4 * k, m + 4 * k));
        float p[3] = {m[12], m[13], m[14]};
        for (int k = 0; k < 3; ++k)
            for (int a = 0; a < 3; ++a) p[a] += local_pos[k] * m[4 * k + a];
        this->mPos.x = p[0]; this->mPos.y = p[1]; this->mPos.z = p[2];
        float r[9];                            // rows: local rotation x the joint's unit axes
        for (int i = 0; i < 3; ++i)
            for (int a = 0; a < 3; ++a) {
                float v = 0.0f;
                for (int k = 0; k < 3; ++k) v += local_rot[3 * i + k] * (scale[k] > 1e-6f ? m[4 * k + a] / scale[k] : 0.0f);
                r[3 * i + a] = v;
            }
        float q[4];
        rows_to_quat(r, q);
        this->mQuat.x = q[0]; this->mQuat.y = q[1]; this->mQuat.z = q[2]; this->mQuat.w = q[3];
    }
    void onhit(void* atk_param, void* dfd_param) {
        const Class* c = def();
        if (dead || !c || !c->hit) return;
        Hit h{};
        h.own_group = (uintptr_t)atk_param;
        h.group = (uintptr_t)dfd_param;
        if (h.group) {
            const uintptr_t mgr = at<uintptr_t>(h.group, 0x98);
            h.victim = mgr ? at<uintptr_t>(mgr, 0xD8) : 0;
            h.can_stick = mgr ? at<uint8_t>(mgr, 0x34E) : 0;
            h.pos[0] = at<float>(h.group, 0x30); h.pos[1] = at<float>(h.group, 0x34); h.pos[2] = at<float>(h.group, 0x38);
        }
        c->hit(handle, fields(), &h, c->user);
    }
    void render(void* trans) {
        auto* m = (uDevil4Model*)this;
        const uintptr_t context = at<uintptr_t>((uintptr_t)trans, 0x2A90);
        if (!model_res || !context || !at<uint8_t>(context, 0x1FC)) return;
        if (!m->mpRModel || !m->flags.bits.mTransMode) return;
        uactor_sdk::render_call(m, trans);
    }
    void destructor(uint32_t flag) {
        end_effects();
        notify_destroy();
        {
            Lock lock;
            const int i = (int)(handle & 0x3FF) - 1;
            if (i >= 0 && i < kSlots && g_slots[i].unit == (uintptr_t)this) {
                g_slots[i].unit = 0;
                ++g_slots[i].gen;
            }
        }
        if (coll_ready) ((void(__fastcall*)(uCollisionMgr*, int))kCollMgrDtor)(&coll, 0);
        const uintptr_t r = model_res;
        model_res = 0;
        CustomActor::destructor(flag);         // the model's own reference goes with it
        if (r) devil4_sdk::release_resource((cResource*)r);
    }
};

Shell* get(uint32_t h) {
    const int i = (int)(h & 0x3FF) - 1;
    if (i < 0 || i >= kSlots) return nullptr;
    const Slot s = g_slots[i];
    if (s.unit <= 1 || (s.gen & 0x3FFFFF) != (h >> 10)) return nullptr;   // 1 = reserved by a spawn in progress
    Shell* sh = (Shell*)s.unit;
    return sh->dead ? nullptr : sh;
}

} // namespace

int add_class(const Class& c) {
    init_lock();
    Lock lock;
    if (g_classes.size() >= 256) return -1;
    g_classes.push_back(c);
    return (int)g_classes.size() - 1;
}

namespace {
uint32_t spawn_data(int cls, uintptr_t owner, const float* pos3, float yaw, const Data* data);
}
uint32_t spawn(int cls, uintptr_t owner, const float* pos3, float yaw) {
    // the owner character's shell data (its own collision manager reports this shell as the attacker)
    const character_files::Files* f = player_classes::files_of(owner);
    return spawn_data(cls, owner, pos3, yaw, f ? data_for(f->shells.col, f->shells.atk) : nullptr);
}
uint32_t spawn_with(int cls, uintptr_t owner, const float* pos3, float yaw, const char* col, const char* atk) {
    if (!col || !atk) return 0;
    return spawn_data(cls, owner, pos3, yaw, data_for(col, atk));
}
namespace {
uint32_t spawn_data(int cls, uintptr_t owner, const float* pos3, float yaw, const Data* data) {
    init_lock();
    if (cls < 0 || cls >= (int)g_classes.size() || !alive(owner) || !pos3) return 0;
    const Class& c = g_classes[cls];
    int slot = -1;
    {
        Lock lock;
        for (int i = 0; i < kSlots; ++i)
            if (!g_slots[i].unit) { slot = i; break; }
        if (slot < 0) return 0;
        g_slots[slot].unit = 1;                // reserved
    }
    const size_t size = Shell::fields_offset() + c.fields_size;
    void* mem = devil4_sdk::mt_allocate_heap(size, 16);
    if (!mem) {
        Lock lock;
        g_slots[slot].unit = 0;
        return 0;
    }
    std::memset(mem, 0, size);
    Shell* s = new (mem) Shell(cls, owner, pos3, yaw);
    uint32_t h;
    {
        Lock lock;
        g_slots[slot].unit = (uintptr_t)s;
        h = ((g_slots[slot].gen & 0x3FFFFF) << 10) | (uint32_t)(slot + 1);
    }
    s->handle = h;
    if (data) {
        custom_utils::load_atk_col((void*)data->atk_res, (void*)data->col_res, &s->coll, s);
        s->coll_ready = true;
        s->data = data;
    }
    custom_utils::updateLmat(s);
    custom_utils::updateWmat(s);
    devil4_sdk::spawn_or_something((void*)sUnitPtr, (MtObject*)s, kLine);
    return h;
}
} // namespace

uintptr_t unit(uint32_t h) { return (uintptr_t)get(h); }
void set_speed(uint32_t h, float rate) {
    if (Shell* shell = get(h)) shell->mWorkRate.mWorkRate = rate;
}
void* fields(uint32_t h) { Shell* s = get(h); return s ? s->fields() : nullptr; }
uintptr_t owner(uint32_t h) { Shell* s = get(h); return s ? s->owner : 0; }
uintptr_t owner_of_unit(uintptr_t unit) {
    if (unit <= 1) return 0;
    init_lock();
    Lock lock;
    for (const Slot& slot : g_slots)
        if (slot.unit == unit) return reinterpret_cast<const Shell*>(unit)->owner;
    for (const Adopted& shape : g_adopted)
        if (shape.unit == unit) return shape.owner;
    return 0;
}
void adopt(uintptr_t unit, uintptr_t owner) {
    if (!unit || !owner) return;
    init_lock();
    Lock lock;
    Adopted* place = &g_adopted[g_next_adopted++ % kMostAdopted];   // (all taken: the oldest)
    for (Adopted& shape : g_adopted)
        if (!shape.unit) { place = &shape; break; }
    *place = {unit, owner};
}
void disown(uintptr_t unit) {
    init_lock();
    Lock lock;
    for (Adopted& shape : g_adopted)
        if (shape.unit == unit) shape = {};
}
bool adopted(uintptr_t unit) {
    if (!unit) return false;
    init_lock();
    Lock lock;
    for (const Adopted& shape : g_adopted)
        if (shape.unit == unit) return true;
    return false;
}
int class_of(uint32_t h) { Shell* s = get(h); return s ? s->cls : -1; }

bool get_pos(uint32_t h, float* p) {
    Shell* s = get(h);
    if (!s || !p) return false;
    p[0] = s->mPos.x; p[1] = s->mPos.y; p[2] = s->mPos.z;
    return true;
}
void set_pos(uint32_t h, const float* p) {
    Shell* s = get(h);
    if (!s || !p || s->stuck) return;
    s->mPos.x = p[0]; s->mPos.y = p[1]; s->mPos.z = p[2];
}
void set_rot(uint32_t h, const float* q) {
    Shell* s = get(h);
    if (!s || !q || s->stuck) return;
    s->mQuat.x = q[0]; s->mQuat.y = q[1]; s->mQuat.z = q[2]; s->mQuat.w = q[3];
}
void look_along(uint32_t h, const float* dir) {
    Shell* s = get(h);
    if (!s || !dir || s->stuck) return;
    float z[3] = {dir[0], dir[1], dir[2]};
    if (dot3(z, z) < 1e-8f) return;
    norm3(z);
    float up[3] = {0.0f, 1.0f, 0.0f};
    if (std::fabs(z[1]) > 0.999f) { up[1] = 0.0f; up[2] = 1.0f; }   // straight up / down: another up
    float x[3] = {up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2], up[0] * z[1] - up[1] * z[0]};
    norm3(x);
    const float y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
    const float r[9] = {x[0], x[1], x[2], y[0], y[1], y[2], z[0], z[1], z[2]};
    float q[4];
    rows_to_quat(r, q);
    s->mQuat.x = q[0]; s->mQuat.y = q[1]; s->mQuat.z = q[2]; s->mQuat.w = q[3];
}
void set_velocity(uint32_t h, const float* v, bool wall_test) {
    Shell* s = get(h);
    if (!s) return;
    s->vel[0] = v ? v[0] : 0.0f; s->vel[1] = v ? v[1] : 0.0f; s->vel[2] = v ? v[2] : 0.0f;
    s->moving = v && (v[0] != 0.0f || v[1] != 0.0f || v[2] != 0.0f);
    s->wall_test = wall_test;
}

bool set_model(uint32_t h, const char* path) {
    Shell* s = get(h);
    if (!s || !path || !*path || s->model_res) return false;
    char buf[128];
    strncpy_s(buf, path, _TRUNCATE);
    const uintptr_t r = (uintptr_t)devil4_sdk::get_stuff_from_files((MtDTI*)kDtiModel, buf, 1);
    if (!r) return false;
    auto* m = (uDevil4Model*)s;
    custom_utils::get_model(m, (void*)r);
    m->mCameraTransparencyEnable = false;
    m->Render.mVFCullLevel = 0;
    m->mLightGroup = ((const uDevil4Model*)s->owner)->mLightGroup;   // lit as its owner
    s->model_res = r;
    return true;
}
// uModel::setMotionEx 0x9F9FD0 (eax motion, edx layer, xmm1 interp, xmm3 speed; stack this, start, attr), as
// EnemyClasses::play: block `block` of the LMT just put in bank 0 (motion number = bank << 8 | block), layer 0
bool play_motion(uint32_t h, const char* lmt_path, int block, float speed) {
    Shell* s = get(h);
    if (!s || !s->model_res || !lmt_path || !*lmt_path || block < 0 || block > 0xFF) return false;
    if (!devil4_sdk::load_motion_bank(s, lmt_path, 0)) return false;
    constexpr uintptr_t kSetMotionEx = 0x009F9FD0;
    const uintptr_t function = kSetMotionEx;
    const int motion = block;
    const float interp = 0.0f;
    void* model = s;
    __asm {
        pushad
        push 0              // attr
        push 0              // start frame
        push model          // this
        movss xmm1, interp
        movss xmm3, speed
        mov eax, motion
        xor edx, edx        // layer 0
        call function
        popad
    }
    s->animated = true;
    return true;
}

void show(uint32_t h, bool visible) {
    Shell* s = get(h);
    if (!s) return;
    uint32_t& f = at<uint32_t>((uintptr_t)s, 4);
    f = visible ? (f | 0x4000u) : (f & ~0x4000u);
}

bool set_collision(uint32_t h, int col_group, int atk_entry, float life, bool through) {
    Shell* s = get(h);
    if (!s || !s->coll_ready || col_group < 0 || atk_entry < 0) return false;
    const Data* d = s->data;
    if (!d || atk_entry >= at<int>(d->atk_res, 0x60)) return false;
    uCollisionMgr* mgr = &s->coll;
    const uintptr_t fn = kSetColAtk;
    uintptr_t g = 0;
    __asm {
        pushad
        mov ebx, esp
        push atk_entry
        push mgr
        or edx, -1
        mov eax, col_group
        call fn
        mov esp, ebx
        mov g, eax
        popad
    }
    if (!g) return false;
    at<float>(g, 0x14C) = life;                          // mLife
    at<float>(g, 0x148) = 0.0f;                          // mOffset
    at<uintptr_t>(g, 0x140) = (uintptr_t)&s->mWmat;      // mpRefMat: follows the shell
    at<uint8_t>(g, 0x64) = through ? 0 : 1;              // mNoThrough
    s->groups[s->next_group] = (cCollisionGroup*)g;
    s->next_group = (s->next_group + 1) % kMaxGroups;
    return true;
}
bool set_group_range(uintptr_t attack_group, int range_type) {
    if (!attack_group || range_type < 0 || range_type > 2) return false;
    constexpr uintptr_t kGroupAttackStatus = 0xA4;   // cCollisionGroup::mAttackStatus (setCollision_1 0x50CA60 copies the entry)
    at<int>(attack_group, kGroupAttackStatus + offsetof(kAttackStatus, mRangeType)) = range_type;
    return true;
}
void clear_collision(uint32_t h) {
    Shell* s = get(h);
    if (!s || !s->coll_ready) return;
    for (cCollisionGroup*& g : s->groups) {
        if (g && custom_utils::group_in_table(&s->coll, g)) at<float>((uintptr_t)g, 0x14C) = 0.0f;   // its life is over
        g = nullptr;
    }
}

bool stick(uint32_t h, uintptr_t actor, const float* p) {
    Shell* s = get(h);
    if (!s || !actor || !p || !alive(actor)) return false;
    const int n = (int)at<uint32_t>(actor, kJointNum);
    int best = -1;
    float best_d = 3.4e38f;
    for (int i = 0; i < n; ++i) {
        const float* m = joint_wmat(actor, i);
        if (!m) break;
        const float d[3] = {p[0] - m[12], p[1] - m[13], p[2] - m[14]};
        const float dd = dot3(d, d);
        if (dd < best_d) { best_d = dd; best = i; }
    }
    const float* m = joint_wmat(actor, best);
    if (!m) return false;
    // the shell's place and turn in the joint's frame (axes divided by their length: joints may be scaled)
    const float pos[3] = {s->mPos.x, s->mPos.y, s->mPos.z};
    const float d[3] = {pos[0] - m[12], pos[1] - m[13], pos[2] - m[14]};
    for (int k = 0; k < 3; ++k) {
        const float len2 = dot3(m + 4 * k, m + 4 * k);
        s->local_pos[k] = len2 > 1e-8f ? dot3(d, m + 4 * k) / len2 : 0.0f;
    }
    const float q[4] = {s->mQuat.x, s->mQuat.y, s->mQuat.z, s->mQuat.w};
    float r[9];
    quat_to_rows(q, r);
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) {
            const float len = std::sqrt(dot3(m + 4 * k, m + 4 * k));
            s->local_rot[3 * i + k] = len > 1e-6f ? dot3(r + 3 * i, m + 4 * k) / len : 0.0f;
        }
    s->stuck = actor;
    s->stuck_joint = best;
    s->moving = false;
    return true;
}
void unstick(uint32_t h) {
    Shell* s = get(h);
    if (!s) return;
    s->stuck = 0;
    s->stuck_joint = -1;
}
uintptr_t stuck_to(uint32_t h) {
    Shell* s = get(h);
    return s && s->stuck && alive(s->stuck) ? s->stuck : 0;
}
void end(uint32_t h) {
    Shell* s = get(h);
    if (s) s->wind_down();
}

uintptr_t effect(uint32_t h, const char* path, bool follow, uint32_t group) {
    Shell* s = get(h);
    if (!s || !path || !*path) return 0;
    char buf[128];
    strncpy_s(buf, path, _TRUNCATE);
    float pos[4] = {s->mPos.x, s->mPos.y, s->mPos.z, 0.0f};
    float rot[4] = {s->mQuat.x, s->mQuat.y, s->mQuat.z, s->mQuat.w};
    // following: the shell is its owner; placed: its owner is the player (it outlives the shell)
    void* owner_unit = follow ? (void*)s : (void*)s->owner;
    const uintptr_t e = (uintptr_t)devil4_sdk::effect_generator(buf, owner_unit, 0x14, group, 0xFFFFFFFF, !follow,
                                                                follow ? nullptr : pos, follow ? nullptr : rot);
    if (e && follow) {
        for (uintptr_t& slot : s->fx) {
            if (!slot || !devil4_sdk::check_exists_in_moveline((void*)slot, 0x14)) { slot = e; break; }
        }
    }
    return e;
}

int list(int cls, uintptr_t own, uint32_t* out, int max) {
    init_lock();
    Lock lock;
    int n = 0;
    for (int i = 0; i < kSlots; ++i) {
        const Slot sl = g_slots[i];
        if (sl.unit <= 1) continue;
        Shell* s = (Shell*)sl.unit;
        if (s->dead || (cls >= 0 && s->cls != cls) || (own && s->owner != own)) continue;
        if (out && n < max) out[n] = ((sl.gen & 0x3FFFFF) << 10) | (uint32_t)(i + 1);
        ++n;
    }
    return n;
}

bool install() {
    static bool done = false;
    if (!done) {
        init_lock();
        rollback::add_range("PlayerShells", g_slots, sizeof g_slots);
        done = true;
    }
    return true;
}

} // namespace player_shells
