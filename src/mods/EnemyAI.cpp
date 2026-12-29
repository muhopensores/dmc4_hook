#include "EnemyAI.hpp"
#include "EnemyAIThinkTrace.hpp"
#include "../sdk/Custom.hpp"
#include "../sdk/Devil4.hpp"
#include "../sdk/MtDTI.hpp"
#include "../sdk/sUnit.hpp"
#include "../sdk/RimGlow.hpp"
#include "../sdk/uDamage.hpp"
#include "EnemyTracker.hpp"
#include <algorithm>
#include <intrin.h>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include "../sdk/Rollback.hpp"
#include "../sdk/EnemyWay.hpp"
#include "../sdk/FrameHooks.hpp"
#include "../sdk/Players.hpp"
#include "../sdk/TestSwitch.hpp"
#include "../sdk/HostRules.hpp"

namespace provoke {

bool  mod_enabled         = false;
float radius              = 1500.0f;
float duration            = 30.0f;
float speed               = 1.5f;
float think_speed         = 2.0f;
float dt_rate             = 2.0f;
bool  dt_any_difficulty   = false;
float think_rate          = 1.5f;
float cancel_chance       = 0.0f;
bool  counted_only        = false;
bool  ignore_attack_limit = true;
bool  targeted            = true;
bool  targeted_and_radius = false;
bool  aura                = true;
bool  aura_dt_only        = false;
float aura_color[3]       = { 1.0f, 0.25f, 0.1f };
float aura_brightness     = 1.0f;
float aura_reach          = 0.3f;
float aura_scale          = 1.03f;
bool  orb_flash           = true;
float orb_flash_every     = 1.0f;

namespace {

template <class T> inline T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

// ---- Game addresses ------------------------------------------------------------------------------------------------
constexpr uintptr_t kTauntCall      = 0x803E67;   // uPlayer::checkProvoke: call uPlayer::setProvoke; mov al, 1
constexpr uintptr_t kSetProvoke     = 0x7AE9F0;   // esi = the player
constexpr uintptr_t kDeltaWrite     = 0x8DC314;   // sUnit::move: movss [esi+10h], xmm0 (esi = the unit)
constexpr uintptr_t kNextThinkTimer = 0x45BEA0;   // cThinkMgr::NextThinkTimer: ecx = the manager, xmm2 = the rate
constexpr uintptr_t kPermitFree     = 0x48ADA0;   // sEnemyCtrl: is a permit free (eax = sEnemyCtrl, esi = the list; al)
constexpr uintptr_t kPermitRequest  = 0x48AE10;   // sEnemyCtrl: request one (eax, edi = the list; stack time, enemy; retn 8; al)
constexpr uintptr_t kThinkFirstOp   = 0xC0ECF4;   // its first instruction: movss xmm1, [0C0ECF4h]
constexpr uintptr_t kEnemyDti       = 0xE596C8;   // uEnemy::DTI
constexpr uintptr_t kMediator       = 0xE558B8;   // sMediator::mpInstance
constexpr uintptr_t kArea           = 0xE552C8;   // sArea::mpInstance

// uPlayer
constexpr uintptr_t kPos          = 0x30;     // uCoord::mPos
constexpr uintptr_t kTauntCounts  = 0x1F38;   // set by setProvoke: an enemy is near and the style guard allows it
constexpr uintptr_t kLockOn       = 0x3078;   // mLockOn: locked
constexpr uintptr_t kLockTarget   = 0x3080;   // mLockOn.pTarget (cLockOnTarget: +0x08 mpModel)
// uEnemy
constexpr uintptr_t kDtTimer      = 0x1488;   // mDevilTriggerTimer
constexpr uintptr_t kDtOk         = 0x148C;   // mDevilTriggerOK
constexpr uintptr_t kDtTimerOn    = 0x148D;   // mDevilTriggerTimerEnable
constexpr uintptr_t kDtOn         = 0x148E;   // mDevilTrigger
constexpr uintptr_t kDtSign       = 0x148F;   // mDevilTriggerSign
constexpr uintptr_t kSetDtSign    = 0x13C;    // vtable: setDevilTriggerSign
constexpr uintptr_t kEnemyId      = 0x1410;   // ENEMY_ID (EnemyTracker::get_enemy_specific_damage_offset finds its uDamage)
constexpr float     kDtSignAt     = 900.0f;
// sMediator
constexpr uintptr_t kDifficulty   = 0x140;    // 3 = Dante Must Die
constexpr uintptr_t kMission      = 0xE0;     // 50 = Bloody Palace
constexpr uintptr_t kSecret       = 0x126;    // a secret mission
constexpr uintptr_t kAreaBp       = 0x3830;   // sArea: Bloody Palace state (+0x74 floor)
// uEnemy::move's DT code, which other mods patch (read live, so Provoke follows them):
//   0x73099A cmp dword ptr [mediator+140h], 3 / 0x7309A1 jz: the difficulty gate. DifficultySelect rewrites the
//   immediate and the jump (0x7309A0: 03 74 / 05 75), LdkWithDmd makes it jge (0x7309A1: 7D, LDK counts too),
//   EnemyDT's unused "any difficulty" patch a jmp (EB).
//   0x7309DD jz (skip the count while the timer is off): EnemyDT's "Enemies Don't DT" makes it jnz (75), so it never counts.
constexpr uintptr_t kDtGateImm    = 0x7309A0;
constexpr uintptr_t kDtGateJump   = 0x7309A1;
constexpr uintptr_t kDtCountJump  = 0x7309DD;

// Cancels (see the header)
constexpr uintptr_t kCollMgrVtable = 0xBC78E0;   // uCollisionMgr's vtable (uCollisionMgr::uCollisionMgr 0x50B080)
constexpr uintptr_t kMgrReport     = 0xD8;       // uCollisionMgr::mpReportActor
constexpr uintptr_t kMgrLand       = 0x1C;       // uCollisionMgr::mLand
constexpr uintptr_t kMgrMotType    = 0x298;      // uCollisionMgr::mMotType (the motion layer its events come from)
constexpr uintptr_t kMgrGroups     = 0x358;      // uCollisionMgr::mppCollisionGroup[32]
constexpr uintptr_t kGroupAttr     = 0x08;       // cCollisionGroup::mAttr (1 attack, 2 damage, 4 push, 8 grab)
constexpr uintptr_t kMotions       = 0x330;      // uModel::MotionArray (0xE0 each)
constexpr uintptr_t kMotionSize    = 0xE0;
constexpr uintptr_t kMotNo         = 0x04;       // u16, 0xFFFF = none
constexpr uintptr_t kMotAttrHi     = 0x0A;       // u16: 4 = no loop (clamps and ends), 0x10 = stopped
constexpr uintptr_t kMotFrame      = 0x18;
constexpr uintptr_t kMotFrameMax   = 0x1C;
constexpr uintptr_t kMotEventFrame = 0x2C;       // where updateFrame's event window starts next tick
constexpr uintptr_t kMotSeqInfo    = 0xC0;       // mpSeqInfo[0]: +0x40 run count, +0x44 runs (u32 value, u32 frames)
constexpr uintptr_t kMotSequence   = 0xC8;       // mSequence[0]: the event bits on now
constexpr float     kMinCut        = 2.0f;       // frames worth cutting
constexpr uintptr_t kMgrDamage     = 0x19;       // uCollisionMgr::mDamage (hit in the last collision pass)
constexpr float     kAttackWindow  = 240.0f;     // frames after its last hit an attack may still be cut
constexpr int       kMaxCuts       = 2;          // motions cut per won roll: the hit's own and a recovery of its own
constexpr int       kRestoreTicks  = 2;          // ticks the root motion of a cut is taken back over
constexpr uintptr_t kQuat          = 0x40;       // uCoord::mQuat

constexpr int kAuraLine = 1;                  // the unit line the auras run on (AfterImage's copies' line)

// The red orb pickup flash (uOrb00, sub_79ACE0 0x79CCC2: setEffectConst(0, 3, player, 0x20, -1, 0x14, player)).
constexpr int      kOrbList   = 0;               // the effect list
constexpr int      kOrbFile   = 3;               // effect\efl\com\ec032_90v0
constexpr uint32_t kOrbGroup  = 0x20;            // its pickup records (on joint 2)
constexpr int      kOrbLine   = 0x14;
constexpr float    kOrbGap    = 30.0f;           // frames: the game's own gap between two pickups' flashes

// ---- Provoked enemies ----------------------------------------------------------------------------------------------
// Written on the game thread only (the taunt and the unit delta). An entry is the unit at its address until a unit starts
// there (unit_rate sees its init): the game makes units where dead ones were, and each machine lays its heaps out its own
// way, so under netplay only some machines would reuse an address. A full list takes the entry of an enemy that's gone
// (no longer on a move line).
struct Entry {
    uintptr_t enemy = 0;
    uintptr_t by = 0;        // the player who provoked it
    uintptr_t size = 0;      // its DTI size (which cThinkMgr is its own)
    float left = 0.0f;       // frames, unscaled
    uintptr_t coll = 0;      // its main uCollisionMgr (cancels: mLand, mMotType, mDamage), found once
    uintptr_t colls[4] = {}; // every uCollisionMgr it owns (their groups are its attacks)
    int ncolls = 0;
    bool coll_searched = false;
    bool had_attack = false;        // its attack groups were on, and it hasn't chosen its next move since
    bool rolled = false;            // the roll for this attack is done
    bool cutting = false;           // the roll succeeded: cut its motions (cuts_left) until it chooses its next move
    int cuts_left = 0;
    int block = 0;                  // why its attack hasn't been rolled for yet (CancelStats::Why)
    int restore = 0;                // ticks left putting it back where the cut found it
    float keep_pos[3] = {};
    float keep_quat[4] = {};
    bool decided = false;           // cThinkMgr::GetActionNo ran for it (its next move is being chosen)
    uint32_t attack_slots = 0;      // the event slots its attack groups came from
    uint32_t body_slots = 0;        // slots seen with attack groups during a looping motion: always-on body hits, not attacks
    float since = 0.0f;             // frames since its attack groups were last on
    float flash_in = 0.0f;          // frames to its next orb flash
    float since_flash = kOrbGap;    // frames since its last one
};
constexpr int kMaxEntries = 64;
Entry g_list[kMaxEntries];
bool g_any = false;                  // any entry live (the hooks' fast way out)
// No attacks (cfg enemy_no_attacks, no checkbox: the practice mode plugin holds it through api->mods for its Don't
// Attack): every permit check answers no, so enemies that ask for a turn never attack (the ones that don't ask, some
// bosses, still do). Both permit sites are this mod's hooks; enemies without a group (EnemySpawn's) skip them: they get
// patches in uEnemy::getAttackPermission (its 50 % roll) and in the Scarecrows' "is one free" 0x72FC50 (mov al, 1).
bool g_no_attacks = false;
std::unique_ptr<Patch> g_no_attack_patch, g_no_attack_patch2;
constexpr uintptr_t kGetAttackPermission = 0x72FBD0;   // uEnemy::getAttackPermission (eax = the enemy; retn 8)
constexpr uintptr_t kNoGroupFree = 0x72FC6A;           // sub_72FC50 (uEm000Base::checkChase's permit check), no group: mov al, 1
uint32_t g_taunts = 0, g_provoked = 0, g_auras_made = 0, g_permits = 0, g_flashes = 0;   // readout
struct CancelStats {
    enum Why { NONE, LOOPING, SHORT_LEFT, AIR, HITS_AHEAD, COUNT };
    uint32_t attacks, rolls, wins, cuts;
    uint32_t not_rolled[COUNT];   // attacks that ended before a roll, by what held them back last
    uint32_t hit, decided, idle, timeout, no_mgr, mgrs, extra_mgrs, body_slots;
} g_cs{};
uintptr_t g_unit = 0;                // the unit sUnit::move is running (written by the delta hook)

uintptr_t dti_of(uintptr_t unit) {
    return (uintptr_t)((MtDTI*(__fastcall*)(uintptr_t, int))(at<uintptr_t>(at<uintptr_t>(unit, 0), 0x10)))(unit, 0);
}

bool is_enemy(uintptr_t unit) {
    if (!unit || !at<uintptr_t>(unit, 0)) return false;
    const uint32_t state = at<uint32_t>(unit, 0x04) & 7;
    if (state != 1 && state != 2) return false;
    for (const MtDTI* d = (const MtDTI*)dti_of(unit); d; d = d->mp_parent)
        if ((uintptr_t)d == kEnemyDti) return true;
    return false;
}

Entry* find(uintptr_t enemy) {
    for (Entry& e : g_list)
        if (e.enemy == enemy && e.left > 0.0f) return &e;
    return nullptr;
}

void update_any() {
    g_any = false;
    for (const Entry& e : g_list)
        if (e.enemy && e.left > 0.0f) { g_any = true; return; }
}

void forget(uintptr_t enemy) {
    for (Entry& e : g_list)
        if (e.enemy == enemy) e = Entry{};
    update_any();
}

// True while `unit` is linked in one of sUnit's move lines and not being deleted. Only pointers are compared until a
// match, so a freed unit is never read.
bool alive(uintptr_t unit) {
    sUnit* su = devil4_sdk::get_sUnit();
    if (!su || !unit) return false;
    for (int line = 0; line < 32; ++line) {
        int n = 0;
        for (const cUnit* u = (const cUnit*)su->mMoveLine[line].mTop; u && n < 8192; u = u->mp_next_unit, ++n)
            if ((uintptr_t)u == unit) return u->flags.bits.mBeFlag < BEFLAG_PRE_DELETE;
    }
    return false;
}

// diagnostics: a line for netplay's log (DMC4_SHAKE_LOG) about `enemy`, by its id and position (machines' addresses differ)
void pv_diag(const char* what, uintptr_t enemy, float value) {
#if defined(_DEBUG) || !defined(PUBLIC_BUILD)
    if (!rollback::diag_writer) return;
    char text[160];
    snprintf(text, sizeof text, "pv %s em%X at %.1f %.1f %.1f value %.3f", what, enemy ? at<int>(enemy, kEnemyId) : -1,
        enemy ? at<float>(enemy, kPos) : 0.0f, enemy ? at<float>(enemy, kPos + 4) : 0.0f, enemy ? at<float>(enemy, kPos + 8) : 0.0f,
        value);
    rollback::diag(text);
#else
    (void)what; (void)enemy; (void)value;
#endif
}

void provoke_one(uintptr_t enemy, uintptr_t by) {
    Entry* e = find(enemy);
    if (!e) {
        for (Entry& c : g_list) {
            if (!c.enemy || c.left <= 0.0f) { e = &c; break; }
        }
        for (Entry& c : g_list) {   // full: an entry whose enemy is gone (killed, the room left) makes room
            if (e) break;
            if (!alive(c.enemy)) e = &c;
        }
        if (!e) return;
        *e = Entry{};
        e->enemy = enemy;
        e->size = at<uintptr_t>(dti_of(enemy), 0x18);   // MtDTI::m_size
        ++g_provoked;
    }
    e->by = by;
    e->left = std::max(duration, 0.0f) * 60.0f;
    e->flash_in = 0.0f;
    g_any = true;
    pv_diag("on", enemy, e->left);
}

float dist2(uintptr_t a, uintptr_t b) {
    float d = 0.0f;
    for (int k = 0; k < 3; ++k) {
        const float v = at<float>(a, kPos + 4 * k) - at<float>(b, kPos + 4 * k);
        d += v * v;
    }
    return d;
}

void provoke_around(uintptr_t player);

// After setProvoke (the taunt has started).
void __stdcall on_taunt(uintptr_t player) {
    if (!mod_enabled || !player) return;
    if (counted_only && !at<uint8_t>(player, kTauntCounts)) return;
    provoke_around(player);
}

// The enemies a taunt by `player` provokes: its lock-on target (targeted), and those within the radius.
void provoke_around(uintptr_t player) {
    ++g_taunts;
    pv_diag("taunt speed", 0, speed);
    if (targeted && at<uint8_t>(player, kLockOn)) {
        const uintptr_t t = at<uintptr_t>(player, kLockTarget);
        const uintptr_t model = t ? at<uintptr_t>(t, 0x08) : 0;
        if (is_enemy(model)) {
            provoke_one(model, player);
            if (!targeted_and_radius) return;
        }
    }
    sUnit* su = devil4_sdk::get_sUnit();
    if (!su) return;
    const float r2 = radius * radius;
    for (int line = 0; line < 32; ++line) {
        int n = 0;
        for (cUnit* c = su->mMoveLine[line].mTop; c && n < 4096; c = c->mp_next_unit, ++n) {
            const uintptr_t u = (uintptr_t)c;
            if (is_enemy(u) && dist2(u, player) <= r2) provoke_one(u, player);
        }
    }
}

// Enemy DT is switched off (EnemyDT's "Enemies Don't DT"): leave the timer alone.
bool dt_disabled() {
    return at<uint8_t>(kDtCountJump, 0) == 0x75;
}

// The game's own count of the Devil Trigger timer runs for this enemy now (uEnemy::move 0x730990), with the gate as
// the difficulty mods left it.
bool game_counts_dt() {
    const uintptr_t med = at<uintptr_t>(kMediator, 0);
    if (!med || at<uint8_t>(med, kSecret)) return false;
    const int difficulty = at<int>(med, kDifficulty);
    const int imm = at<uint8_t>(kDtGateImm, 0);
    const uint8_t op = at<uint8_t>(kDtGateJump, 0);
    const bool gate = op == 0xEB || (op == 0x74 && difficulty == imm) || (op == 0x75 && difficulty != imm) ||
                      (op == 0x7D && difficulty >= imm);
    if (gate) return true;
    if (at<int>(med, kMission) != 50) return false;
    const uintptr_t area = at<uintptr_t>(kArea, 0);
    const uintptr_t bp = area ? at<uintptr_t>(area, kAreaBp) : 0;
    return bp && at<uint32_t>(bp, 0x74) > 0x50;
}

// Before the enemy's move, which takes `scaled` (its delta, sped up) off the timer when the game counts it.
void quicken_dt(uintptr_t e, float scaled) {
    if (dt_disabled() || at<uint8_t>(e, kDtOn) || !at<uint8_t>(e, kDtTimerOn)) return;
    float& timer = at<float>(e, kDtTimer);
    if (timer < 0.0f) return;
    if (game_counts_dt()) {
        if (dt_rate > 1.0f) timer = std::max(0.0f, timer - scaled * (dt_rate - 1.0f));   // 0: the game's next count sets OK
        return;
    }
    if (!dt_any_difficulty) return;
    timer -= scaled * std::max(dt_rate, 1.0f);
    if (timer <= 0.0f) {
        timer = 0.0f;
        at<uint8_t>(e, kDtOk) = 1;
    } else if (timer <= kDtSignAt && !at<uint8_t>(e, kDtSign)) {
        reinterpret_cast<void(__thiscall*)(uintptr_t)>(at<uintptr_t>(at<uintptr_t>(e, 0), kSetDtSign))(e);
    }
}

// ---- Cancels -------------------------------------------------------------------------------------------------------
// The enemy's own uCollisionMgrs: each class embeds one at its own offset (uEm000Base +0x1600, uEm010 +0x1970), some
// maybe more. The main one is the one driven by the enemy's motion (mpSrcModel +0xE0 == the enemy), else the first.
constexpr uintptr_t kMgrSrcModel = 0xE0;
void find_colls(Entry& e) {
    e.ncolls = 0;
    e.coll = 0;
    for (uintptr_t off = 0x400; off + kMgrGroups + 32 * 4 <= e.size && e.ncolls < 4; off += 4) {
        if (at<uintptr_t>(e.enemy, off) != kCollMgrVtable || at<uintptr_t>(e.enemy, off + kMgrReport) != e.enemy) continue;
        const uintptr_t m = e.enemy + off;
        e.colls[e.ncolls++] = m;
        if (!e.coll && at<uintptr_t>(m, kMgrSrcModel) == e.enemy) e.coll = m;
        off += 0x3EC;   // past this manager (0x3F0 bytes)
    }
    if (!e.coll && e.ncolls) e.coll = e.colls[0];
}

uint32_t g_rng = 0x9E3779B9u;
float roll100() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return (g_rng % 10000u) / 100.0f;
}

// One of the attack's event slots turns on again after `frame`: a hit still to come.
bool hits_ahead(uintptr_t mot, float frame, uint32_t slots) {
    const uintptr_t info = at<uintptr_t>(mot, kMotSeqInfo);
    if (!info) return false;
    const int n = at<int>(info, 0x40);
    const uintptr_t runs = at<uintptr_t>(info, 0x44);
    if (!runs || n <= 0 || n > 4096) return false;
    const uint32_t now = at<uint32_t>(mot, kMotSequence) & 0xFF;
    uint32_t later = 0, start = 0;
    for (int i = 0; i < n; ++i) {
        if ((float)start > frame) later |= at<uint32_t>(runs, 8 * i) & 0xFF;
        start += at<uint32_t>(runs, 8 * i + 4);
    }
    return (later & ~now & slots) != 0;
}

// Before a provoked enemy's move. Its attack runs from its attack groups switching on until its AI chooses the next move
// (GetActionNo, `decided`); after the last hit one roll decides, and a success puts the rest of that attack's motion on
// its last frame (and a recovery motion of its own after it, kMaxCuts), so the action ends now and its AI picks the
// next. A frame jump hands the enemy the skipped frames' root motion at once (it warped), so its position (x, z) and
// rotation are put back for kRestoreTicks ticks after a cut: the skipped travel and turn are dropped instead.
void cancel_tick(Entry& e, float raw) {
    const uintptr_t en = e.enemy;
    if (e.restore > 0) {
        --e.restore;
        at<float>(en, kPos + 0) = e.keep_pos[0];
        at<float>(en, kPos + 8) = e.keep_pos[2];
        for (int k = 0; k < 4; ++k) at<float>(en, kQuat + 4 * k) = e.keep_quat[k];
    }
    if (cancel_chance <= 0.0f) return;
    if (!e.coll_searched) {
        find_colls(e);
        e.coll_searched = true;
        if (!e.coll) ++g_cs.no_mgr;
        else {
            ++g_cs.mgrs;
            g_cs.extra_mgrs += e.ncolls - 1;
        }
    }
    if (!e.coll) return;
    const uint32_t layer = at<uint32_t>(e.coll, kMgrMotType);
    if (layer >= 4) return;
    const uintptr_t mot = en + kMotions + kMotionSize * layer;
    if (at<uint16_t>(mot, kMotNo) == 0xFFFF) return;
    const uint16_t attr = at<uint16_t>(mot, kMotAttrHi);
    const bool looping = !(attr & 4);
    // Attack / grab groups the motion's events switched on (mSeqNo = their slot) on the main manager. A slot seen on in
    // a looping motion (standing, walking) is a body hit that stays on, not an attack: ignored from then on.
    uint32_t slots = 0;
    for (int i = 0; i < 32; ++i) {
        const uintptr_t g = at<uintptr_t>(e.coll, kMgrGroups + 4 * i);
        if (!g || !(at<uint32_t>(g, kGroupAttr) & 9)) continue;
        const uint32_t seq = at<uint32_t>(g, 0x00);
        if (seq < 8) slots |= 1u << seq;
    }
    if (looping && (slots & ~e.body_slots)) {
        g_cs.body_slots += __popcnt(slots & ~e.body_slots);
        e.body_slots |= slots;
    }
    slots &= ~e.body_slots;
    if (slots) {
        const bool fresh = !e.had_attack || e.rolled || e.decided;   // a new attack, not the next hit of this one
        if (fresh) ++g_cs.attacks;
        if (fresh) e.attack_slots = 0;
        e.had_attack = true;
        e.decided = false;
        e.rolled = false;
        e.cutting = false;
        e.block = CancelStats::NONE;
        e.attack_slots |= slots;
        e.since = 0.0f;
        return;
    }
    if (!e.had_attack) return;
    e.since += raw;
    const bool hit = at<uint8_t>(e.coll, kMgrDamage) != 0;
    if (e.decided || hit || e.since > kAttackWindow) {   // its next move is chosen, it was hit, or it took too long
        if (!e.rolled) {
            ++g_cs.not_rolled[e.block];
            if (hit) ++g_cs.hit;
            else if (e.decided) ++g_cs.decided;
            else ++g_cs.timeout;
        }
        e.had_attack = e.cutting = e.decided = false;
        return;
    }
    if (looping) {   // a looping motion after the last hit: it's back to standing or walking, the attack is over
        if (!e.rolled) {
            ++g_cs.not_rolled[CancelStats::LOOPING];
            ++g_cs.idle;
        }
        e.had_attack = e.cutting = e.decided = false;
        return;
    }
    if (e.rolled && (!e.cutting || e.cuts_left <= 0)) return;
    const float frame = at<float>(mot, kMotFrame);
    const float last = at<float>(mot, kMotFrameMax) - 1.0f;
    if (attr & 0x10) { e.block = CancelStats::LOOPING; return; }
    if (frame + kMinCut > last) { e.block = CancelStats::SHORT_LEFT; return; }
    if (!at<uint8_t>(e.coll, kMgrLand)) { e.block = CancelStats::AIR; return; }
    if (hits_ahead(mot, frame, e.attack_slots)) { e.block = CancelStats::HITS_AHEAD; return; }
    if (!e.rolled) {
        e.rolled = true;
        ++g_cs.rolls;
        e.cutting = roll100() < cancel_chance;
        if (!e.cutting) return;
        e.cuts_left = kMaxCuts;
        ++g_cs.wins;
    }
    --e.cuts_left;
    for (int k = 0; k < 3; ++k) e.keep_pos[k] = at<float>(en, kPos + 4 * k);
    for (int k = 0; k < 4; ++k) e.keep_quat[k] = at<float>(en, kQuat + 4 * k);
    e.restore = kRestoreTicks;
    at<float>(mot, kMotFrame) = last;
    at<float>(mot, kMotEventFrame) = last;
    ++g_cs.cuts;
}

// cThinkMgr::GetActionNo ran for `mgr`: if it is a provoked enemy's, that enemy is choosing its next move.
void note_think(uintptr_t mgr) {
    for (Entry& e : g_list)
        if (e.enemy && e.left > 0.0f && mgr >= e.enemy && mgr < e.enemy + e.size) { e.decided = true; return; }
}

void ensure_aura(uintptr_t enemy);
void release_aura(uintptr_t enemy);

// A provoked enemy glows: always, or only in Devil Trigger.
bool aura_wanted(uintptr_t enemy) {
    return aura && (!aura_dt_only || at<uint8_t>(enemy, kDtOn));
}

// Its uDamage says it is dead (an enemy class EnemyTracker doesn't know: never).
bool dead(const Entry& e) {
    const int off = EnemyTracker::get_enemy_specific_damage_offset(at<int>(e.enemy, kEnemyId));
    if (off <= 0 || off + sizeof(uDamage_Old) > e.size) return false;
    const uDamage_Old* d = reinterpret_cast<const uDamage_Old*>(e.enemy + off);
    return d->isDead || d->HP <= 0.0f;
}

// The red orb pickup flash: when a taunt provokes the enemy, then every orb_flash_every seconds, kOrbGap apart.
void orb_flash_tick(Entry& e, float raw) {
    e.since_flash += raw;
    e.flash_in -= raw;
    if (!orb_flash || e.flash_in > 0.0f) return;
    if (e.since_flash < kOrbGap) {
        e.flash_in = kOrbGap - e.since_flash;
        return;
    }
    e.flash_in = orb_flash_every > 0.0f ? std::max(orb_flash_every * 60.0f, kOrbGap) : 1e30f;
    if (dead(e)) return;
    pv_diag("flash", e.enemy, e.left);
    if (devil4_sdk::effect_const(kOrbList, kOrbFile, (void*)e.enemy, kOrbGroup, 0xFFFFFFFFu, kOrbLine, (void*)e.enemy))
        ++g_flashes;
    e.since_flash = 0.0f;
}

// sUnit::move, every unit, before its move: the factor its delta is multiplied by.
float __stdcall unit_rate(uintptr_t unit, float raw) {
    if ((at<uint32_t>(unit, 0x04) & 7) == 1) {   // a unit starting (its init): what the list kept for this address goes
        release_aura(unit);
        forget(unit);
        return 1.0f;
    }
    Entry* e = find(unit);
    if (!e) return 1.0f;
    e->left -= raw;
    if (!mod_enabled || e->left <= 0.0f) {
        pv_diag("off", unit, e->left);
        release_aura(unit);
        *e = Entry{};
        update_any();
        return 1.0f;
    }
    const float s = std::clamp(speed, 0.1f, 4.0f);
    quicken_dt(unit, raw * s);
    cancel_tick(*e, raw);
    orb_flash_tick(*e, raw);
    if (aura_wanted(unit)) ensure_aura(unit);
    return s;
}

// cThinkMgr::NextThinkTimer: the factor its rate is multiplied by. The rate is the enemy's delta, already sped up by
// unit_rate, so the animation speed comes out again and the think speed goes in.
float __stdcall think_scale(uintptr_t mgr) {
    for (const Entry& e : g_list) {
        if (!e.enemy || e.left <= 0.0f || mgr < e.enemy || mgr >= e.enemy + e.size) continue;
        if (!mod_enabled) return 1.0f;
        float f = std::clamp(think_speed, 0.1f, 4.0f) / std::clamp(speed, 0.1f, 4.0f);
        if (at<uint8_t>(e.enemy, kDtOn)) f *= std::clamp(think_rate, 0.1f, 10.0f);
        return f;
    }
    return 1.0f;
}

// The attack-permit hooks: `enemy` (else the unit moving now) is provoked and may attack without a free permit.
bool __stdcall permit_override(uintptr_t enemy) {
    if (!mod_enabled || !ignore_attack_limit) return false;
    const uintptr_t u = enemy ? enemy : g_unit;
    if (!u || !find(u)) return false;
    ++g_permits;
    pv_diag(enemy ? "permit" : "permit free", u, 0.0f);
    return true;
}

// ---- Aura ----------------------------------------------------------------------------------------------------------
rim_glow::Cube g_cube;
bool glow_ready() { return rim_glow::base_ready() && g_cube.ready(); }

// diagnostics: a line for netplay's log (DMC4_SHAKE_LOG) about aura `index`
void aura_diag(const char* what, int index, uintptr_t enemy, uint32_t value) {
#if defined(_DEBUG) || !defined(PUBLIC_BUILD)
    if (!rollback::diag_writer) return;
    char text[160];
    snprintf(text, sizeof text, "pv aura%d %s em%X value %u", index, what, enemy ? at<int>(enemy, kEnemyId) : -1, value);
    rollback::diag(text);
#else
    (void)what; (void)index; (void)enemy; (void)value;
#endif
}

struct Aura;
constexpr int kAuraMax = 16;
constexpr uint32_t kAuraMaterials = 64;   // the most materials of an enemy model the glow dresses (the DX9 files: 19)
Aura* g_auras[kAuraMax] = {};

// A copy of one provoked enemy's model in DT, posed from its joints at every draw. Rollback netplay: an aura is a unit in
// the game's heap, and every machine must make, assign and free it on the same ticks, so that comes from the game's state
// alone (the enemy provoked and alive); the render thread's glow textures decide only whether its materials are dressed
// and whether it draws. All its state is in the unit (no memory of ours), and g_auras goes with the frames.
struct Aura : CustomUnit<Aura> {
    int index = 0;
    uintptr_t enemy = 0;        // whose model it copies, 0 = free
    uintptr_t built = 0;        // the rModel it was set up with
    bool dressed = false;       // its materials wear the glow
    uint32_t saved_num = 0;
    rim_glow::Saved saved[kAuraMaterials];

