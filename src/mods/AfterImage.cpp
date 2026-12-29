#include "AfterImage.hpp"
#include "../sdk/Custom.hpp"
#include "../sdk/Devil4.hpp"
#include "../sdk/FrameHooks.hpp"
#include "../sdk/InputCommand.hpp"
#include "../sdk/LocalWorld.hpp"
#include "../sdk/MtDTI.hpp"
#include "../sdk/OwnObject.hpp"
#include "../sdk/Players.hpp"
#include "../sdk/PlayerTypes.hpp"
#include "../sdk/RimGlow.hpp"
#include "../sdk/sArea.hpp"
#include "../sdk/sUnit.hpp"
#include "../sdk/TestSwitch.hpp"
#include "../dev/model_ext/ModelExtension.hpp"
#include "../dev/motion_blur/MotionBlur.hpp"
#include "../dev/postfx/PostFX.hpp"
#include "../dev/postfx/Tags.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <mutex>
#include <vector>

namespace after_image {

bool  trail          = false;
bool  gate_inertia   = true;
float trail_speed    = 5.0f;
bool  gate_velocity  = false;
float velocity_speed = 8.0f;
bool  gate_dodge     = false;
bool  dodge_jumps    = false;
bool  gate_mods      = true;
float trail_interval = 5.0f;
float hold_frames    = 20.0f;
float fade_frames    = 10.0f;
int   pool_size      = 8;

bool  glow           = true;
float rim_color[3]   = { 0.35f, 0.6f, 1.0f };
float rim_power      = 1.0f;
float rim_reach      = 0.35f;
float opacity        = 1.0f;
bool  keep_mask      = false;
bool  through_walls  = false;
bool  smear          = true;
bool  streak         = true;
float streak_opacity = 0.5f;
float streak_length  = 8.0f;
bool  cycle          = false;
float cycle_speed    = 1.2f;

bool  use_model_paths = false;
char  model_paths[2][4][128] = {
    { "model\\game\\pl006\\pl006_afimg", "model\\game\\pl006\\pl006_01_afimg", "model\\game\\pl006\\pl006_02_afimg",
      "model\\game\\pl006\\pl006_03_afimg" },
    { "", "", "", "" },
};

namespace {
struct Tint { float rgb[3]; float alpha; bool shaped = false; float shape[4] = {}; };   // shape: reach from / to, brightness from / to
bool spawn_copy(uintptr_t pl, bool warm, const Tint* tint = nullptr);   // (below)

template <class T> inline T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }
constexpr float kSmearFrames = 4.0f;   // the smear's length in frames of the player's movement

// ---- Smear -------------------------------------------------------------------------------------------------------
// The game's object motion blur (MotionBlur, Vibed\DXVK\README.md "The game's own motion blur"): units with trans
// mode bit 0x20 are drawn again into its velocity map from their mWmat and mPrevWmat. A copy stands still, so its
// mPrevWmat is set at each draw to its mWmat moved back by the player's velocity when it was left x kSmearFrames
// (x its strength, so the streak fades with it), and the blur stretches it along the way he was going.
constexpr uint32_t kTransMotionBlur = 0x200000;   // cUnit flags bits 16-23 = trans mode; 0x20 = cTrans MOTIONBLUR
constexpr float    kSmearMax        = 120.0f;     // cm at most

// ---- Game addresses ----------------------------------------------------------------------------------------------
constexpr uintptr_t kPlayerId       = 0x1494;           // uPlayer::mPlayerID: 0 Dante, 1 Nero
constexpr uintptr_t kMoveVel        = 0x1E1C;           // uPlayer::mMoveVel
constexpr uintptr_t kActionNo       = 0x14F0;           // uPlayer::mActionNo
constexpr uint32_t  kActionDamage   = 20;               // a hit reaction (being knocked away moves him fast too)
constexpr uintptr_t kCmnShlVtbl     = 0x00BE6720;       // uPlCmnShl000::vftable (the evade sensor)
constexpr uintptr_t kCmnShlOwner    = 0x17B0;           // its owner (uPlayer*)
constexpr int       kCmnShlLine     = 0x12;             // the unit line uPlCmnShl000::create puts it on
constexpr uintptr_t kPartModels[3]  = { 0x3270, 0x4340, 0x52C0 };   // uPlayerNero / uPlayerDante mHead, mHair, mCoat (a uDevil4Model first)
constexpr int       kPartJoint[3]   = { 4, 4, 2 };      // the copy's joint each part hangs from

// ---- The glow's textures (rim_glow: the shared black / white, our cube) -------------------------------------------
rim_glow::Cube g_cubes[kPoolMax];   // each copy's glow colour (its pool slot's): rim_color, or its hue with the colour cycle
float g_hue = 0.0f;                  // the colour cycle's hue now (0-1), game thread

void hue_rgb(float h, float out[3]) {
    for (int i = 0; i < 3; ++i) {
        const float k = std::fabs(std::fmod(h + (i == 0 ? 0.0f : i == 1 ? 2.0f / 3.0f : 1.0f / 3.0f), 1.0f) * 6.0f - 3.0f);
        out[i] = std::clamp(k - 1.0f, 0.0f, 1.0f);
    }
}

// Render thread (on_frame): the textures once the game's system textures exist, then the cube's colour as it changes.
void update_textures() {
    if (rim_glow::update_base()) g_cubes[0].update(rim_color);   // (the others with the pool, in on_frame)
}

bool textures_ready() {
    if (!rim_glow::base_ready()) return false;
    for (const rim_glow::Cube& c : g_cubes)
        if (!c.ready()) return false;
    return true;
}

// ---- Replacement models -------------------------------------------------------------------------------------------
struct Loaded { char path[128]; void* res; };
Loaded g_loaded[2][4] = {};
bool g_reload = false;

void release_loaded() {
    for (auto& per : g_loaded)
        for (Loaded& l : per) {
            if (l.res) devil4_sdk::release_resource((cResource*)l.res);
            l = Loaded{};
        }
}

// The replacement rModel for a part, loaded once per path (game thread), or 0.
uintptr_t replacement(int character, int part) {
    if (!use_model_paths) return 0;
    const char* path = model_paths[character][part];
    Loaded& l = g_loaded[character][part];
    if (std::strcmp(l.path, path) != 0) {
        if (l.res) devil4_sdk::release_resource((cResource*)l.res);
        strcpy_s(l.path, path);
        l.res = path[0] ? devil4_sdk::get_stuff_from_files((MtDTI*)rModelDTI, l.path, 1) : nullptr;
    }
    return (uintptr_t)l.res;
}

// ---- The copy --------------------------------------------------------------------------------------------------------
constexpr int kParts = 3;           // head, hair, coat
constexpr int kFixed = 1 + kParts;  // the body (the unit itself) and the parts; the attachments' copies follow
constexpr uint32_t ATTR_VISIBLE = 0x4000;   // cUnit flags: an attachment follows its owner's visibility through it
enum Look : uint8_t { LOOK_NONE, LOOK_PLAIN, LOOK_GLOW };
// what a model's materials were set up for: the look and the options it reads at set-up
uint8_t setup_key(Look look) { return (uint8_t)(look | (keep_mask ? 4 : 0) | (through_walls ? 8 : 0)); }

using rim_glow::Saved;

// One model of a copy and what was done to its materials. Its memory is the copy's to free (the game deletes a unit
// without running C++ destructors).
struct ModelSlot {
    uDevil4Model* m;
    uintptr_t built;        // the rModel it was set up with
    bool on;                // in this copy (a model the player has and shows)
    Look look;              // what its materials were turned into
    uint8_t key;            // and with which options (setup_key)
    Saved* saved;
    uint32_t saved_num, saved_cap;
};

struct Clone;
Clone* g_pool[kPoolMax] = {};
// Players tick on job threads side by side (every unit line starts parallel; only Coop makes the players' serial), so a
// player and his clones leaving copies on one frame could take the same idle copy: one set its model up again, freeing the
// joints the other was writing (a crash report of NG3 Ryu's, 2026-12-27). Held from picking a copy until it is posed.
std::recursive_mutex g_pool_lock;
uint32_t g_spawns = 0, g_made = 0, g_rebuilds = 0, g_reused_busy = 0;
uint32_t g_frame_no = 0;        // (test: the hitch log's frame count)
bool hitch_log() { static const bool on = test_switch("DMC4_HITCH_LOG") != nullptr; return on; }
int g_attachments_copied = 0;      // on the last copy

struct Clone : CustomUnit<Clone> {
    uDevil4Model parts[kParts];
    ModelSlot* slots = nullptr;     // kFixed, then one per attachment copied so far
    int slot_num = 0, slot_cap = 0;
    int pool_index = 0;
    bool active = false;
    float age = 0.0f;
    float smear_vec[3] = {};        // cm: where the copy "was" a frame ago, back along the player's way (at full strength)
    float hue = 0.0f;               // the colour cycle's hue when it was left
    float strength = 0.0f;          // the last apply()'s
    bool tinted = false;            // a mod's own copy (spawn_tinted): the glow in its own colour, at its own strength
    float tint[3] = { 1.0f, 1.0f, 1.0f };
    float tint_alpha = 1.0f;
    bool shaped = false;            // spawn_shaped: the glow's reach / brightness change over its life
    float shape[4] = {};
    int warming = 0;                // frames left of a warm-up: drawn at strength 0, then hidden