    explicit Aura(int i) : index(i) {
        mActorType = 5;
        mWorkRate.mType = 9;
        mTransparency = 0.0f;
    }

    void restore_materials() {
        for (uint32_t i = 0; i < saved_num; ++i) rim_glow::restore(saved[i]);
        saved_num = 0;
        dressed = false;
    }

    void release() {
        if (enemy) aura_diag("release", index, 0, 0);
        enemy = 0;
        mTransparency = 0.0f;
    }

    // Set up as the enemy's model (again when its rModel changed: a DT model swap).
    bool build(uDevil4Model* src) {
        const uintptr_t rmodel = src->mpRModel;
        if (!rmodel) return false;
        if (built == rmodel) return true;
        restore_materials();
        auto* m = (uDevil4Model*)this;
        aura_diag("build", index, (uintptr_t)src, (uint32_t)((uDevil4Model*)src)->mJointNum);
        custom_utils::get_model(m, (void*)rmodel);
        built = rmodel;
        ++g_auras_made;
        m->mCameraTransparencyEnable = false;
        m->Render.mVFCullLevel = 0;
        m->Render.mRenderMode = 0;
        m->mShadowCastGroup = 0;
        m->mShadowRecvGroup = 0;
        return true;
    }

    // Its materials wear the glow (once the glow's textures exist: they're the render thread's).
    void dress() {
        if (dressed || !glow_ready()) return;
        auto* m = (uDevil4Model*)this;
        const uintptr_t* mats = (const uintptr_t*)m->mpMaterial;
        const uint32_t num = mats ? m->MaterialNum : 0;
        for (uint32_t i = 0; i < num && saved_num < kAuraMaterials; ++i) {
            const uintptr_t mat = mats[i];
            if (!mat || !rim_glow::is_standard(mat)) continue;
            saved[saved_num] = rim_glow::save(mat);
            rim_glow::put_look(saved[saved_num++], true, &g_cube, false, false);
        }
        dressed = true;
        aura_diag("dress", index, enemy, saved_num);
    }