    explicit Clone(int index) : pool_index(index) {
        for (int i = 0; i < kParts; ++i) {
            uactor_sdk::uDevil4ModelCons(&parts[i]);
            parts[i].mpParent = this;
            parts[i].ParentJoint = kPartJoint[i];
        }
        grow(kFixed);
        mActorType = 5;
        mWorkRate.mType = 9;
        hide();
    }

    // The slots up to `n`: the body and parts, then a model of its own per attachment (made here, freed by destructor).
    // ModelExtension leaves them all alone: their .mod paths are the player's, and its lists would hang chains and
    // attachments on them and hide them.
    bool grow(int n) {
        if (n > slot_cap) {
            const int cap = std::max({ n, slot_cap * 2, 8 });
            auto* s = (ModelSlot*)std::realloc(slots, cap * sizeof(ModelSlot));
            if (!s) return false;
            std::memset(s + slot_cap, 0, (cap - slot_cap) * sizeof(ModelSlot));
            slots = s;
            slot_cap = cap;
        }
        while (slot_num < n) {
            ModelSlot& s = slots[slot_num];
            if (slot_num == 0) s.m = (uDevil4Model*)this;
            else if (slot_num <= kParts) s.m = &parts[slot_num - 1];
            else {
                void* mem = _aligned_malloc(sizeof(uDevil4Model), 16);
                if (!mem) return false;
                std::memset(mem, 0, sizeof(uDevil4Model));
                uactor_sdk::uDevil4ModelCons(mem);
                s.m = (uDevil4Model*)mem;
                s.m->mTransparency = 0.0f;
            }
            model_extension::exclude((uintptr_t)s.m);
            ++slot_num;
        }
        return true;
    }

    void hide() {
        for (int k = 0; k < slot_num; ++k) {
            slots[k].m->mTransparency = 0.0f;
            slots[k].on = false;
        }
        active = false;
    }

    // a model of the player's the copy leaves out: hidden by ModelExtension's <hide> (or otherwise), or an attachment
    // whose owner isn't shown
    static bool left_out(uDevil4Model* src, bool attachment) {
        if (src->mTransparency <= 0.0f || model_extension::hidden((uintptr_t)src)) return true;
        return attachment && !(at<uint32_t>((uintptr_t)src, 0x04) & ATTR_VISIBLE);
    }

    // The model's materials back to what setMaterials made (before they are rebuilt or destroyed: the textures put
    // in are the mod's).
    static void restore(ModelSlot& s) {
        for (uint32_t i = 0; i < s.saved_num; ++i) rim_glow::restore(s.saved[i]);
        s.saved_num = 0;
        s.look = LOOK_NONE;
        s.key = 0;
    }

    // Plain: alpha blended, no depth write. Glow: additive transparent mode, black albedo, the rim cube (and a white
    // mask), a permutation with the specular term, the fresnel turned into a rim.
    static void set_look(ModelSlot& s, Look want, rim_glow::Cube* cube) {
        if (s.look == want && s.key == setup_key(want)) return;
        restore(s);
        const uDevil4Model* m = s.m;
        const uintptr_t* mats = (const uintptr_t*)m->mpMaterial;
        const uint32_t num = mats ? m->MaterialNum : 0;
        if (num > s.saved_cap) {
            auto* p = (Saved*)std::realloc(s.saved, num * sizeof(Saved));
            if (!p) return;
            s.saved = p;
            s.saved_cap = num;
        }
        for (uint32_t i = 0; i < num; ++i) {
            const uintptr_t mat = mats[i];
            if (!mat || !rim_glow::is_standard(mat)) continue;
            Saved& v = s.saved[s.saved_num++];
            v = rim_glow::save(mat);
            rim_glow::put_look(v, want == LOOK_GLOW, cube, keep_mask, through_walls);
        }
        s.look = want;
        s.key = setup_key(want);
    }

    // Slot k set up as `src` (the player's model, its replacement, or an attachment) once, then posed as it is now.
    bool take(int k, uDevil4Model* src, uintptr_t rmodel, Look want) {
        ModelSlot& s = slots[k];
        uDevil4Model* m = s.m;
        s.on = false;
        m->mTransparency = 0.0f;
        if (!src || !rmodel || left_out(src, k >= kFixed)) return false;
        if (s.built != rmodel) {
            restore(s);
            custom_utils::get_model(m, (void*)rmodel);
            s.built = rmodel;
            ++g_rebuilds;
            m->mCameraTransparencyEnable = false;
            m->Render.mVFCullLevel = 0;
            m->Render.mRenderMode = 0;
            m->mShadowCastGroup = 0;
            m->mShadowRecvGroup = 0;
            if (k == 0) {
                m->Render.mZPrepassDist = 2000;
                m->Render.mPriorityBias = -100;
            }
        }
        set_look(s, want, &g_cubes[pool_index >= 0 && pool_index < kPoolMax ? pool_index : 0]);
        if (smear) at<uint32_t>((uintptr_t)m, 0x04) |= kTransMotionBlur;
        else at<uint32_t>((uintptr_t)m, 0x04) &= ~kTransMotionBlur;
        const uint32_t n = std::min(src->mJointNum, m->mJointNum);
        for (uint32_t i = 0; i < n; ++i) m->mpJoint[i].mWmat = src->mpJoint[i].mWmat;
        // the parts the player shows (Dante's Dreadnought meshes are off until he uses it); a replacement model's part
        // numbers are its own: all on
        if (rmodel == src->mpRModel) std::memcpy(m->mPartsDisp, src->mPartsDisp, sizeof m->mPartsDisp);
        else std::memset(m->mPartsDisp, 0xFF, sizeof m->mPartsDisp);
        if (k >= kFixed) {                  // an attachment's copy hangs from nothing: its place as the source's now
            m->mWmat = src->mWmat;
            m->mLightGroup = src->mLightGroup;
        }
        s.on = true;
        return true;
    }

    void activate(uintptr_t pl, const float vel[3]) {
        const int character = at<uint32_t>(pl, kPlayerId) == 1 ? 1 : 0;
        float len = std::sqrt(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]) * kSmearFrames;
        const float fit = len > kSmearMax ? kSmearMax / len : 1.0f;
        for (int i = 0; i < 3; ++i) smear_vec[i] = vel[i] * kSmearFrames * fit;
        hue = g_hue;
        const Look want = ((glow || tinted) && textures_ready()) ? LOOK_GLOW : LOOK_PLAIN;
        auto* body = (uDevil4Model*)pl;
        mPos = body->mPos;
        mQuat = body->mQuat;
        // the body and parts, then what ModelExtension attaches to them and to those attachments
        std::vector<uintptr_t> sources;
        for (int k = 0; k < kFixed; ++k) {
            auto* src = k == 0 ? body : (uDevil4Model*)(pl + kPartModels[k - 1]);
            if (k > 0 && own_object::part_hidden(pl, k - 1)) {   // Vergil's human hair in his DT, his coat with the wings
                take(k, nullptr, 0, want);
                continue;
            }
            sources.push_back((uintptr_t)src);
            // the replacement models are Dante's / Nero's: a class on an own object (Vergil, in Dante's role) keeps its own
            const uintptr_t rep = player_types::has_base_object(pl) ? replacement(character, k) : 0;
            take(k, src, rep ? rep : src->mpRModel, want);
        }
        int k = kFixed;
        for (size_t o = 0; o < sources.size(); ++o)
            for (uintptr_t a : model_extension::attachments_of(sources[o])) {
                if (std::find(sources.begin(), sources.end(), a) != sources.end() || !grow(k + 1)) continue;
                sources.push_back(a);
                auto* src = (uDevil4Model*)a;
                take(k++, src, src->mpRModel, want);
            }
        for (int j = k; j < slot_num; ++j) take(j, nullptr, 0, want);   // spares from a copy with more attachments
        g_attachments_copied = k - kFixed;
        age = 0.0f;
        active = true;
        apply(1.0f);
    }

    // The look's live values (the GUI can change them while copies are out) at `strength` (1 full, 0 gone).
    void apply(float strength) {
        this->strength = strength;
        const float a = std::clamp((tinted ? tint_alpha : opacity) * strength, 0.0f, 1.0f);
        float reach = rim_reach, power = rim_power;
        if (shaped) {   // eased out over its life: most of the change early
            const float life = std::max(hold_frames, 0.0f) + std::max(fade_frames, 0.0f);
            const float t = life > 0.0f ? std::clamp(age / life, 0.0f, 1.0f) : 1.0f;
            const float eased = 1.0f - (1.0f - t) * (1.0f - t);
            reach = std::clamp(shape[0] + (shape[1] - shape[0]) * eased, 0.02f, 1.0f);
            power = std::clamp(shape[2] + (shape[3] - shape[2]) * eased, 0.0f, 4.0f);
        }
        for (int k = 0; k < slot_num; ++k) {
            const ModelSlot& s = slots[k];
            if (!s.on) continue;
            const bool lit = s.look == LOOK_GLOW;
            s.m->mTransparency = lit ? 1.0f : a;     // the glow keeps mAlpha at 1 (uDevil4Model::updateMaterial copies this)
            for (uint32_t i = 0; i < s.saved_num; ++i) rim_glow::set_strength(s.saved[i].mat, lit, a, power, reach);
        }
    }