    void tick() {
        if (!enemy) return;
        if (!alive(enemy)) {     // killed, or the room is being cleaned: never read it again
            forget(enemy);
            release();
            return;
        }
        Entry* e = find(enemy);
        auto* src = (uDevil4Model*)enemy;
        if (!e || !mod_enabled || !aura_wanted(enemy) || !is_enemy(enemy) || src->mTransparency <= 0.0f || !build(src)) {
            release();
            return;
        }
        dress();
        auto* m = (uDevil4Model*)this;
        m->mTransparency = 1.0f;     // the glow keeps mAlpha at 1; the strength is the blend factor
        m->mLightGroup = src->mLightGroup;
        for (uint32_t i = 0; i < saved_num; ++i)
            rim_glow::set_strength(saved[i].mat, true, 1.0f, aura_brightness, aura_reach);
    }

    void render(void* trans) {
        const uintptr_t src_u = enemy;
        if (!src_u || mTransparency <= 0.0f || !dressed) return;
        const uintptr_t context = at<uintptr_t>((uintptr_t)trans, 0x2A90);
        if (!context || !at<uint8_t>(context, 0x1FC)) return;
        auto* m = (uDevil4Model*)this;
        auto* src = (uDevil4Model*)src_u;
        if (!m->mpRModel || !m->flags.bits.mTransMode || m->mpRModel != src->mpRModel) return;
        // Each joint's matrix scaled about its own origin (MT matrices are row vectors: rows 1-3 the axes, row 4 the
        // position), so every part grows around its own bone and the copy wraps the enemy instead of z-fighting with it.
        const float s = std::clamp(aura_scale, 1.0f, 1.5f);
        auto grow = [s](MtMatrix& dst, const MtMatrix& src) {
            dst = src;
            for (Vector4f* r : { &dst.m1, &dst.m2, &dst.m3 }) {
                r->x *= s;
                r->y *= s;
                r->z *= s;
            }
        };
        grow(m->mWmat, src->mWmat);
        const uint32_t n = std::min(src->mJointNum, m->mJointNum);
        for (uint32_t i = 0; i < n; ++i) grow(m->mpJoint[i].mWmat, src->mpJoint[i].mWmat);
        uactor_sdk::render_call(m, trans);
    }