    void tick() {
        if (!active) return;
        if (warming > 0) {
            apply(0.0f);
            if (--warming == 0) hide();
            return;
        }
        age += m_delta_time;
        const float hold = std::max(hold_frames, 0.0f), fade = std::max(fade_frames, 0.0f);
        if (hitch_log() && age > hold && age - m_delta_time <= hold) spdlog::info("f{} copy {} fades", g_frame_no, pool_index);
        if (age >= hold + fade) {
            if (hitch_log()) spdlog::info("f{} copy {} gone", g_frame_no, pool_index);
            hide();
            return;
        }
        apply(age <= hold || fade <= 0.0f ? 1.0f : 1.0f - (age - hold) / fade);
        if (smear) motion_blur::request_object_pass();
        if (slots[kParts].on) custom_utils::updateWmat(&parts[kParts - 1]);
    }

    void render(void* trans) {
        // (not in its first frames: left in the player's pose where he stands, it lies at his depth and its glow covered
        // him for a frame every time one was left: the streak "flickered where Nero is")
        if (!active || age < 2.0f) return;
        const uintptr_t context = at<uintptr_t>((uintptr_t)trans, 0x2A90);
        if (!context || !at<uint8_t>(context, 0x1FC)) return;
        for (int k = 0; k < slot_num; ++k) {
            uDevil4Model* m = slots[k].m;
            if (!slots[k].on || !m->mpRModel || !m->flags.bits.mTransMode) continue;
            if (smear) {   // where it "was" last frame, for the velocity pass (any pass may read it: set before each)
                m->mPrevWmat = m->mWmat;
                m->mPrevWmat.m4.x -= smear_vec[0] * strength;
                m->mPrevWmat.m4.y -= smear_vec[1] * strength;
                m->mPrevWmat.m4.z -= smear_vec[2] * strength;
            }
            uactor_sdk::render_call(m, trans);
        }
    }

    void destructor(uint32_t flag) {
        for (int k = 0; k < slot_num; ++k) {
            restore(slots[k]);
            std::free(slots[k].saved);
        }
        if (pool_index >= 0 && pool_index < kPoolMax && g_pool[pool_index] == this) g_pool[pool_index] = nullptr;
        for (auto& p : parts) uactor_sdk::uDevil4ModelDest(&p);
        for (int k = kFixed; k < slot_num; ++k) {
            uactor_sdk::uDevil4ModelDest(slots[k].m);
            _aligned_free(slots[k].m);
        }
        std::free(slots);
        CustomActor::destructor(flag);
    }
};

void despawn(int slot) {
    if (Clone* c = g_pool[slot]) {
        g_pool[slot] = nullptr;          // the game deletes it later; its destructor puts the materials back
        c->hide();
        custom_utils::despawn(c);
    }
}

std::atomic<bool> g_spawn_request{ false };
int g_active = 0;
// player 1's gate readings at his last tick (readout)
float g_inertia = 0.0f, g_speed = 0.0f;
bool g_dodging = false, g_requested = false;

// Each player's trail (player_info's index): his copy timer and his last position (for the speed gate). The pool of
// copies is shared: a copy takes the pose of whoever asked for it.
constexpr int kPlayers = 4;
struct Trail {
    uintptr_t player = 0;
    float timer = 0.0f;
    float last_pos[3] = {};
    float vel[3] = {};          // cm per frame at his last tick (the smear's way)
};
Trail g_trails[kPlayers];
std::atomic<bool> g_trail_request[kPlayers] = {};   // a mod's move asked for this player's trail since his last tick

// The player has a live uPlCmnShl000: the game's own dodge detector (the shell that pays the last-moment dodge bonus),
// which the start of every evasive move spawns (the lock-on side / back rolls, enemy steps, Trickster dashes, air
// tricks, Gilgamesh rolls, Nero's evade...; also plain jumps; player_move_pipeline.md). It lives up to 20 frames while
// he stays in that move. No action flag says "evasive" (ACT_STAT is stand / jump / attack / guard / run...), so plain
// jumps are told apart by action: JumpBegin 6, Jump 7. The rolls are actions 18 / 19 (uPlayer::moveActPoseJumpBegin
// 0x8233B0 picks the roll's motion from the stick, +0x16B8, then action 19 and createCmnShl000, vtable slot 112).
bool dodging(uintptr_t pl) {
    if (!dodge_jumps) {
        const uint32_t act = at<uint32_t>(pl, kActionNo);
        if (act == 6 || act == 7) return false;
    }
    sUnit* su = devil4_sdk::get_sUnit();
    if (!su) return false;
    for (uintptr_t u = (uintptr_t)su->mMoveLine[kCmnShlLine].mTop; u; u = at<uintptr_t>(u, 0x08)) {
        const uint32_t state = at<uint32_t>(u, 0x04) & 7;
        if (at<uintptr_t>(u, 0) == kCmnShlVtbl && at<uintptr_t>(u, kCmnShlOwner) == pl && (state == 1 || state == 2))
            return true;
    }
    return false;
}

void tick(uintptr_t pl) {
    const int idx = player_info::index_of(pl);
    if (idx < 0 || idx >= kPlayers) return;
    if (idx == 0) {
        std::lock_guard<std::recursive_mutex> pool_guard(g_pool_lock);
        // the pool's upkeep and the panel's Spawn one: once a frame, in player 1's tick
        if (g_reload) {
            g_reload = false;
            release_loaded();
        }
        const int size = std::clamp(pool_size, 1, kPoolMax);
        for (int i = size; i < kPoolMax; ++i) despawn(i);
        // with the local world on (netplay), copies made before it in the synced heaps are a rewind's to free: forgotten
        if (local_world::enabled())
            for (Clone*& c : g_pool)
                if (c && !local_world::contains((uintptr_t)c)) c = nullptr;
        g_active = 0;
        for (int i = 0; i < size; ++i) if (g_pool[i] && g_pool[i]->active) ++g_active;
        if (g_spawn_request.exchange(false)) spawn(pl);
        static uintptr_t warm_room = 0;
        static int room_frames = 0;
        static bool warmed = false;
        const sArea* area = devil4_sdk::get_sArea();
        const uintptr_t room = area ? reinterpret_cast<uintptr_t>(area->aRoomPtr) : 0;
        if (room != warm_room) { warm_room = room; room_frames = 0; warmed = false; }
        if (trail && glow && !warmed && room && ++room_frames > 30) {   // (the plain look isn't drawn at strength 0)
            warmed = true;
            spawn_copy(pl, true);
        }
        g_hue = std::fmod(g_hue + cycle_speed * std::max(at<float>(pl, 0x10), 0.0f) / 60.0f, 1.0f);   // (dt in frames)
    }

    // the gates: any one that is on and open leaves copies
    Trail& t = g_trails[idx];
    const float dt = at<float>(pl, 0x10);   // cUnit::m_delta_time
    const float* pos = &at<float>(pl, 0x30);   // uCoord::mPos
    const float d[3] = { pos[0] - t.last_pos[0], pos[1] - t.last_pos[1], pos[2] - t.last_pos[2] };
    const float speed = (t.player == pl && dt > 0.0f) ? std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) / dt : 0.0f;
    for (int i = 0; i < 3; ++i) t.vel[i] = (t.player == pl && dt > 0.0f) ? d[i] / dt : 0.0f;
    float prev[3];
    std::memcpy(prev, t.last_pos, sizeof prev);
    std::memcpy(t.last_pos, pos, sizeof t.last_pos);
    t.player = pl;
    const float inertia = at<float>(pl, kMoveVel);
    const bool dodge = gate_dodge && dodging(pl);
    const bool requested = g_trail_request[idx].exchange(false) && gate_mods;
    if (idx == 0) {
        g_speed = speed;
        g_inertia = inertia;
        g_dodging = dodge;
        g_requested = requested;
    }
    // the movement gates stay shut while he reels from a hit: a player knocked across the room (another player's combo in
    // co-op) read as fast and left copies where he had been, taking pool copies from the attacker's trail
    const bool hit = at<uint32_t>(pl, kActionNo) == kActionDamage;
    const bool moving = !hit && ((gate_inertia && inertia > trail_speed) || (gate_velocity && speed > velocity_speed));
    const bool open = moving || dodge || requested;
    // the streak follows the same gates, every frame they're open: the IDs of the models a copy would take (the body, the
    // parts, what ModelExtension attaches to them and to those; none it hides)
    if (trail && streak && open) {
        uint8_t ids[post_fx::streak::kMaxIds];
        int n = 0;
        std::vector<uintptr_t> models = { pl };
        for (int part = 0; part < kParts; ++part)
            if (!own_object::part_hidden(pl, part)) models.push_back(pl + kPartModels[part]);
        for (size_t o = 0; o < models.size() && models.size() < 32; ++o)
            for (uintptr_t a : model_extension::attachments_of(models[o]))
                if (std::find(models.begin(), models.end(), a) == models.end()) models.push_back(a);
        // and his joints: spread over the shown models' joints (every k-th, up to kMaxJoints), where a pixel can be his
        float joints[post_fx::streak::kMaxJoints * 3];
        int nj = 0, total = 0;
        for (uintptr_t m : models)
            if (!model_extension::hidden(m)) total += (int)reinterpret_cast<uDevil4Model*>(m)->mJointNum;
        const int step = std::max(1, (total + post_fx::streak::kMaxJoints - 1) / post_fx::streak::kMaxJoints);
        int counter = 0;
        for (uintptr_t m : models) {
            if (n < post_fx::streak::kMaxIds && !model_extension::hidden(m))
                if (const uint8_t id = tags::id_of(m)) ids[n++] = id;
            if (model_extension::hidden(m)) continue;
            auto* model = reinterpret_cast<uDevil4Model*>(m);
            if (!model->mpJoint) continue;
            for (uint32_t j = 0; j < model->mJointNum && nj < post_fx::streak::kMaxJoints; ++j)
                if (counter++ % step == 0) {
                    const MtMatrix& w = model->mpJoint[j].mWmat;
                    joints[nj * 3] = w.m4.x;
                    joints[nj * 3 + 1] = w.m4.y;
                    joints[nj * 3 + 2] = w.m4.z;
                    ++nj;
                }
        }
        post_fx::streak::emit(idx, ids, n, pos, prev, joints, nj);
    } else {
        // nothing new, but his place still: what's left of the streak keeps moving with the camera while it fades
        post_fx::streak::emit(idx, nullptr, 0, pos, prev);
    }
    if (!trail) return;
    t.timer -= dt;
    if (open && t.timer <= 0.0f) {
        spawn(pl);
        t.timer = trail_interval;
    }
}

} // namespace

void request_spawn() { g_spawn_request = true; }

void trail_request(uintptr_t pl) {
    const int idx = player_info::index_of(pl);
    if (idx >= 0 && idx < kPlayers) g_trail_request[idx] = true;
}

bool spawn(uintptr_t pl) { return spawn_copy(pl, false); }
bool spawn_tinted(uintptr_t pl, const float rgb[3], float alpha) {
    if (!rgb) return false;
    const Tint tint{ { rgb[0], rgb[1], rgb[2] }, std::clamp(alpha, 0.0f, 1.0f) };
    return spawn_copy(pl, false, &tint);
}

bool spawn_shaped(uintptr_t pl, const float rgb[3], float alpha, const float shape[4]) {
    if (!rgb || !shape) return false;
    Tint tint{ { rgb[0], rgb[1], rgb[2] }, std::clamp(alpha, 0.0f, 1.0f) };
    tint.shaped = true;
    for (int i = 0; i < 4; ++i) tint.shape[i] = shape[i];
    return spawn_copy(pl, false, &tint);
}