    void destructor(uint32_t flag) {
        aura_diag("gone", index, 0, flag);
        restore_materials();
        if (index >= 0 && index < kAuraMax && g_auras[index] == this) g_auras[index] = nullptr;
        CustomActor::destructor(flag);
    }
};

void ensure_aura(uintptr_t enemy) {
    Aura* pick = nullptr;
    for (Aura* a : g_auras)
        if (a && a->enemy == enemy) return;
    for (Aura* a : g_auras)
        if (a && !a->enemy) { pick = a; break; }
    for (int i = 0; i < kAuraMax && !pick; ++i)
        if (!g_auras[i]) {
            pick = g_auras[i] = Aura::spawn(kAuraLine, i);
            aura_diag("spawn", i, enemy, (uint32_t)sizeof(Aura));
        }
    if (pick) {
        pick->enemy = enemy;
        aura_diag("take", pick->index, enemy, 0);
    }
}

void release_aura(uintptr_t enemy) {
    for (Aura* a : g_auras)
        if (a && a->enemy == enemy) a->release();
}

// ---- Hooks ---------------------------------------------------------------------------------------------------------
uintptr_t fn_set_provoke = kSetProvoke;
uintptr_t ret_taunt = kTauntCall + 7;
uintptr_t ret_delta = kDeltaWrite + 5;
uintptr_t ret_think = kNextThinkTimer + 8;
uintptr_t permit_free_original = 0, permit_request_original = 0;

// esi = the player
naked void detour_taunt() {
    __asm {
        call dword ptr [fn_set_provoke]
        pushad
        push esi
        call on_taunt
        popad
        mov al, 1
        jmp dword ptr [ret_taunt]
    }
}

// esi = the unit, xmm0 = its delta; the flags of sUnit::move's `cmp ecx, 1` are read after the write (jnz 0x8DC36E)
naked void detour_delta() {
    __asm {
        pushfd
        mov dword ptr [g_unit], esi
        cmp byte ptr [g_any], 0
        je plain
        sub esp, 0x84
        movdqu [esp+0x00], xmm0
        movdqu [esp+0x10], xmm1
        movdqu [esp+0x20], xmm2
        movdqu [esp+0x30], xmm3
        movdqu [esp+0x40], xmm4
        movdqu [esp+0x50], xmm5
        movdqu [esp+0x60], xmm6
        movdqu [esp+0x70], xmm7
        pushad
        sub esp, 4
        movss dword ptr [esp], xmm0
        push esi
        call unit_rate
        fstp dword ptr [esp+0x20+0x80]
        popad
        movdqu xmm0, [esp+0x00]
        movdqu xmm1, [esp+0x10]
        movdqu xmm2, [esp+0x20]
        movdqu xmm3, [esp+0x30]
        movdqu xmm4, [esp+0x40]
        movdqu xmm5, [esp+0x50]
        movdqu xmm6, [esp+0x60]
        movdqu xmm7, [esp+0x70]
        mulss xmm0, dword ptr [esp+0x80]
        add esp, 0x84
    plain:
        popfd
        movss dword ptr [esi+0x10], xmm0
        jmp dword ptr [ret_delta]
    }
}

// eax = sEnemyCtrl, esi = the permit list; returns al (a permit is free)
naked void detour_permit_free() {
    __asm {
        cmp byte ptr [g_no_attacks], 0
        je not_blocked
        xor al, al
        ret
    not_blocked:
        cmp byte ptr [g_any], 0
        je original
        push eax
        push ecx
        push edx
        push 0
        call permit_override
        test al, al
        pop edx
        pop ecx
        pop eax
        jz original
        mov al, 1
        ret
    original:
        jmp dword ptr [permit_free_original]
    }
}

// eax = sEnemyCtrl, edi = the permit list, [esp+4] = the time, [esp+8] = the enemy; returns al (granted), retn 8
naked void detour_permit_request() {
    __asm {
        cmp byte ptr [g_no_attacks], 0
        je not_blocked
        xor al, al
        ret 8
    not_blocked:
        push dword ptr [esp+8]
        push dword ptr [esp+8]
        call dword ptr [permit_request_original]
        test al, al
        jnz done
        cmp byte ptr [g_any], 0
        je done
        push ecx
        push edx
        push dword ptr [esp+0x10]
        call permit_override
        pop edx
        pop ecx
    done:
        ret 8
    }
}

// ecx = the manager, xmm2 = the rate (function entry)
naked void detour_think() {
    __asm {
        cmp byte ptr [g_any], 0
        je original
        sub esp, 0x84
        movdqu [esp+0x00], xmm0
        movdqu [esp+0x10], xmm1
        movdqu [esp+0x20], xmm2
        movdqu [esp+0x30], xmm3
        movdqu [esp+0x40], xmm4
        movdqu [esp+0x50], xmm5
        movdqu [esp+0x60], xmm6
        movdqu [esp+0x70], xmm7
        pushad
        push ecx
        call think_scale
        fstp dword ptr [esp+0x20+0x80]
        popad
        movdqu xmm0, [esp+0x00]
        movdqu xmm1, [esp+0x10]
        movdqu xmm2, [esp+0x20]
        movdqu xmm3, [esp+0x30]
        movdqu xmm4, [esp+0x40]
        movdqu xmm5, [esp+0x50]
        movdqu xmm6, [esp+0x60]
        movdqu xmm7, [esp+0x70]
        mulss xmm2, dword ptr [esp+0x80]
        add esp, 0x84
    original:
        movss xmm1, dword ptr ds:[0x00C0ECF4]   // kThinkFirstOp
        jmp dword ptr [ret_think]
    }
}

} // namespace

void taunted(uintptr_t player) { on_taunt(player); }

uintptr_t provoker(uintptr_t enemy) {
    if (!g_any || !enemy) return 0;
    const Entry* e = find(enemy);
    return e ? e->by : 0;
}

} // namespace provoke


namespace enemy_think {
Filter g_filter = nullptr;
void set_filter(Filter f) { g_filter = f; }
} // namespace enemy_think

namespace anti_air {

bool  enabled       = false;
float window_factor = 0.6f;
bool  win_roll      = true;
bool  skip_cooldown = true;

namespace {

template <class T> inline T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

constexpr uintptr_t kThinkCheck    = 0x45C5E0;   // cThinkMgr::thinkCheck (stdcall: the manager, the row by value)
constexpr uintptr_t kGetActionNo   = 0x45C240;   // cThinkMgr::GetActionNo (stdcall: the manager, motion state, distance,
                                                 // angle, height, level)
constexpr float     kAboveMin      = 100.0f;    // a row whose lower height bound is this or more needs the target above
constexpr float     kUnbounded     = 1.0e30f;   // the tables write FLT_MAX for "no bound"
// cThinkMgr (DX9)
constexpr uintptr_t kHeight        = 0x54;      // mfHeight
constexpr uintptr_t kRndStart      = 0x60;      // mbRndStart
constexpr uintptr_t kRndProb       = 0x64;      // mfRndProb (the block's roll, 0-100)
constexpr uintptr_t kRndSubProb    = 0x68;      // mfRndSubProb (the shares used up so far in the block)
// kTHINKDATA
constexpr uintptr_t kRowFlagLo     = 0x00;
constexpr uintptr_t kRowFlagHi     = 0x04;
constexpr uintptr_t kRowHeightA    = 0x18;
constexpr uintptr_t kRowHeightB    = 0x1C;
constexpr uintptr_t kRowShare      = 0x50;      // fsys_param[4]
constexpr uint32_t  kRndBlockStart = 0x400000;
constexpr uint32_t  kNoTimerGates  = 0x20000000;   // high dword: skip the cooldown and pick-count gates

uintptr_t think_check_original = 0, get_action_no_original = 0;
uint32_t g_adjusted = 0;   // readout

void __stdcall adjust_row(uintptr_t mgr, uintptr_t row) {
    if (!enabled || !mgr || !row) return;
    float& low = at<float>(row, kRowHeightA);
    const float high = at<float>(row, kRowHeightB);
    if (!(low < kUnbounded) || low < kAboveMin) return;              // not an anti-air row
    if (high < kUnbounded && high < low) return;                       // an "outside this band" row
    const float height = at<float>(mgr, kHeight);
    const float wide = low * std::clamp(window_factor, 0.1f, 1.0f);
    if (height < wide || (high < kUnbounded && height > high)) return;  // the target isn't in its (widened) window
    low = wide;
    if (skip_cooldown) at<uint32_t>(row, kRowFlagHi) |= kNoTimerGates;
    if (win_roll) {
        if ((at<uint32_t>(row, kRowFlagLo) & kRndBlockStart) && !at<uint8_t>(mgr, kRndStart)) {
            at<uint8_t>(mgr, kRndStart) = 1;      // start the block ourselves, the roll on this row
            at<float>(mgr, kRndSubProb) = 0.0f;
        }
        if (at<uint8_t>(mgr, kRndStart)) {
            float& share = at<float>(row, kRowShare);
            if (share <= 0.0f) share = 1.0f;
            at<float>(mgr, kRndProb) = at<float>(mgr, kRndSubProb);
        }
    }
    ++g_adjusted;
}

// The two cThinkMgr hooks, shared with the think trace (Debug tab). Both are plain stdcall functions whose callers
// only rely on the callee-saved registers and eax, so they are wrapped in C++: the row is a 0x68-byte argument by value.
struct ThinkRow { uint8_t b[0x68]; };
using ThinkCheckFn  = int(__stdcall*)(uintptr_t mgr, ThinkRow row);
using GetActionNoFn = int(__stdcall*)(uintptr_t mgr, uint32_t mot, float leng, float deg, float height, int lv);

int __stdcall think_check(uintptr_t mgr, ThinkRow row) {
    const bool traced = think_trace::recording(mgr);
    think_trace::Pre pre;
    if (traced) pre = think_trace::before(mgr, &row);     // before anti-air changes the copy: its place in the table
    adjust_row(mgr, (uintptr_t)&row);
    const int result = reinterpret_cast<ThinkCheckFn>(think_check_original)(mgr, row);
    if (traced) think_trace::after(mgr, &row, pre, result);
    return result;
}

int __stdcall get_action_no(uintptr_t mgr, uint32_t mot, float leng, float deg, float height, int lv) {
    const uintptr_t caller = (uintptr_t)_ReturnAddress();
    if (provoke::g_any) provoke::note_think(mgr);
    const bool traced = think_trace::begin(mgr, mot, leng, deg, height, lv);
    int result = reinterpret_cast<GetActionNoFn>(get_action_no_original)(mgr, mot, leng, deg, height, lv);
    if (enemy_think::Filter f = enemy_think::g_filter) result = f(mgr, caller, result);
    if (traced) think_trace::end(result);
    return result;
}

} // namespace

} // namespace anti_air