namespace {
// warm: made, posed and drawn at strength 0 for a few frames, then hidden. A room's first copy built its models and drew
// its glow material for the first time mid-dash: a ~30 ms GPU hitch (2560 x 1440), now paid as the room starts.
bool spawn_copy(uintptr_t pl, bool warm, const Tint* tint) {
    static const bool off = test_switch("DMC4_TEST_NO_AFTERIMAGE") != nullptr;   // test: no copies, whatever the settings
    if (!pl || off) return false;
    // rollback netplay drives the ticks: no copies. Even in the local world, a copy reads and poses its source player's
    // models every frame at FRAME_END, and after a rewind those are the restored ones: with slow time's trail on, both
    // sessions of 2026-12-13 crashed within minutes on freed collision / material blocks of Vergil's objects, and never
    // with the copies off. Offline unchanged.
    if (frame_hooks::ticks_driven()) return false;
    std::lock_guard<std::recursive_mutex> pool_guard(g_pool_lock);
    // the copies are only drawn: with the local world on they live in it, out of the rollback's heaps (a rewind would
    // free them under the pool), made and set up (their models' joints and materials) in its heap, moved on its line
    local_world::Scope local;
    const int line = local_world::enabled() ? local_world::kLine : 1;
    const int size = std::clamp(pool_size, 1, kPoolMax);
    Clone* pick = nullptr;
    for (int i = 0; i < size && !pick; ++i)
        if (g_pool[i] && !g_pool[i]->active) pick = g_pool[i];
    for (int i = 0; i < size && !pick; ++i)
        if (!g_pool[i]) {
            pick = g_pool[i] = Clone::spawn(line, i);
            ++g_made;
        }
    if (!pick) {                          // all out: the oldest goes
        for (int i = 0; i < size; ++i)
            if (g_pool[i] && (!pick || g_pool[i]->age > pick->age)) pick = g_pool[i];
        if (!pick) return false;
        ++g_reused_busy;
    }
    const int idx = player_info::index_of(pl);
    static const float still[3] = {};
    if (hitch_log()) spdlog::info("f{} copy {} {}", g_frame_no, pick->pool_index, warm ? "warms up" : "left");
    pick->tinted = tint != nullptr;
    pick->shaped = tint && tint->shaped;
    if (tint) {
        for (int i = 0; i < 3; ++i) pick->tint[i] = tint->rgb[i];
        pick->tint_alpha = tint->alpha;
        for (int i = 0; i < 4; ++i) pick->shape[i] = tint->shape[i];
    }
    pick->activate(pl, (idx >= 0 && idx < kPlayers && g_trails[idx].player == pl) ? g_trails[idx].vel : still);
    if (warm) {
        pick->warming = 4;
        pick->age = 2.0f;           // (drawn: copies wait 2 frames)
        pick->apply(0.0f);
        return true;
    }
    ++g_spawns;
    return true;
}
} // namespace

} // namespace after_image

// ---- The mod ---------------------------------------------------------------------------------------------------------------
using namespace after_image;

std::optional<std::string> AfterImage::on_initialize() {
    input_commands::add_tick(&after_image::tick);
    if (!input_commands::hook_installed) {
        if (!install_hook_absolute(0x7A83B5, hook_cmd, &input_commands::detour, &input_commands::jmp_ret, 8)) {
            spdlog::error("AfterImage: failed to hook uPlayer::main after executeCommandCheck (0x7A83B5)");
            return "Failed to init AfterImage (command hook)";
        }
        input_commands::hook_installed = true;
    }
    return Mod::on_initialize();
}

void AfterImage::on_frame(fmilliseconds& dt) {
    ++g_frame_no;
    if (hitch_log()) {   // test: frames over 25 ms, with the copies' ages
        static LARGE_INTEGER last{}, freq{};
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        const double ms = last.QuadPart ? (now.QuadPart - last.QuadPart) * 1000.0 / freq.QuadPart : 0.0;
        last = now;
        if (ms > 25.0) {
            std::string ages;
            for (int i = 0; i < kPoolMax; ++i)
                if (g_pool[i] && g_pool[i]->active) ages += fmt::format("{:.0f} ", g_pool[i]->age);
            spdlog::info("f{} hitch {:.1f} ms, copies' ages: {}(hold {:.0f}, fade {:.0f}), spawns {} made {} rebuilds {}", g_frame_no, ms, ages,
                         hold_frames, fade_frames, g_spawns, g_made, g_rebuilds);
        }
        static uint32_t frames = 0, logged = 0;
        if (++frames % 60 == 0 && g_spawns != logged) {
            logged = g_spawns;
            spdlog::info("copies: spawns {} made {} rebuilds {}", g_spawns, g_made, g_rebuilds);
        }
    }
    update_textures();
    if (rim_glow::base_ready())    // each copy's glow colour: rim_color, or with the colour cycle its hue
        for (int i = 0; i < kPoolMax; ++i) {
            float rgb[3] = { rim_color[0], rim_color[1], rim_color[2] };
            if (g_pool[i] && g_pool[i]->tinted) for (int c = 0; c < 3; ++c) rgb[c] = g_pool[i]->tint[c];
            else if (cycle && g_pool[i]) hue_rgb(g_pool[i]->hue, rgb);
            g_cubes[i].update(rgb);
        }
    post_fx::streak::set(trail && streak, streak_opacity, streak_length, rim_color, cycle, g_hue);
    if (trail && smear) motion_blur::warm_up();   // the smear's filter ready before the first dash (its first draw hitched)
}