// ---- The mod -------------------------------------------------------------------------------------------------------
using namespace provoke;

// Test switch DMC4_TEST_PROVOKE=<frames>[:<speed>]: Provoke on for the run (the cfg keeps its values), and every
// <frames> session frames of netplay player 1 taunts as far as Provoke is concerned (the test input never presses the
// taunt). TICK_START runs for every tick netplay simulates, forward and again, and the session frame is every machine's,
// so they all taunt on the same ticks (a count of the ticks themselves would start wherever each machine started
// ticking). <speed>: this machine's animation speed, to check online that the others play by the host's.
namespace provoke {
namespace {
int g_test_every = 0;
float g_test_speed = 0.0f;
bool g_cfg_enabled = false;   // the cfg's values while the test switch holds them
float g_cfg_speed = 0.0f;
void test_tick(void*) {
    const int frame = frame_hooks::tick_frame();
    if (g_test_every <= 0 || frame <= 0 || frame % g_test_every != 0) return;
    if (const uintptr_t p = player_info::player(0)) provoke_around(p);
}
} // namespace
} // namespace provoke

std::optional<std::string> EnemyAI::on_initialize() {
    enemy_way::install();   // the game's enemies find their way (no setting)
    if (const char* v = test_switch("DMC4_TEST_PROVOKE")) {
        provoke::g_test_every = std::atoi(v);
        if (const char* colon = std::strchr(v, ':')) {
            provoke::g_test_speed = (float)std::atof(colon + 1);
        }
        frame_hooks::add(frame_hooks::TICK_START, provoke::test_tick, nullptr, "EnemyAI test taunts");
    }
    // rollback netplay: the enemies' choices (their random stream) and the live entries go with the frames
    rollback::add_range("EnemyAI rng", &provoke::g_rng, sizeof provoke::g_rng);
    rollback::add_range("EnemyAI entries", provoke::g_list, sizeof provoke::g_list);
    rollback::add_range("EnemyAI any", &provoke::g_any, sizeof provoke::g_any);
    rollback::add_range("EnemyAI auras", provoke::g_auras, sizeof provoke::g_auras);
    // online co-op: what changes the enemies is the host's (sdk/HostRules); the aura's look stays each machine's
    host_rules::add("Provoke", provoke::mod_enabled);
    host_rules::add("Provoke radius", provoke::radius);
    host_rules::add("Provoke duration", provoke::duration);
    host_rules::add("Provoke speed", provoke::speed);
    host_rules::add("Provoke thinking speed", provoke::think_speed);
    host_rules::add("Provoke DT timer", provoke::dt_rate);
    host_rules::add("Provoke DT on every difficulty", provoke::dt_any_difficulty);
    host_rules::add("Provoke attacks in DT", provoke::think_rate);
    host_rules::add("Provoke cancel chance", provoke::cancel_chance);
    host_rules::add("Provoke counted taunts", provoke::counted_only);
    host_rules::add("Provoke attack limit", provoke::ignore_attack_limit);
    host_rules::add("Provoke locked-on", provoke::targeted);
    host_rules::add("Provoke locked-on and radius", provoke::targeted_and_radius);
    host_rules::add("Provoke aura", provoke::aura);
    host_rules::add("Provoke aura in DT only", provoke::aura_dt_only);
    host_rules::add("Provoke orb flash", provoke::orb_flash);
    host_rules::add("Provoke orb flash every", provoke::orb_flash_every);
    host_rules::add("Anti-air", anti_air::enabled);
    host_rules::add("Anti-air height", anti_air::window_factor);
    host_rules::add("Anti-air prefer", anti_air::win_roll);
    host_rules::add("Anti-air no cooldown", anti_air::skip_cooldown);
    if (!install_hook_absolute(kTauntCall, hook_taunt, &detour_taunt, nullptr, 7)) {
        spdlog::error("Provoke: failed to hook uPlayer::checkProvoke (0x803E67)");
        return "Failed to init Provoke (taunt)";
    }
    if (!install_hook_absolute(kDeltaWrite, hook_delta, &detour_delta, nullptr, 5)) {
        spdlog::error("Provoke: failed to hook sUnit::move (0x8DC314)");
        return "Failed to init Provoke (unit speed)";
    }
    if (!install_hook_absolute(kNextThinkTimer, hook_think, &detour_think, nullptr, 8)) {
        spdlog::error("Provoke: failed to hook cThinkMgr::NextThinkTimer (0x45BEA0)");
        return "Failed to init Provoke (think cooldowns)";
    }
    if (!install_hook_absolute(kPermitFree, hook_permit_free, &detour_permit_free, &permit_free_original) ||
        !install_hook_absolute(kPermitRequest, hook_permit_request, &detour_permit_request, &permit_request_original)) {
        spdlog::error("Provoke: failed to hook the attack permits (0x48ADA0 / 0x48AE10)");
        return "Failed to init Provoke (attack permits)";
    }
    if (!install_hook_absolute(anti_air::kThinkCheck, hook_think_check, (void*)&anti_air::think_check,
                               &anti_air::think_check_original)) {
        spdlog::error("EnemyAI: failed to hook cThinkMgr::thinkCheck (0x45C5E0)");
        return "Failed to init EnemyAI (anti-air)";
    }
    if (!install_hook_absolute(anti_air::kGetActionNo, hook_get_action_no, (void*)&anti_air::get_action_no,
                               &anti_air::get_action_no_original)) {
        spdlog::error("EnemyAI: failed to hook cThinkMgr::GetActionNo (0x45C240)");
        return "Failed to init EnemyAI (think trace)";
    }
    return Mod::on_initialize();
}

// The room's units are about to be freed (aRoom::cleanRoom): no provoke or aura may outlive them.
void EnemyAI::on_stage_end() {
    provoke::aura_diag("stage end", -1, 0, 0);
    for (Entry& e : g_list) e = Entry{};
    g_any = false;
    g_unit = 0;
    for (Aura* a : g_auras)
        if (a) a->release();
}

void EnemyAI::on_frame(fmilliseconds& dt) {
    if (rim_glow::update_base()) g_cube.update(aura_color);
    think_trace::draw_window();
}