void AfterImage::on_gui_frame(int display) {
    if (display != DISPLAY_SYSTEM_A) return;
    ImGui::PushID("AfterImage");
    ImGui::Checkbox(_("After image trail"), &trail);
    ImGui::SameLine();
    help_marker(_("Leave glowing copies of your pose behind. When: the checks below; any one that is on and met leaves "
                  "copies."));
    ImGui::SameLine();
    if (ImGui::Button(_("Spawn one"))) request_spawn();
    ImGui::SameLine();
    help_marker(_("Leave one copy of your pose where you stand now."));

    ImGui::Indent();
    ImGui::Checkbox(_("Inertia"), &gate_inertia);
    ImGui::SameLine();
    help_marker(_("Leave copies while the game's move speed (inertia: runs, dashes, momentum carried into the air) is "
                  "above Inertia above. Moves that carry you with their animation don't count, nor does being knocked "
                  "away by a hit."));
    ImGui::SliderFloat(_("Inertia above"), &trail_speed, 0.0f, 30.0f, "%.1f");
    ImGui::SameLine();
    help_marker(_("The move speed the trail needs (cm per frame)."));
    ImGui::Checkbox(_("Speed"), &gate_velocity);
    ImGui::SameLine();
    help_marker(_("Leave copies while you actually move faster than Speed above, in any direction and for any reason: "
                  "animations that carry you, falls, launches, teleports; not while you reel from a hit."));
    ImGui::SliderFloat(_("Speed above"), &velocity_speed, 0.0f, 60.0f, "%.1f");
    ImGui::SameLine();
    help_marker(_("How far you have to move in one frame for the trail (cm per frame; walking is about 5, a run about 10)."));
    ImGui::Checkbox(_("Dodges"), &gate_dodge);
    ImGui::SameLine();
    help_marker(_("Leave copies at the start of evasive moves: the ones the game watches for a last-moment dodge (side and "
                  "back rolls, enemy steps, Trickster dashes and air tricks, Gilgamesh rolls, Nero's evade...), for their "
                  "first 20 frames at most. Moves added by mods don't count unless they start the game's dodge check."));
    ImGui::SameLine();
    ImGui::Checkbox(_("Jumps too"), &dodge_jumps);
    ImGui::SameLine();
    help_marker(_("Count plain jumps as dodges (the game checks them for last-moment dodges as well)."));
    ImGui::Checkbox(_("Mod moves"), &gate_mods);
    ImGui::SameLine();
    help_marker(_("Leave copies while a move added by another mod asks for them (the Gunslinger moves with After images on, "
                  "set per move in the Gunslinger settings)."));
    ImGui::Text(_("Now: inertia %.1f, speed %.1f, %s%s"), g_inertia, g_speed, g_dodging ? _("dodging") : _("not dodging"),
                g_requested ? _(", a mod move asks") : "");
    ImGui::SliderFloat(_("Trail interval"), &trail_interval, 1.0f, 30.0f, "%.0f");
    ImGui::SameLine();
    help_marker(_("Frames between two copies of the trail."));
    ImGui::SliderFloat(_("Hold"), &hold_frames, 0.0f, 120.0f, "%.0f");
    ImGui::SameLine();
    help_marker(_("Frames a copy stays at full strength before it fades."));
    ImGui::SliderFloat(_("Fade"), &fade_frames, 0.0f, 120.0f, "%.0f");
    ImGui::SameLine();
    help_marker(_("Frames a copy takes to fade out."));
    ImGui::SliderInt(_("Copies"), &pool_size, 1, kPoolMax);
    ImGui::SameLine();
    help_marker(_("How many copies are kept for reuse. When all are out, the oldest is taken for the next one."));

    ImGui::Checkbox(_("Glowing edges"), &glow);
    ImGui::SameLine();
    help_marker(_("The copy's edges glow and its inside stays see-through. Off: a plain see-through copy."));
    ImGui::ColorEdit3(_("Glow colour"), rim_color, ImGuiColorEditFlags_NoInputs);
    ImGui::SameLine();
    help_marker(_("The colour of the glowing edges."));
    ImGui::SliderFloat(_("Glow brightness"), &rim_power, 0.0f, 4.0f, "%.2f");
    ImGui::SameLine();
    help_marker(_("How bright the edges glow. 1 = the glow colour itself at the outline."));
    ImGui::SliderFloat(_("Glow width"), &rim_reach, 0.02f, 1.0f, "%.2f");
    ImGui::SameLine();
    help_marker(_("How far the glow reaches in from the outline: higher fills more of the copy, 1 reaches the parts "
                  "facing the camera."));
    ImGui::SliderFloat(_("Strength"), &opacity, 0.0f, 1.0f, "%.2f");
    ImGui::SameLine();
    help_marker(_("How strong a copy is before it fades (its opacity)."));
    ImGui::Checkbox(_("Keep surface detail"), &keep_mask);
    ImGui::SameLine();
    help_marker(_("The glow follows the model's shine map, so it shows the clothes' and skin's detail instead of an even "
                  "colour."));
    ImGui::Checkbox(_("Smear"), &smear);
    ImGui::SameLine();
    help_marker(_("Each copy streaks along the way the player was moving when it was left, fading with it (the game's own "
                  "object motion blur, kept running while copies are out)."));
    ImGui::Checkbox(_("Streak"), &streak);
    ImGui::SameLine();
    help_marker(_("A solid glowing streak of the player, in the glow colour, left behind every frame the trail's gates are "
                  "open, fading. Worked out on screen from the frame's depth (needs the object IDs, on by default)."));
    if (streak) {
        ImGui::Indent();
        ImGui::SliderFloat(_("Streak opacity"), &streak_opacity, 0.0f, 1.0f, "%.2f");
        ImGui::SameLine();
        help_marker(_("How much the streak covers what is behind it where it starts (it fades from there)."));
        ImGui::SliderFloat(_("Streak length"), &streak_length, 2.0f, 40.0f, "%.0f frames");
        ImGui::SameLine();
        help_marker(_("Frames the streak takes to fade."));
        ImGui::Unindent();
    }
    ImGui::Checkbox(_("Colour cycle"), &cycle);
    ImGui::SameLine();
    help_marker(_("Sandevistan colours: the glow runs round the colour wheel over time, so each copy, and each part of the "
                  "streak, keeps the colour of the moment it was left (instead of the glow colour)."));
    if (cycle) {
        ImGui::Indent();
        ImGui::SliderFloat(_("Cycle speed"), &cycle_speed, 0.1f, 4.0f, "%.1f turns / s");
        ImGui::Unindent();
    }
    ImGui::Checkbox(_("Draw through walls"), &through_walls);
    ImGui::SameLine();
    help_marker(_("Copies are drawn over whatever stands in front of them."));

    if (ImGui::TreeNode(_("Copy models"))) {
        ImGui::Checkbox(_("Use these models"), &use_model_paths);
        ImGui::SameLine();
        help_marker(_("Copies use these models instead of the character's own, when they load (game paths without .mod; "
                      "empty = the character's own part)."));
        static const char* parts[4] = { "Body", "Head", "Hair", "Coat" };
        static const char* chars[2] = { "Dante", "Nero" };
        for (int c = 0; c < 2; ++c) {
            ImGui::TextUnformatted(chars[c]);
            for (int p = 0; p < 4; ++p) {
                ImGui::PushID(c * 4 + p);
                ImGui::InputText(parts[p], model_paths[c][p], sizeof model_paths[c][p]);
                ImGui::PopID();
            }
        }
        if (ImGui::Button(_("Reload models"))) g_reload = true;
        ImGui::SameLine();
        help_marker(_("Load the models again (after changing the files on disk)."));
        ImGui::TreePop();
    }
    ImGui::Text("copies %u made, %d out | %u spawned, %u taken while out | %u model set-ups | %d attachment(s) on the last "
                "| glow textures %s", g_made, g_active, g_spawns, g_reused_busy, g_rebuilds, g_attachments_copied,
                textures_ready() ? "ready" : "not yet");
    ImGui::Unindent();
    ImGui::PopID();
}