void EnemyAI::on_gui_frame(int display) {
    if (display == DISPLAY_SYSTEM_B) {     // the Debug tab: the think trace's switch (its window is drawn in on_frame)
        think_trace::draw_toggle();
        return;
    }
    if (display != DISPLAY_SYSTEM_A) return;
    ImGui::PushID("EnemyAI");
    const bool from_host = host_rules::from_host();   // online, not hosting: these are the host's
    auto host = [from_host](auto&& draw) {
        ImGui::BeginDisabled(from_host);
        draw();
        ImGui::EndDisabled();
    };
    ImGui::SeparatorText(_("Provoke"));
    if (from_host) {
        ImGui::TextDisabled(_("Online: the host's settings"));
        ImGui::SameLine();
        help_marker(_("In an online session the host decides how Provoke and the anti-air behave, for everyone (the aura's "
                      "colour and size stay yours). Your own settings come back when you leave"));
    }
    host([&] { ImGui::Checkbox(_("Provoke"), &host_rules::ui(mod_enabled)); });
    ImGui::SameLine();
    help_marker(_("Taunting provokes the enemies near you: they glow at their edges, move faster, decide faster and "
                  "reach their Devil Trigger sooner. In Devil Trigger they choose their next attack sooner still. A new "
                  "taunt starts the time again."));
    if (host_rules::ui(mod_enabled)) {
        ImGui::Indent();
        host([&] { ImGui::SliderFloat(_("Radius"), &host_rules::ui(radius), 100.0f, 5000.0f, "%.0f cm"); });
        ImGui::SameLine();
        help_marker(_("How far from you an enemy can be and still be provoked (100 cm = 1 m)."));
        host([&] { ImGui::SliderFloat(_("Duration"), &host_rules::ui(duration), 1.0f, 60.0f, "%.1f s"); });
        ImGui::SameLine();
        help_marker(_("How long an enemy stays provoked. Taunting again while it is near starts it again; it doesn't add up."));
        host([&] { ImGui::SliderFloat(_("Animation speed"), &host_rules::ui(speed), 1.0f, 2.0f, "x%.2f"); });
        ImGui::SameLine();
        help_marker(_("How much faster a provoked enemy's animations play: its moves, movement and timers. Its decisions "
                      "keep their own speed (next option)."));
        host([&] { ImGui::SliderFloat(_("Thinking speed"), &host_rules::ui(think_speed), 1.0f, 4.0f, "x%.2f"); });
        ImGui::SameLine();
        help_marker(_("How much sooner a provoked enemy may decide on its next move: its decision cooldowns run this much "
                      "faster, whatever its animation speed. x1 = the game's pace."));
        host([&] { ImGui::SliderFloat(_("Devil Trigger timer"), &host_rules::ui(dt_rate), 1.0f, 5.0f, "x%.2f"); });
        ImGui::SameLine();
        help_marker(_("How much faster a provoked enemy's Devil Trigger timer runs, on top of Animation speed (x2 with x1.25: "
                      "it reaches Devil Trigger in 40% of the usual time). Enemies only Devil Trigger on Dante Must Die "
                      "and in Bloody Palace above floor 80, unless the next option is on."));
        host([&] { ImGui::Checkbox(_("Devil Trigger on every difficulty"), &host_rules::ui(dt_any_difficulty)); });
        ImGui::SameLine();
        help_marker(_("Provoked enemies count down to Devil Trigger on every difficulty, not only where the game does it."));
        host([&] { ImGui::SliderFloat(_("Attacks in Devil Trigger"), &host_rules::ui(think_rate), 1.0f, 4.0f, "x%.2f"); });
        ImGui::SameLine();
        help_marker(_("In Devil Trigger, how much sooner a provoked enemy may repeat its moves (its decision cooldowns run "
                      "this much faster, on top of Thinking speed)."));
        host([&] { ImGui::SliderFloat(_("Cancel chance"), &host_rules::ui(cancel_chance), 0.0f, 100.0f, "%.0f%%"); });
        ImGui::SameLine();
        help_marker(_("Once a provoked enemy's attack has stopped hitting, the chance that it skips the rest of the "
                      "attack's recovery and chooses its next move at once, as if the attack had ended (its own AI picks "
                      "what comes next, waits included). Rolled once per attack, only on the ground, and not while more "
                      "hits of the same attack are still to come. 0 = never."));
        host([&] { ImGui::Checkbox(_("Ignores the attack limit"), &host_rules::ui(ignore_attack_limit)); });
        ImGui::SameLine();
        help_marker(_("Enemies take turns to attack (only a few at once; Enemy Slotting sets how many) and the rest hang "
                      "back. A provoked enemy doesn't wait for its turn: it comes at you whatever the others do. It still "
                      "only attacks while it is on screen."));
        host([&] { ImGui::Checkbox(_("Locked-on taunt"), &host_rules::ui(targeted)); });
        ImGui::SameLine();
        help_marker(_("Taunting while locked on to an enemy provokes that enemy alone, however far away it is. It stays "
                      "provoked if you let go of the lock."));
        if (host_rules::ui(targeted)) {
            ImGui::SameLine();
            host([&] { ImGui::Checkbox(_("And the radius"), &host_rules::ui(targeted_and_radius)); });
            ImGui::SameLine();
            help_marker(_("A locked-on taunt also provokes the enemies near you."));
        }
        host([&] { ImGui::Checkbox(_("Only taunts that count"), &host_rules::ui(counted_only)); });
        ImGui::SameLine();
        help_marker(_("Only taunts the style meter counts provoke (an enemy near you, and not the same taunt repeated)."));
        host([&] { ImGui::Checkbox(_("Aura"), &host_rules::ui(aura)); });
        ImGui::SameLine();
        help_marker(_("Provoked enemies glow at their edges while they are provoked."));
        if (host_rules::ui(aura)) {
            ImGui::SameLine();
            host([&] { ImGui::Checkbox(_("Only in Devil Trigger"), &host_rules::ui(aura_dt_only)); });
            ImGui::SameLine();
            help_marker(_("The glow only while a provoked enemy is in Devil Trigger."));
            ImGui::ColorEdit3(_("Aura colour"), aura_color, ImGuiColorEditFlags_NoInputs);
            ImGui::SameLine();
            help_marker(_("The colour of the glow."));
            ImGui::SliderFloat(_("Aura brightness"), &aura_brightness, 0.0f, 4.0f, "%.2f");
            ImGui::SameLine();
            help_marker(_("How bright the glow is."));
            ImGui::SliderFloat(_("Aura width"), &aura_reach, 0.02f, 1.0f, "%.2f");
            ImGui::SameLine();
            help_marker(_("How far in from the outline the glow reaches."));
            ImGui::SliderFloat(_("Aura size"), &aura_scale, 1.0f, 1.15f, "x%.3f");
            ImGui::SameLine();
            help_marker(_("How much bigger than the enemy the glowing copy is: each body part grows around its own bone. "
                          "Too close to x1 and the glow flickers against the enemy's own surface; too big and it floats "
                          "off thin parts."));
        }
        host([&] { ImGui::Checkbox(_("Orb flash"), &host_rules::ui(orb_flash)); });
        ImGui::SameLine();
        help_marker(_("Provoked enemies flash with the red glow you get when you pick up red orbs: when a taunt provokes "
                      "them, then again every so often while they stay provoked."));
        if (host_rules::ui(orb_flash)) {
            host([&] { ImGui::SliderFloat(_("Flash every"), &host_rules::ui(orb_flash_every), 0.0f, 5.0f, "%.1f s"); });
            ImGui::SameLine();
            help_marker(_("Seconds between flashes while an enemy stays provoked. 0 = only when a taunt provokes it. "
                          "Never closer than half a second, the game's own gap between two orb pickups' flashes."));
        }
        int live = 0, auras = 0;
        for (const Entry& e : g_list) live += (e.enemy && e.left > 0.0f) ? 1 : 0;
        for (Aura* a : g_auras) auras += (a && a->enemy) ? 1 : 0;
        ImGui::Text(_("Now: %d provoked, %d aura(s) | %u taunts, %u provokes, %u aura set-ups, %u orb flashes, %u attack "
                      "turns given | glow %s"),
                    live, auras, g_taunts, g_provoked, g_auras_made, g_flashes, g_permits,
                    glow_ready() ? _("ready") : _("not yet"));
        ImGui::Text(_("Cancels: %u attacks, %u rolled, %u won, %u motions cut"), g_cs.attacks, g_cs.rolls, g_cs.wins,
                    g_cs.cuts);
        ImGui::SameLine();
        help_marker(_("Attacks: provoked enemies' attacks seen (hitboxes their animations switch on; one that is also on "
                      "while they stand or walk counts as part of the body, not an attack). Rolled: attacks that reached a point after their last hit "
                      "where they could be cut, and got their roll. Won: rolls that came up. The next line is the "
                      "attacks that ended without a roll, by what held them back last."));
        ImGui::Text(_("  not rolled: no hold-up seen %u, looping / stopped %u, too close to the end %u, in the air %u, hits "
                      "to come %u | ended by: a hit %u, its next decision %u, back to idle %u, the time limit %u"),
                    g_cs.not_rolled[CancelStats::NONE], g_cs.not_rolled[CancelStats::LOOPING],
                    g_cs.not_rolled[CancelStats::SHORT_LEFT], g_cs.not_rolled[CancelStats::AIR],
                    g_cs.not_rolled[CancelStats::HITS_AHEAD], g_cs.hit, g_cs.decided, g_cs.idle, g_cs.timeout);
        ImGui::Text(_("  enemies with collision found %u (extra managers %u), without %u | always-on hit slots ignored %u"),
                    g_cs.mgrs, g_cs.extra_mgrs, g_cs.no_mgr, g_cs.body_slots);
        if (ImGui::Button(_("Reset cancel counters"))) g_cs = {};
        ImGui::SameLine();
        help_marker(_("Sets the cancel counters back to zero, to watch a few attacks."));
        ImGui::Unindent();
    }

    ImGui::SeparatorText(_("Anti-air"));
    host([&] { ImGui::Checkbox(_("Aggressive anti-air"), &host_rules::ui(anti_air::enabled)); });
    ImGui::SameLine();
    help_marker(_("Enemies use their own anti-air attacks more readily while you are above them. Only enemies that have "
                  "anti-air attacks are affected; how many may attack at once is still set by Enemy Slotting."));
    if (host_rules::ui(anti_air::enabled)) {
        ImGui::Indent();
        host([&] { ImGui::SliderFloat(_("Reaction height"), &host_rules::ui(anti_air::window_factor), 0.2f, 1.0f, "x%.2f"); });
        ImGui::SameLine();
        help_marker(_("How high you must be before they react, as a share of the game's own height for each attack (x1 = "
                      "the game's; x0.6 = at 60% of it, so they answer lower jumps)."));
        host([&] { ImGui::Checkbox(_("Prefer anti-air"), &host_rules::ui(anti_air::win_roll)); });
        ImGui::SameLine();
        help_marker(_("When an enemy would choose its next move at random, it takes the anti-air attack whenever you are "
                      "in its reach above it."));
        host([&] { ImGui::Checkbox(_("No anti-air cooldown"), &host_rules::ui(anti_air::skip_cooldown)); });
        ImGui::SameLine();
        help_marker(_("Anti-air attacks ignore the wait the game puts between two uses of the same move."));
        ImGui::Text(_("Now: %u anti-air choices adjusted"), anti_air::g_adjusted);
        ImGui::Unindent();
    }
    ImGui::PopID();
}