void AfterImage::on_config_load(const utility::Config& cfg) {
    trail          = cfg.get<bool>("after_image_trail").value_or(trail);
    smear          = cfg.get<bool>("after_image_smear").value_or(smear);
    streak         = cfg.get<bool>("after_image_streak").value_or(streak);
    cycle          = cfg.get<bool>("after_image_cycle").value_or(cycle);
    cycle_speed    = std::clamp(cfg.get<float>("after_image_cycle_speed").value_or(cycle_speed), 0.1f, 4.0f);
    streak_opacity = std::clamp(cfg.get<float>("after_image_streak_opacity").value_or(streak_opacity), 0.0f, 1.0f);
    streak_length  = cfg.get<float>("after_image_streak_length").value_or(streak_length);
    gate_inertia   = cfg.get<bool>("after_image_gate_inertia").value_or(gate_inertia);
    trail_speed    = cfg.get<float>("after_image_trail_speed").value_or(trail_speed);
    gate_velocity  = cfg.get<bool>("after_image_gate_speed").value_or(gate_velocity);
    velocity_speed = cfg.get<float>("after_image_speed_above").value_or(velocity_speed);
    gate_dodge     = cfg.get<bool>("after_image_gate_dodge").value_or(gate_dodge);
    dodge_jumps    = cfg.get<bool>("after_image_dodge_jumps").value_or(dodge_jumps);
    gate_mods      = cfg.get<bool>("after_image_gate_mods").value_or(gate_mods);
    trail_interval = cfg.get<float>("after_image_trail_interval").value_or(trail_interval);
    hold_frames    = cfg.get<float>("after_image_hold").value_or(hold_frames);
    fade_frames    = cfg.get<float>("after_image_fade").value_or(fade_frames);
    pool_size      = std::clamp(cfg.get<int>("after_image_copies").value_or(pool_size), 1, kPoolMax);
    glow           = cfg.get<bool>("after_image_glow").value_or(glow);
    rim_color[0]   = cfg.get<float>("after_image_glow_r").value_or(rim_color[0]);
    rim_color[1]   = cfg.get<float>("after_image_glow_g").value_or(rim_color[1]);
    rim_color[2]   = cfg.get<float>("after_image_glow_b").value_or(rim_color[2]);
    rim_power      = cfg.get<float>("after_image_glow_brightness").value_or(rim_power);
    rim_reach      = cfg.get<float>("after_image_glow_reach").value_or(rim_reach);
    opacity        = cfg.get<float>("after_image_strength").value_or(opacity);
    keep_mask      = cfg.get<bool>("after_image_keep_detail").value_or(keep_mask);
    through_walls  = cfg.get<bool>("after_image_through_walls").value_or(through_walls);
    use_model_paths = cfg.get<bool>("after_image_use_models").value_or(use_model_paths);
    static const char* chars[2] = { "dante", "nero" };
    for (int c = 0; c < 2; ++c)
        for (int p = 0; p < 4; ++p)
            if (auto v = cfg.get("after_image_model_" + std::string(chars[c]) + "_" + std::to_string(p))) strcpy_s(model_paths[c][p], v->c_str());
}

void AfterImage::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("after_image_trail", trail);
    cfg.set<bool>("after_image_smear", smear);
    cfg.set<bool>("after_image_streak", streak);
    cfg.set<bool>("after_image_cycle", cycle);
    cfg.set<float>("after_image_cycle_speed", cycle_speed);
    cfg.set<float>("after_image_streak_opacity", streak_opacity);
    cfg.set<float>("after_image_streak_length", streak_length);
    cfg.set<bool>("after_image_gate_inertia", gate_inertia);
    cfg.set<float>("after_image_trail_speed", trail_speed);
    cfg.set<bool>("after_image_gate_speed", gate_velocity);
    cfg.set<float>("after_image_speed_above", velocity_speed);
    cfg.set<bool>("after_image_gate_dodge", gate_dodge);
    cfg.set<bool>("after_image_dodge_jumps", dodge_jumps);
    cfg.set<bool>("after_image_gate_mods", gate_mods);
    cfg.set<float>("after_image_trail_interval", trail_interval);
    cfg.set<float>("after_image_hold", hold_frames);
    cfg.set<float>("after_image_fade", fade_frames);
    cfg.set<int>("after_image_copies", pool_size);
    cfg.set<bool>("after_image_glow", glow);
    cfg.set<float>("after_image_glow_r", rim_color[0]);
    cfg.set<float>("after_image_glow_g", rim_color[1]);
    cfg.set<float>("after_image_glow_b", rim_color[2]);
    cfg.set<float>("after_image_glow_brightness", rim_power);
    cfg.set<float>("after_image_glow_reach", rim_reach);
    cfg.set<float>("after_image_strength", opacity);
    cfg.set<bool>("after_image_keep_detail", keep_mask);
    cfg.set<bool>("after_image_through_walls", through_walls);
    cfg.set<bool>("after_image_use_models", use_model_paths);
    static const char* chars[2] = { "dante", "nero" };
    for (int c = 0; c < 2; ++c)
        for (int p = 0; p < 4; ++p)
            cfg.set("after_image_model_" + std::string(chars[c]) + "_" + std::to_string(p), std::string(model_paths[c][p]));
}