void EnemyAI::on_config_load(const utility::Config& cfg) {
    g_no_attacks = cfg.get<bool>("enemy_no_attacks").value_or(false);
    if (!g_no_attacks) {
        g_no_attack_patch.reset();
        g_no_attack_patch2.reset();
    }
    else if (!g_no_attack_patch && std::memcmp(reinterpret_cast<const void*>(kGetAttackPermission), "\x57\x8B\xF8\x8B\x87", 5) == 0)
        g_no_attack_patch = Patch::create(kGetAttackPermission, {0x32, 0xC0, 0xC2, 0x08, 0x00}, true);   // xor al, al / ret 8
    if (g_no_attacks && !g_no_attack_patch2 && std::memcmp(reinterpret_cast<const void*>(kNoGroupFree), "\xB0\x01", 2) == 0)
        g_no_attack_patch2 = Patch::create(kNoGroupFree, {0x32, 0xC0}, true);   // xor al, al
    mod_enabled         = cfg.get<bool>("provoke").value_or(false);
    g_cfg_enabled       = mod_enabled;
    if (g_test_every > 0) mod_enabled = true;
    radius              = cfg.get<float>("provoke_radius").value_or(radius);
    duration            = cfg.get<float>("provoke_duration").value_or(duration);
    speed               = cfg.get<float>("provoke_speed").value_or(speed);
    g_cfg_speed         = speed;
    if (g_test_speed > 0.0f) speed = g_test_speed;
    think_speed         = cfg.get<float>("provoke_think_speed").value_or(speed);   // missing: the animation speed
    dt_rate             = cfg.get<float>("provoke_dt_rate").value_or(dt_rate);
    dt_any_difficulty   = cfg.get<bool>("provoke_dt_any_difficulty").value_or(dt_any_difficulty);
    think_rate          = cfg.get<float>("provoke_think_rate").value_or(think_rate);
    cancel_chance       = cfg.get<float>("provoke_cancel_chance").value_or(cancel_chance);
    counted_only        = cfg.get<bool>("provoke_counted_only").value_or(counted_only);
    ignore_attack_limit = cfg.get<bool>("provoke_ignore_attack_limit").value_or(ignore_attack_limit);
    targeted            = cfg.get<bool>("provoke_targeted").value_or(targeted);
    targeted_and_radius = cfg.get<bool>("provoke_targeted_and_radius").value_or(targeted_and_radius);
    aura                = cfg.get<bool>("provoke_aura").value_or(aura);
    aura_dt_only        = cfg.get<bool>("provoke_aura_dt_only").value_or(aura_dt_only);
    aura_color[0]       = cfg.get<float>("provoke_aura_r").value_or(aura_color[0]);
    aura_color[1]       = cfg.get<float>("provoke_aura_g").value_or(aura_color[1]);
    aura_color[2]       = cfg.get<float>("provoke_aura_b").value_or(aura_color[2]);
    aura_brightness     = cfg.get<float>("provoke_aura_brightness").value_or(aura_brightness);
    aura_reach          = cfg.get<float>("provoke_aura_width").value_or(aura_reach);
    aura_scale          = cfg.get<float>("provoke_aura_scale").value_or(aura_scale);
    orb_flash           = cfg.get<bool>("provoke_orb_flash").value_or(orb_flash);
    orb_flash_every     = cfg.get<float>("provoke_orb_flash_every").value_or(orb_flash_every);
    anti_air::enabled       = cfg.get<bool>("anti_air").value_or(false);
    anti_air::window_factor = cfg.get<float>("anti_air_window").value_or(anti_air::window_factor);
    anti_air::win_roll      = cfg.get<bool>("anti_air_win_roll").value_or(anti_air::win_roll);
    anti_air::skip_cooldown = cfg.get<bool>("anti_air_skip_cooldown").value_or(anti_air::skip_cooldown);
}

void EnemyAI::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("enemy_no_attacks", g_no_attacks);
    cfg.set<bool>("provoke", g_test_every > 0 ? g_cfg_enabled : host_rules::own(mod_enabled));
    cfg.set<float>("provoke_radius", host_rules::own(radius));
    cfg.set<float>("provoke_duration", host_rules::own(duration));
    cfg.set<float>("provoke_speed", g_test_speed > 0.0f ? g_cfg_speed : host_rules::own(speed));
    cfg.set<float>("provoke_think_speed", host_rules::own(think_speed));
    cfg.set<float>("provoke_dt_rate", host_rules::own(dt_rate));
    cfg.set<bool>("provoke_dt_any_difficulty", host_rules::own(dt_any_difficulty));
    cfg.set<float>("provoke_think_rate", host_rules::own(think_rate));
    cfg.set<float>("provoke_cancel_chance", host_rules::own(cancel_chance));
    cfg.set<bool>("provoke_counted_only", host_rules::own(counted_only));
    cfg.set<bool>("provoke_ignore_attack_limit", host_rules::own(ignore_attack_limit));
    cfg.set<bool>("provoke_targeted", host_rules::own(targeted));
    cfg.set<bool>("provoke_targeted_and_radius", host_rules::own(targeted_and_radius));
    cfg.set<bool>("provoke_aura", host_rules::own(aura));
    cfg.set<bool>("provoke_aura_dt_only", host_rules::own(aura_dt_only));
    cfg.set<float>("provoke_aura_r", aura_color[0]);
    cfg.set<float>("provoke_aura_g", aura_color[1]);
    cfg.set<float>("provoke_aura_b", aura_color[2]);
    cfg.set<float>("provoke_aura_brightness", aura_brightness);
    cfg.set<float>("provoke_aura_width", aura_reach);
    cfg.set<float>("provoke_aura_scale", aura_scale);
    cfg.set<bool>("provoke_orb_flash", host_rules::own(orb_flash));
    cfg.set<float>("provoke_orb_flash_every", host_rules::own(orb_flash_every));
    cfg.set<bool>("anti_air", host_rules::own(anti_air::enabled));
    cfg.set<float>("anti_air_window", host_rules::own(anti_air::window_factor));
    cfg.set<bool>("anti_air_win_roll", host_rules::own(anti_air::win_roll));
    cfg.set<bool>("anti_air_skip_cooldown", host_rules::own(anti_air::skip_cooldown));
}
