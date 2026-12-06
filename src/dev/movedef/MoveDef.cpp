#include "MoveDef.hpp"
#include "XmlMove.hpp"
#include "MoveDefShell.hpp"
#include "../../mods/MoveTable.hpp"
#include "../../mods/WallRun.hpp"               // wallrun::at / wallrun::pl offsets
#include "../../sdk/Devil4.hpp"
#include "../../sdk/InputCommand.hpp"
#include "../../sdk/CtnScript.hpp"
#include "../../sdk/MoveRegistry.hpp"
#include "../../sdk/PlayerClasses.hpp"
#include "../../sdk/MotionRegistry.hpp"
#include "../../sdk/MtMath.hpp"
#include "../../sdk/MtDTI.hpp"        // the held weapon's class (<lmt weapon_class=>)
#include "../../sdk/ModelShape.hpp"
#include "../../sdk/PlayerTypes.hpp"  // the characters: character= names any of them, each runs on a base's machinery
#include "../../sdk/uPlayer.hpp"      // kAtckDefTbl
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <Windows.h>
#include <shellapi.h>
#include <memory>
#include <string>
#include <vector>
#include "../../sdk/Rollback.hpp"
#include "../../sdk/BlownRate.hpp"
#include "../../sdk/HitSlow.hpp"
#include "../../sdk/OwnObject.hpp"

using namespace wallrun;

namespace movedef {

bool mod_enabled = true;
uintptr_t jmp_ret_wjump = 0;
uintptr_t jmp_ret_motion = 0;
char folder[128] = "nativePC\\movedef";

namespace {

constexpr int kPlayerSlots = 8;        // uPlayer objects tracked at once per move (the player, NPC / boss copies, a partner)
constexpr int PHASE_ENTRY = 0, PHASE_WAIT = 1, PHASE_AIRBORNE = 2;   // the game's mBdyAction[1].phase, zeroed by setAction

constexpr uintptr_t fn_setActionLand    = 0x007AA6A0;   // uPlayer::setActionLand(this@ecx)
constexpr uintptr_t fn_checkEmJumpBegin = 0x00804970;   // uPlayer::checkEmJumpBegin, __usercall this@edi, result@al
// first free atckId by base: Nero (moveActAtckU ends at 0x33), Dante (moveActAtckL 0x7CD1A1 switches on id - 1 up to
// 0x6B, so 0x6C is still a vanilla case: 0x6D; until 2026-12-04 this said 0x6C)
constexpr uintptr_t MIN_ID[2] = { 0x34, 0x6D };

// A file's character (sdk/PlayerTypes) and the base whose table, dispatch, command bits and banks its moves use: Nero and
// Dante are their own bases; a character added by a plugin runs on one of them and shares its ids (one id space per base).
int base_of(int character) { return player_types::base(character); }
// Whose attack table a character's rows go into, and whose ids they are (sdk/MoveRegistry's key): a player class with a
// table of its own (sdk/PlayerClasses table_owner), else the base. own_table: the former.
int move_key(int character) { const int owner = player_classes::table_owner(character); return owner >= 0 ? owner : base_of(character); }
bool own_table(int character) { return player_classes::table_owner(character) >= 0; }
uintptr_t min_id(int character) { return own_table(character) ? 1 : MIN_ID[base_of(character)]; }
const char* character_name(int character) { const char* n = player_types::name(character); return n ? n : "?"; }

// ---- game helpers (Gerb's / DanteAirDodge's) -------------------------------------------------------------------
void set_action_land(uintptr_t pl) { ((void(__fastcall*)(uintptr_t, int))fn_setActionLand)(pl, 0); }

void request_motion(uintptr_t pl, int motion, uint32_t attr, float interp, float start, float speed_) {
    devil4_sdk::indexed_anim_call((uint32_t)motion, (uPlayer_old*)pl, attr, speed_, start, interp);   // requestSetMotion_2, whole body
}

void clear_add_speed(uintptr_t pl) {
    MtVector3& add = at<MtVector3>(pl, pl::mAddSpd);
    add.x = add.y = add.z = 0.0f;
    at<bool>(pl, pl::mIsAddSpeed) = false;
}

void face(uintptr_t pl, float yaw) {
    at<float>(pl, pl::mRotateTarget) = yaw;
    at<float>(pl, pl::mRotateNow)    = yaw;
    at<bool>(pl, pl::mRotateIsMove)  = false;
}

glm::vec3 wmat_row(uintptr_t pl, int row) {           // 0 right, 1 up, 2 forward
    const float* r = &at<float>(pl, pl::mWmat + 0x10 * row);
    return glm::vec3(r[0], r[1], r[2]);
}

inline float yaw_of(const glm::vec3& d) { return std::atan2(d.x, d.z); }

bool lmt_file_exists(const std::string& game_path) {
    return !game_path.empty() && std::filesystem::exists(".\\nativePC\\" + game_path + ".lmt");
}

// The player's character (sdk/PlayerTypes: a registered character's `is`, else Nero / Dante by uPlayer::mPlayerID).
// A file's moves run on it when player_types::runs_on(file's character, this) holds.
int character_of(uintptr_t pl) { return player_types::of(pl); }

// The player's orientation with its up leaned `tilt` degrees toward the level part of `dir`, then rolled `roll` degrees
// about its forward (180 = upside down, Gerb's dive), as an MT quaternion (mt_basis_quat, MtMath.hpp).
void basis_quat(uintptr_t pl, const glm::vec3& dir, float tilt, float roll, float out[4]) {
    glm::vec3 b[3] = { wmat_row(pl, 0), wmat_row(pl, 1), wmat_row(pl, 2) };
    const glm::vec3 h(dir.x, 0.0f, dir.z);
    if (tilt != 0.0f && glm::length(h) > 1e-3f) {
        const glm::vec3 axis = glm::normalize(glm::cross(glm::vec3(0.0f, 1.0f, 0.0f), glm::normalize(h)));
        for (glm::vec3& v : b) v = mt_rodrigues(v, axis, tilt);
    }
    if (roll != 0.0f) {
        const glm::vec3 fwd = b[2];
        b[0] = mt_rodrigues(b[0], fwd, roll);
        b[1] = mt_rodrigues(b[1], fwd, roll);
    }
    mt_basis_quat(b[0], b[1], b[2], out);
}

// uPlayer::setActionAtck 0x7AAC80 (__userpurge: this@eax, atckId@ecx, body on the stack, callee pops): the hand-off
// the vanilla moves use to chain without a new row match (Stinger -> Million Stab: `setActionAtck(this, 6, -1)` then the
// new state function in the same tick). It swaps mAtckId (mOldAtckId keeps the previous), zeroes the lower phase through
// setActionLowerBdy(12) and the upper's when `body` is non-zero, bumps the attack counters, sets AST_ATCK and clears the
// cancel gate. RE: player_move_pipeline.md "Hand-off between moves".
constexpr uintptr_t fn_setActionAtck = 0x007AAC80;
void set_action_atck(uintptr_t pl, uint32_t id, int body) {
    uintptr_t fn = fn_setActionAtck;
    __asm {
        pushad
        mov eax, pl
        mov ecx, id
        push body
        call fn
        popad
    }
}

// uPlayer::setActionFootwork 0x7AA2C0 (__userpurge: this@esi, float hokan, char isMotSet; callee pops): how a ground
// move ends (Million Stab, Stinger: `setActionFootwork(10.0, 1)`): zeroes velocity / mMoveVel / mYoyakuAtckId / mAtckId,
// requests the (battle) footwork motion with `hokan` interpolation frames, setAction(1) (13 when posing).
constexpr uintptr_t fn_setActionFootwork = 0x007AA2C0;
void set_action_footwork(uintptr_t pl, float hokan, int is_mot_set) {
    uintptr_t fn = fn_setActionFootwork;
    __asm {
        pushad
        mov esi, pl
        push is_mot_set
        push hokan
        call fn
        popad
    }
}

// Leave the move: the footwork on the ground, the neutral air transition in the air.
void exit_move(uintptr_t pl) {
    if (at<uint32_t>(pl, pl::mActStat) & 0x1) set_action_footwork(pl, 10.0f, 1);
    else devil4_sdk::neutral_air_transition((uPlayer_old*)pl);
}

// uPlayer::setActionFall 0x7AA410 (eax = the player, edi = the jump type, xmm1 = gravity (1000000 = the player's); stack:
// interp, speed y, the drag 0.98, keep-facing 1; retn 10h): type 8 ATCK_AFTER, as SE's attack falls
void fall_with(uintptr_t pl, float interp, float gravity) {
    const uintptr_t fn = 0x007AA410;
    const float drag = 0.98f;
    const float speed_y = at<float>(pl, 0xEC4);
    __asm {
        pushad
        push 1
        push drag
        push speed_y
        push interp
        mov eax, pl
        mov edi, 8
        movss xmm1, gravity
        call fn
        popad
    }
}

// uPlayer::checkEmJumpBegin: the enemy step (jump cancel) reads no cancel window, only a jump press, the upgrade and an
// enemy to step on; on success it starts action 25 itself. Called by the move while its gate is still off.
bool check_enemy_step(uintptr_t pl) {
    uint8_t r = 0;
    uintptr_t fn = fn_checkEmJumpBegin;
    __asm {
        pushad
        mov edi, pl
        mov eax, fn
        call eax
        mov byte ptr [r], al
        popad
    }
    return r != 0;
}

// ---- the loaded moves ------------------------------------------------------------------------------------------
struct PlayerState {                   // what the phase word can't hold, per player object
    uintptr_t player = 0;
    uint32_t last_seen = 0;
    int dir = -1;
    glm::vec3 dir_vec{0.0f};
    bool script_set = false;           // the synthesised script has replaced the borrowed one
    bool jump_held = false;            // the starting press hasn't been released yet (eat_press)
    int used = 0;                      // starts since the last landing
    int wait_ticks = 0, stuck_ticks = 0;
    int stage_ticks = 0;               // ticks since the stage's entry (<next ticks=>); overlays: since their motion started
    uint32_t ticks_motion = 0xFFFF;    // overlays: the motion stage_ticks counts for
    float last_frame = -1.0f;
    int idle[4] = { 0, 0, 0, 0 };      // ticks since melee / gun / jump / style was last pressed (<next idle=>)
    uint64_t fx_fired = 0;             // timeline events fired this entry (bit per event, 64 at most)
    float fx_prev = -1.0f;             // the motion frame last tick (fires on prev < frame <= cur)
    uint32_t fx_motion = 0xFFFF;       // the motion the timeline is running on (overlays: reset when it changes)
    uint32_t entry_serial = 0;         // this entry's number (a global count): its <shell>s live while it is the running one
    uint32_t shells_fired = 0;         // <shell>s spawned this entry (bit per shell)
    uintptr_t bank_rsrc = 0;           // the rMotionList this move put in its bank for this player (0 = none yet)
    bool bank_conflict = false;        // the bank already held another LMT (another mod's): reported once, the move refuses
    ctn::BasicScript<1024> script;     // the in-memory .ctn script (its bytes must outlive the motion); room for an overlay's
                                       // merge with a vanilla script (those run up to 825 bytes)
    const uint8_t* refused_top = nullptr;   // overlays: the vanilla script the merge refused (not retried every tick)
    int body_word = -1;                // the body motion this entry requested (the held weapon follows while it plays)
    int weapon_word = -1;              // <lmt weapon=>: the weapon motion mirroring it, -1 none
    bool weapon_started = false;       // requested on the weapon this entry
    bool weapon_override = false;      // a <weapon_motion> took the weapon over: no more mirroring this entry
    uintptr_t weapon_unit = 0;         // the weapon a motion was put on this entry (restore_weapon), 0 none
    int weapon_prev = -1;              // its motion before (0xFFFF = none: it goes back to none when the move ends)
    bool snap = false;                 // the stage started standing: it follows the floor (mActLimit.fall) until a launch rises
    uint32_t attrs_fired = 0;          // <attr>s applied this entry (bit per event)
    float gravity = 0.0f;              // the stage's gravity now (<gravity> changed it: gravity_set)
    bool gravity_set = false;
    uint32_t gravities_fired = 0;      // <gravity>s applied this entry (bit per event)
    uint32_t statuses_fired = 0;       // <status>es applied this entry (bit per event)
    bool turn_wait = false;            // wait_turn: the motion holds until the lock-on turn ends
    uint32_t released = 0;             // buttons let go on some tick since the move started from its row (<next
                                       // held="since_start">); a hand-off hands it on
    bool handoff = false;              // the next entry is a hand-off: keep `released`
};
constexpr uint32_t kIdleButtons[4] = { 0x1, 0x2, 0x4, 0x200 };

int idle_index(uint32_t button) { for (int i = 0; i < 4; ++i) if (kIdleButtons[i] & button) return i; return -1; }

// <next presses= within=>: each player's presses over game time, whatever moves ran (logged every tick from
// after_update_motion), so a move entered from its row can count the presses made during the move before it (SE's
// Million Stab: FE A combo 2 decides at its start from the presses during A combo 1). DLL memory: a rewind re-logs.
struct PressLog {
    uintptr_t pl = 0;
    uint32_t tick = 0;                 // this player's ticks
    uint32_t at[4][32] = {};           // the ticks of the last 32 presses of each kIdleButtons button (0 = none)
    uint8_t head[4] = {};
};
PressLog g_presses[8];

PressLog* press_log(uintptr_t pl, bool add) {
    PressLog* empty = nullptr;
    for (PressLog& L : g_presses) {
        if (L.pl == pl) return &L;
        if (!L.pl && !empty) empty = &L;
    }
    if (!add) return nullptr;
    if (!empty) empty = &g_presses[(pl >> 4) % 8];     // all taken (players come and go): reuse one
    *empty = PressLog{};
    empty->pl = pl;
    return empty;
}

void log_presses(uintptr_t pl) {
    PressLog* L = press_log(pl, true);
    ++L->tick;
    const uint32_t trg = at<uint32_t>(pl, pl::mBtnTrg);
    for (int i = 0; i < 4; ++i)
        if (trg & kIdleButtons[i]) L->at[i][L->head[i]++ & 31] = L->tick;
}

int presses_within(uintptr_t pl, int button_index, int within) {
    const PressLog* L = press_log(pl, false);
    if (!L || button_index < 0) return 0;
    int n = 0;
    for (uint32_t t : L->at[button_index])
        if (t && L->tick - t < (uint32_t)within) ++n;
    return n;
}

void count_idle(PlayerState& s, uintptr_t pl) {
    const uint32_t trg = at<uint32_t>(pl, pl::mBtnTrg);
    for (int i = 0; i < 4; ++i) s.idle[i] = (trg & kIdleButtons[i]) ? 0 : s.idle[i] + 1;
    s.released |= ~at<uint32_t>(pl, pl::mBtnOn);
}

struct Move {
    xmlmove::File def;
    bool enabled = true;
    int row_marker = 0;                // MoveTable::row(character, marker)
    int cmd_bit = -1;                  // the <command>'s mCmdFlag bit, -1 none
    uint32_t cmd_id = 0;               // the row's CMD_ID byte: the bit, or a vanilla CMD_ID number
    input_commands::Command cmd;       // read in place by the game: a Move never moves (unique_ptr)
    PlayerState states[kPlayerSlots];
    uint32_t tick = 0;
    uintptr_t bank_failed_for = 0;     // the player object the LMT load failed for (reported once)
    motion_registry::Handle motion_set = -1;   // <lmt path> without bank=: the registry set (a fixed bank is reserved instead)
    int entries = 0;                   // readout
    int scripts = 0;                   // overlays: synthesised scripts installed on the vanilla motion (readout)
    bool merge_warned = false;         // overlays: a refused merge was logged

    const xmlmove::Stage& stage() const { return def.stages[0]; }

    PlayerState& state_for(uintptr_t p) {           // kPlayerSlots slots, least-recently-seen eviction (design.md 5b)
        ++tick;
        for (PlayerState& s : states) if (s.player == p) { s.last_seen = tick; return s; }
        PlayerState* victim = &states[0];
        for (PlayerState& s : states) {
            if (s.player == 0) { victim = &s; break; }
            if (s.last_seen < victim->last_seen) victim = &s;
        }
        *victim = PlayerState{};
        victim->player = p;
        victim->last_seen = tick;
        return *victim;
    }
};

std::vector<std::unique_ptr<Move>>& moves() { static std::vector<std::unique_ptr<Move>> v; return v; }
// files whose character= isn't registered yet (paths): loaded when it is (on_character_added)
std::vector<std::string>& waiting() { static std::vector<std::string> v; return v; }

// A <command> defined for sharing (a <commands> file, or a move file's second and later <command>s): its own flag bit,
// always on while the mod is; its predicate can only be the stick test with the command's own side_angle.
struct SharedCommand {
    xmlmove::Command def;
    int character = -1;
    int bit = -1;
    input_commands::Command cmd;
    std::string source;
};
std::vector<std::unique_ptr<SharedCommand>>& shared_commands() { static std::vector<std::unique_ptr<SharedCommand>> v; return v; }

// The character's own shared command, else one of a character up its parent chain (whose moves it runs too).
SharedCommand* find_shared(int character, const std::string& name) {
    for (int c = character, depth = 0; c >= 0 && depth < player_types::kMaxCharacters; c = player_types::parent(c), ++depth)
        for (auto& sc : shared_commands()) if (sc->character == c && sc->def.name == name) return sc.get();
    return nullptr;
}

bool shared_predicate(uintptr_t pl, void* ctx);   // below

// a move by its registry key (move_key) and id: own-table characters' ids are their own, so ids repeat across keys
Move* find_move(int key, uint32_t id) {
    for (auto& m : moves()) if (m->def.id == id && move_key(m->def.character) == key) return m.get();
    return nullptr;
}
Move* find_move_for(uintptr_t pl, uint32_t id) {   // the move a player's attack id means
    const int character = player_types::of(pl);
    return character >= 0 ? find_move(move_key(character), id) : nullptr;
}
Move* find_overlay(const std::string& source) {    // overlays share vanilla ids: a reload finds them by file
    for (auto& m : moves()) if (m->def.overlay && _stricmp(m->def.source.c_str(), source.c_str()) == 0) return m.get();
    return nullptr;
}
bool covers(const Move& m, uint32_t id) {           // an overlay's id or one of its extra ids
    return m.def.id == id || std::find(m.def.extra_ids.begin(), m.def.extra_ids.end(), id) != m.def.extra_ids.end();
}
Move* find_move_by_name(const std::string& name) {
    for (auto& m : moves()) if (m->def.name == name) return m.get();
    return nullptr;
}

// readout counters
int g_suppressed = 0;
char g_last_event[160] = "";

void note(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(g_last_event, sizeof g_last_event, fmt, ap);
    va_end(ap);
    spdlog::info("MoveDef: {}", g_last_event);
}

// ---- the row ---------------------------------------------------------------------------------------------------
kAtckDefTbl* row_of(const Move& m) {
    if (own_table(m.def.character)) return (kAtckDefTbl*)player_classes::row(move_key(m.def.character), m.row_marker);
    return MoveTable::row(base_of(m.def.character), m.row_marker);
}

void apply_row(Move& m) {
    kAtckDefTbl* row = row_of(m);
    if (!row) return;
    const bool on = mod_enabled && m.enabled;
    row->command.buffer = (m.cmd_id & 0xFF) | (on ? 0u : 0x100u);     // byte 1 = 1 keeps the row unmatchable
}

// ---- direction and slots ---------------------------------------------------------------------------------------
const xmlmove::Slot* slot_for(const xmlmove::Stage& st, int dir) {
    for (const xmlmove::Slot& s : st.slots) if (s.dir == dir) return &s;
    return nullptr;
}

bool has_slot(const xmlmove::Stage& st, int dir) { return slot_for(st, dir) != nullptr; }

// The motion word of block `block` of the move's own LMT for this player: from the registry, or in the fixed bank.
int own_motion(const Move& m, uintptr_t pl, int block) {
    if (m.motion_set >= 0) return motion_registry::word(m.motion_set, pl, block);
    return m.def.lmt.bank >= 0 ? (m.def.lmt.bank << 8) | (block & 0xFF) : -1;
}

// The motion word for `dir`: the stage's <slot> block of the move's LMT, else its block=, else its motion=; -1 none.
int motion_for(const Move& m, uintptr_t pl, int dir) {
    const xmlmove::Stage& st = m.stage();
    for (const xmlmove::Slot& s : st.slots) if (s.dir == dir) return own_motion(m, pl, s.block);
    if (st.block >= 0) return own_motion(m, pl, st.block);
    return st.motion;
}

// "auto" for a registry LMT, else the fixed bank (log lines)
std::string bank_text(const Move& m) { return m.motion_set >= 0 ? std::string("auto") : std::to_string(m.def.lmt.bank); }

// The LMT's place: a registry set for <lmt path> alone, a reservation for a fixed bank= (so the registry keeps out).
void register_lmt(Move& m) {
    if (m.def.overlay || m.def.lmt.path.empty()) return;
    const std::string owner = "MoveDef " + m.def.name;
    if (m.def.lmt.bank >= 0) { motion_registry::reserve(owner.c_str(), base_of(m.def.character), m.def.lmt.bank); return; }
    motion_registry::SetDesc d;
    d.owner = owner;
    d.body[base_of(m.def.character)] = m.def.lmt.path;   // the registry places per base: every player of the base gets it
    d.coat[base_of(m.def.character)] = m.def.lmt.coat;   // "" = none: the coat keeps its pose on these blocks
    m.motion_set = motion_registry::add(d);
}

// The stick relative to the facing: left / right beyond `side_angle` off the facing axis, else forward / back.
void stick_dirs(uintptr_t pl, float side_angle, int order[4]) {
    const float yaw = at<float>(pl, pl::mAnlgRadian);
    const glm::vec3 stick(std::sin(yaw), 0.0f, std::cos(yaw));
    const float across = glm::dot(stick, wmat_row(pl, 0));
    const float along  = glm::dot(stick, wmat_row(pl, 2));
    const bool sideways = std::fabs(across) >= std::cos(glm::radians(side_angle));
    const int side = across >= 0.0f ? xmlmove::RIGHT : xmlmove::LEFT;
    const int line = along >= 0.0f ? xmlmove::FORWARD : xmlmove::BACK;
    if (sideways) { order[0] = side; order[1] = line; }
    else          { order[0] = line; order[1] = side; }
    order[2] = order[1] == xmlmove::RIGHT || order[0] == xmlmove::RIGHT ? xmlmove::LEFT : xmlmove::RIGHT;
    order[3] = order[1] == xmlmove::FORWARD || order[0] == xmlmove::FORWARD ? xmlmove::BACK : xmlmove::FORWARD;
}

// Pick the direction (and its unit vector) the stage will play: by the stick or the facing, among the slots it has.
// A stage without slots plays its motion= facing forward.
int resolve_dir(const Move& m, uintptr_t pl, glm::vec3& out) {
    const xmlmove::Stage& st = m.stage();
    int dir = xmlmove::FORWARD;
    if (!st.slots.empty() && st.launch.direction == "vertical") {   // Gerb's vertical row: up on the ground, down in the air
        dir = (at<uint32_t>(pl, pl::mActStat) & 0x2) ? xmlmove::DOWN : xmlmove::UP;
        if (!has_slot(st, dir)) dir = st.slots[0].dir;
    } else if (!st.slots.empty()) {
        int order[4] = { xmlmove::FORWARD, xmlmove::RIGHT, xmlmove::LEFT, xmlmove::BACK };
        if (st.launch.direction == "stick" && at<int>(pl, pl::mAnlgPow) != 0) stick_dirs(pl, st.launch.side_angle, order);
        dir = -1;
        for (int d : order) if (has_slot(st, d)) { dir = d; break; }
        if (dir < 0) dir = st.slots[0].dir;              // only up / down slots: take the first
    }
    switch (dir) {
    case xmlmove::RIGHT:   out =  wmat_row(pl, 0); break;
    case xmlmove::LEFT:    out = -wmat_row(pl, 0); break;
    case xmlmove::BACK:    out = -wmat_row(pl, 2); break;
    case xmlmove::UP:      out = glm::vec3(0.0f,  1.0f, 0.0f); break;
    case xmlmove::DOWN:    out = glm::vec3(0.0f, -1.0f, 0.0f); break;
    default:               out =  wmat_row(pl, 2); break;
    }
    return dir;
}

bool stick_sideways(uintptr_t pl, float side_angle) {
    if (at<int>(pl, pl::mAnlgPow) == 0) return false;
    const float yaw = at<float>(pl, pl::mAnlgRadian);
    const glm::vec3 stick(std::sin(yaw), 0.0f, std::cos(yaw));
    return std::fabs(glm::dot(stick, wmat_row(pl, 0))) >= std::cos(glm::radians(side_angle));
}

bool shared_predicate(uintptr_t pl, void* ctx) {
    const SharedCommand& c = *(SharedCommand*)ctx;
    if (!player_types::runs_on(c.character, character_of(pl))) return false;   // the bit is per base: not this character's
    if (c.def.predicate == "stick_sideways") return stick_sideways(pl, c.def.side_angle);
    return true;
}

// The command's per-tick predicate: the named check plus the <air_jump> budget.
bool can_start(Move& m, uintptr_t pl) {
    const xmlmove::Stage& st = m.stage();
    PlayerState& s = m.state_for(pl);
    if (at<uint32_t>(pl, pl::mActStat) & 0x1) s.used = 0;                        // standing: a new airtime
    if (st.air_jump.per_air > 0 && s.used >= st.air_jump.per_air) return false;
    if (st.air_jump.required) {
        const uintptr_t tbl = at<uintptr_t>(pl, pl::mpActDataTbl);               // kActionData: +0 wJumpCnt
        if (tbl && at<char>(pl, pl::mWJumpCnt) >= at<char>(tbl, 0)) return false;
    }
    if (m.def.command.predicate == "stick_sideways") return stick_sideways(pl, st.launch.side_angle);
    return true;
}

bool runs_on_player(const Move& m, uintptr_t pl) { return player_types::runs_on(m.def.character, character_of(pl)); }

bool predicate_thunk(uintptr_t pl, void* ctx) { return runs_on_player(*(Move*)ctx, pl) && can_start(*(Move*)ctx, pl); }

// The move registry's per-player gate on the row: characters on one base share its table, so the row of one character's
// move is locked for the other characters' players (sdk/MoveRegistry.hpp).
bool __stdcall move_gate(uintptr_t pl, void* ctx) { return runs_on_player(*(Move*)ctx, pl); }

// the steps of the command the row's <input> names: the move's own, or a shared one
const std::vector<xmlmove::CommandStep>* input_steps(const Move& m) {
    const std::string& c = m.def.table.command;
    if (m.def.command.present && (c.empty() || c == m.def.command.name)) return &m.def.command.steps;
    if (const SharedCommand* sc = find_shared(m.def.character, c)) return &sc->def.steps;
    return nullptr;
}

bool command_uses(const Move& m, uint32_t btn) {
    const std::vector<xmlmove::CommandStep>* steps = input_steps(m);
    if (!steps) return false;
    for (const xmlmove::CommandStep& s : *steps) if (s.type == 1 && (s.btn & btn)) return true;
    return false;
}

uint32_t input_condition(const Move& m) {
    const std::string& c = m.def.table.command;
    if (m.def.command.present && (c.empty() || c == m.def.command.name)) return m.def.command.condition;
    if (const SharedCommand* sc = find_shared(m.def.character, c)) return sc->def.condition;
    return 0;
}

uint32_t condition_mask(uint32_t cnd) {       // CND_TYPE -> the mBtnOn bit it tests
    switch (cnd) { case 1: return 0x10; case 2: return 0x200; case 3: return 0x400; default: return 0; }
}

// ---- the air hike steps aside ----------------------------------------------------------------------------------
// Hook on uPlayer::checkWJumpBegin 0x803880 (the base both characters' overrides call after their own checks): return 0
// when this tick's jump press belongs to an XML move (its command uses the jump button, its condition holds, its
// predicate passes, its row could match where the player is), so checkAtck, which runs after it, can take the row.
bool __stdcall suppress_air_hike(uintptr_t pl) {
    if (!mod_enabled || !pl) return false;
    if (!(at<uint32_t>(pl, pl::mBtnTrg) & 0x4)) return false;
    const uint32_t on = at<uint32_t>(pl, pl::mBtnOn);
    const int character = character_of(pl);
    for (auto& up : moves()) {
        Move& m = *up;
        if (!m.enabled || !player_types::runs_on(m.def.character, character) || !m.stage().air_jump.suppress_air_hike) continue;
        if (!command_uses(m, 0x4)) continue;
        const uint32_t mask = condition_mask(input_condition(m));
        if (mask && !(on & mask)) continue;
        const uint32_t stat = at<uint32_t>(pl, pl::mActStat);
        if (m.def.table.air == 2 && !(stat & 0x2)) continue;      // an air row while on the ground: not ours
        if (m.def.table.air == 1 && !(stat & 0x1)) continue;
        if (!can_start(m, pl)) continue;
        ++g_suppressed;
        // updateMotCancel (top of the tick) has already latched this press as the C_JUMP reserve; it is ours
        at<bool>(pl, pl::mMotCnclJumpReserve) = false;
        return true;
    }
    return false;
}

static bool s_suppress = false;

// 6 prologue bytes of 0x803880 (`push ebp; mov ebp, esp; and esp, -8`), re-executed when the air hike may run.
naked void detour_wjump_check() {
    _asm {
        pushad
        push ecx                        // this
        call suppress_air_hike          // __stdcall: pops its argument, result in al
        mov byte ptr [s_suppress], al
        popad
        cmp byte ptr [s_suppress], 0
        je original
        xor al, al                      // no air hike this tick
        ret
    original:
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF8
        jmp dword ptr [jmp_ret_wjump]
    }
}

// ---- the .ctn script, the gate, the press ------------------------------------------------------------------
float first_cancel_frame(const xmlmove::Stage& st) { return st.cancels.empty() ? -1.0f : st.cancels.front().frame; }

bool gate_open(const xmlmove::Stage& st, uintptr_t pl) {
    const float f = first_cancel_frame(st);
    return f >= 0.0f && at<float>(pl, pl::mMotionFrame0) >= f;
}

// Cleared by setActionAtck; uPlayer::main evaluates no cancel of any kind while it is off (design.md 5b).
void open_cancel_gate(const xmlmove::Stage& st, uintptr_t pl) {
    if (gate_open(st, pl)) at<bool>(pl, pl::mIsCancelCheckEnable) = true;
}

// A cancel command's six bytes (contact set 1, sdk/CtnScript cancels()): C_COMMAND .. C_ALL each in byte c - 2 with its
// mode; the three normals share byte 0 (low nibble = which), so one command holds one normal: the highest named.
void cancel_bytes(const xmlmove::Cancel& c, uint8_t info[6]) {
    for (int i = 0; i < 6; ++i) info[i] = 0;
    static const int kAll[] = { C_NORM0, C_COMMAND, C_JUMP, C_CHOUHATSU, C_GUN, C_ALL };
    int top = -1;
    auto put = [&](int cat) {
        if (cat >= C_NORM0 && cat <= C_NORM2) { if (cat > top) { top = cat; info[0] = (uint8_t)(c.mode | cat); } }
        else if (cat > C_NORM2 && cat <= C_ALL) info[cat - 2] = (uint8_t)c.mode;
    };
    if (c.categories.empty()) for (int cat : kAll) put(cat);
    else for (int cat : c.categories) put(cat);
}
template <class S> void emit_cancel(S& sc, const xmlmove::Cancel& c) {   // one command (overlays: merged with the game's)
    uint8_t info[6];
    cancel_bytes(c, info);
    sc.contact(ctn::CONTACT_CANCEL, info);
}
template <class S> void emit_trigger(S& sc, const xmlmove::Trigger& t) {
    uint8_t info[6] = { 0, 0, 0, 0, 0, 0 };     // set 0: atck, free2, camVib, free1, free0, padVib; a zero byte changes nothing
    info[t.byte] = t.value;
    sc.contact(ctn::CONTACT_MOVE, info);
}

// <stage lockon_turn="deg">: uPlayer::setLockOnTargetAngle (vtable slot 173, 0x820BD0, thiscall, retn 18h) as SE's
// attack starts call it (uPlayerSE::setBasicLandAction, Vergil's combos: (1, 0, 0, 0, 0.419 rad, 0)): the facing turns
// toward the lock-on target, or the stick without one, at that speed per frame (cRotateCtrl::request(target, speed):
// in the game a stick held sideways turned Vergil's combo A4 144 degrees, 2026-12-04).
void lockon_turn(uintptr_t pl, float degrees) {
    using Fn = void*(__fastcall*)(uintptr_t, void*, int, int, int, int, float, int);
    const Fn fn = (Fn)(*(const uintptr_t* const*)pl)[173];
    fn(pl, nullptr, 1, 0, 0, 0, degrees * 0.0174532925f, 0);
}
// Ours (the user, 2026-12-05: the reversal is "kinda frame perfect", "make it slightly looser"): the game turns once,
// on the move's first tick, so lock-on had to be released and the stick flicked by then; a stage with lockon_turn
// asks again on its next kTurnGraceTicks ticks, so a release or flick that comes a little late still aims the move.
constexpr int kTurnGraceTicks = 3;

// <speed from= to= value=>: the stage's motion plays at `value` while its frame is in a range, else at the stage's
// speed (SE's group-2 bits 0x15 / 0x16, re-derived every tick there too). uModel::MotionArray[0].mSpeed (+0x354) of
// the body and the coat (ThirdPersonAim's strafe uses the same field).
constexpr uintptr_t kModelSlot0Speed = 0x330 + 0x24;
void drive_speed(const xmlmove::Stage& st, uintptr_t pl) {
    const float frame = at<float>(pl, pl::mMotionFrame0);
    float want = st.speed;
    for (const xmlmove::SpeedRange& r : st.speeds) {
        if (r.from > frame) break;
        if (frame < r.to) want = r.value;
    }
    if (at<float>(pl, kModelSlot0Speed) == want) return;
    at<float>(pl, kModelSlot0Speed) = want;
    if (const uintptr_t coat = at<uintptr_t>(pl, 0x20C4)) at<float>(coat, kModelSlot0Speed) = want;   // uPlayer::mpCoatMdl
}

// First tick after the motion request: replace the borrowed script with one built from the stage's <cancel>s.
// The script writes contact sets into a buffer the game reads once a tick (uPlayer::updateContactInfoSub 0x7AB770), so
// two set-1 commands in one tick keep only the last: a frame's <cancel>s are merged into one command (each category's
// byte carries its own mode). The three normals share byte 0, and a byte whose low nibble is n first clears entries
// 0..n-1 of its cancelNoTbl row (0xC7781C): writing C_NORM1 shuts C_NORM0, C_NORM2 shuts both. So the highest normal
// written goes in that command, and each normal below it that should be open (or was named) gets its own command
// kNextTickFrames later, highest first (a tick can pass more than one motion frame: the game's turbo speed is 1.2, SE
// motion speeds go to 1.3): the windows end up as the file says (SE's windows are independent bits: Vergil's
// combos lost C_NORM0 when C_NORM1 opened, then C_NORM1 itself when the restore shared its tick, 2026-12-04).
// A stage that names C_NORM1 or C_NORM2 has its normal windows driven directly (drive_normals), not through the
// script: the script's byte 0 holds one normal, and writing a higher one shuts the lower (see arm_script), so two open
// normals always had a gap of a tick or two (SE Vergil's air combo: a press in the gap started combo A1 again instead
// of A3, 2026-12-04). Stages using C_NORM0 alone keep the script path.
bool direct_normals(const xmlmove::Stage& st) {
    for (const xmlmove::Cancel& c : st.cancels)
        for (int cat : c.categories) if (cat == C_NORM1 || cat == C_NORM2) return true;
    return false;
}

// Every tick of such a stage: each normal's mMotCncl[k].mStat (+0x30C0 + k * 0x2C, +4; 1 buffer, 2 open) as the stage's
// <cancel>s at or before the motion frame leave it, the way SE re-derives its windows every tick; closing also drops a
// buffered press (+8, as updateContactInfoSub's close does). Written only when it changes, so a buffered press stays.
void drive_normals(const xmlmove::Stage& st, uintptr_t pl) {
    const float frame = at<float>(pl, pl::mMotionFrame0);
    uint8_t want[3] = { 0, 0, 0 };
    for (const xmlmove::Cancel& c : st.cancels) {
        if (c.frame > frame) break;                 // sorted by frame
        const uint8_t s = c.mode == ctn::CANCEL_OPEN ? 2 : c.mode == ctn::CANCEL_RESERVE ? 1 : 0;
        if (c.categories.empty()) want[C_NORM0] = s;
        for (int cat : c.categories) if (cat >= C_NORM0 && cat <= C_NORM2) want[cat] = s;
    }
    for (int k = C_NORM0; k <= C_NORM2; ++k) {
        const uintptr_t w = pl + 0x30C0 + 0x2C * k;
        if (at<uint32_t>(w, 4) == want[k]) continue;
        at<uint32_t>(w, 4) = want[k];
        if (!want[k]) at<uint8_t>(w, 8) = 0;
    }
}

constexpr float kNextTickFrames = 2.0f;
void arm_script(const xmlmove::Stage& st, PlayerState& s, uintptr_t pl) {
    if (s.script_set) return;
    s.script_set = true;
    if (st.cancels.empty() && st.triggers.empty()) return;
    struct Cmd { float frame; uint8_t set; uint8_t info[6]; };
    std::vector<Cmd> cmds;
    uint8_t windows[8] = {};             // each window's state as the script leaves it: 0 closed, else the mode
    static const int kAll[] = { C_NORM0, C_COMMAND, C_JUMP, C_CHOUHATSU, C_GUN, C_ALL };
    const bool direct = direct_normals(st);
    for (size_t i = 0; i < st.cancels.size();) {
        const float frame = st.cancels[i].frame;
        uint8_t mode[8] = {};            // the mode named at this frame (0 = not named)
        for (; i < st.cancels.size() && st.cancels[i].frame == frame; ++i) {
            const xmlmove::Cancel& c = st.cancels[i];
            auto name = [&](int cat) { if (cat >= 0 && cat < 8) { mode[cat] = (uint8_t)c.mode; windows[cat] = c.mode == ctn::CANCEL_CLOSE ? 0 : (uint8_t)c.mode; } };
            if (c.categories.empty()) for (int cat : kAll) name(cat);
            else for (int cat : c.categories) name(cat);
        }
        Cmd first{ frame, ctn::CONTACT_CANCEL, {} };
        for (int cat = C_COMMAND; cat <= C_ALL; ++cat) first.info[cat - 2] = mode[cat];
        if (direct) { cmds.push_back(first); continue; }   // the normals: drive_normals
        int top = -1;
        for (int k = C_NORM2; k >= C_NORM0 && top < 0; --k) if (mode[k]) top = k;
        float next = frame;
        for (int k = top; k >= C_NORM0; --k) {
            const uint8_t m = k == top || mode[k] ? mode[k] : windows[k];
            if (!m) continue;
            if (k == top) { first.info[0] = (uint8_t)(m | k); continue; }
            next += kNextTickFrames;
            Cmd more{ next, ctn::CONTACT_CANCEL, {} };
            more.info[0] = (uint8_t)(m | k);
            cmds.push_back(more);
        }
        cmds.push_back(first);
    }
    for (const xmlmove::Trigger& t : st.triggers) {
        Cmd c{ t.frame, ctn::CONTACT_MOVE, {} };
        c.info[t.byte] = t.value;          // set 0: atck, free2, camVib, free1, free0, padVib; a zero byte changes nothing
        cmds.push_back(c);
    }
    std::stable_sort(cmds.begin(), cmds.end(), [](const Cmd& a, const Cmd& b) { return a.frame < b.frame; });
    auto& sc = s.script;
    sc.reset();
    float cur = -1.0f;
    for (const Cmd& c : cmds) {
        if (c.frame != cur) { sc.wait(c.frame); cur = c.frame; }
        sc.contact(c.set, c.info);
    }
    sc.end();
    devil4_sdk::install_ctn_script((void*)pl, sc.data());
}

// gate_open / arm_script above make the script's cancels usable; this makes the stage's <trigger> bytes readable:
// mMotCont is {atck, camVib, free0, free1, free2, padVib} in memory (+0x1D7C ..), the .ctn info order differs
uint8_t contact_value(uintptr_t pl, int info_index) {
    static const int kOffsetOf[6] = { 0, 4, 1, 3, 2, 5 };   // info index -> byte offset in mMotCont
    return info_index >= 0 && info_index < 6 ? at<uint8_t>(pl, 0x1D7C + kOffsetOf[info_index]) : 0;
}

// The press that started the move can outlive its tick (the pad reports slower than the game ticks) and
// updateMotCancel latches it as the C_JUMP reserve; until the button is released once, eat both.
void eat_held_press(const xmlmove::Stage& st, PlayerState& s, uintptr_t pl) {
    if (!s.jump_held || !st.eat_press) return;
    if (!(at<uint32_t>(pl, pl::mBtnOn) & st.eat_press)) { s.jump_held = false; return; }
    at<uint32_t>(pl, pl::mBtnTrg) &= ~st.eat_press;
    if (st.eat_press & 0x4) at<bool>(pl, pl::mMotCnclJumpReserve) = false;
}

// ---- the runtime timeline (<effect> / <se> / <kill_effect> / <finish_effect> / <shape> / <shape_stop>) ------------
// <shape on=>: the player's body, its face / coat model (uPlayer::mpFaceMdl / mpCoatMdl, members, not units), or the held
// weapon (a weapon unit is a uModel: its setup sets its own model and motion list, uPlWpBlueRose 0x831E40); null = none held
uintptr_t shape_model(int on, uintptr_t pl) {
    if (on == 3) return (uintptr_t)devil4_sdk::held_weapon((void*)pl);
    return on == 1 ? at<uintptr_t>(pl, 0x20C0) : on == 2 ? at<uintptr_t>(pl, 0x20C4) : pl;
}

// ---- the held weapon's motion (<lmt weapon=>, <weapon_motion>; 2026-12-04, RE in RE/player_move_pipeline.md "Weapon
// motions") ----------------------------------------------------------------------------------------------------------
// A weapon unit is a uModel with its own 16 motion banks (its setup puts motion\wpNNN\wpNNN in bank 0). Gilgamesh,
// Coyote-A and Lucifer take a motion from the player's code through a pending number (+0x13A0, -1 = none) that their main
// plays once, recording the body's motion (+0x13A4 = player cMotionCtrl[0].mMotionNo); with nothing pending they drop to
// their idle as soon as the body's motion differs from the recorded one (Gilgamesh 12, Coyote-A 6, Lucifer 0 / 1).
// Dante's attack code writes the pending number (0x7D0EE0 ... 0x7D7042). The other weapons play their motions from their
// own code (Blue Rose's shot, Ebony & Ivory, Pandora's +0x17B8 pair), so a motion is set on them directly.
constexpr uintptr_t fn_setMotionEx   = 0x009F9FD0;   // uModel::setMotionEx: eax motion, edx controller, xmm1 blend frames,
                                                     // xmm3 speed; stack this, start frame, attr; retn 0Ch
constexpr uintptr_t kModelMotionNo   = 0x334;        // uModel::MotionArray[0].mMotionNo (u16)
constexpr uintptr_t kWpPending       = 0x13A0;       // Gilgamesh / Coyote-A / Lucifer: the motion to play (-1 none)
constexpr uintptr_t kWpSeenBody      = 0x13A4;       // ... the body motion it was played with
constexpr uintptr_t kGilgaStart      = 0x13A8;       // Gilgamesh: the pending motion's start frame (float)
constexpr uintptr_t kGilgaLoop       = 0x13AD;       // Gilgamesh: 1 = looping (attr NONE), 0 = A_LOOP_OFF
constexpr uintptr_t kVtCoyoteAce     = 0x00BE9B08, kVtGilgamesh = 0x00BE9EF0, kVtLucifer = 0x00BEA128;
constexpr uint32_t  A_LOOP_OFF       = 0x4;
constexpr int kWeaponBankLast = 14, kWeaponBankFirst = 8;   // banks the move files' weapon LMTs use (weapons fill 0 and up)

void set_motion_ex(uintptr_t model, uint32_t motion, uint32_t attr, float start) {
    uintptr_t fn = fn_setMotionEx;
    const float blend = 0.0f, speed_ = 1.0f;
    __asm {
        pushad
        push attr
        push start
        push model
        mov eax, motion
        xor edx, edx
        movss xmm1, blend
        movss xmm3, speed_
        call fn
        popad
    }
}

bool takes_pending(uintptr_t wp) {
    const uintptr_t vt = at<uintptr_t>(wp, 0);
    return vt == kVtCoyoteAce || vt == kVtGilgamesh || vt == kVtLucifer;
}

// The weapon's class is `name` or derives from it ("" = any).
bool weapon_is(uintptr_t wp, const std::string& name) {
    if (name.empty()) return true;
    for (MtDTI* d = devil4_sdk::get_DTI((void*)wp); d; d = d->mp_parent)
        if (d->m_name && _stricmp(d->m_name, name.c_str()) == 0) return true;
    return false;
}

void weapon_play(PlayerState& s, uintptr_t wp, int word, float start, bool loop) {
    if (s.weapon_unit != wp) { s.weapon_unit = wp; s.weapon_prev = at<uint16_t>(wp, kModelMotionNo); }
    if (takes_pending(wp)) {
        at<int32_t>(wp, kWpPending) = word;
        if (at<uintptr_t>(wp, 0) == kVtGilgamesh) { at<float>(wp, kGilgaStart) = start; at<uint8_t>(wp, kGilgaLoop) = loop ? 1 : 0; }
    } else {
        set_motion_ex(wp, (uint32_t)word, loop ? 0u : A_LOOP_OFF, start);
    }
}

// Each distinct <lmt weapon=> file gets its own bank (14 down to 8), loaded into a weapon model the first time a move
// plays it there; a bank holding something else is left alone (reported once).
struct WeaponBank { std::string path; int bank; };
std::vector<WeaponBank>& weapon_banks() { static std::vector<WeaponBank> v; return v; }
struct WeaponLoad { uintptr_t weapon; int bank; uintptr_t rsrc; bool refused; };
std::vector<WeaponLoad>& weapon_loads() { static std::vector<WeaponLoad> v; return v; }

int weapon_bank_for(const std::string& path) {
    for (const WeaponBank& w : weapon_banks()) if (_stricmp(w.path.c_str(), path.c_str()) == 0) return w.bank;
    const int bank = kWeaponBankLast - (int)weapon_banks().size();
    if (bank < kWeaponBankFirst) return -1;
    weapon_banks().push_back({ path, bank });
    return bank;
}

bool ensure_weapon_bank(const Move& m, uintptr_t wp, int bank) {
    const uintptr_t existing = devil4_sdk::get_motion_bank((void*)wp, bank);
    WeaponLoad* entry = nullptr;
    for (WeaponLoad& w : weapon_loads()) if (w.weapon == wp && w.bank == bank) { entry = &w; break; }
    if (existing && entry && existing == entry->rsrc) return true;
    if (existing) {
        if (!entry) { weapon_loads().push_back({ wp, bank, 0, true }); entry = &weapon_loads().back(); }
        if (!entry->refused) {
            entry->refused = true;
            spdlog::warn("MoveDef: {}: bank {} of weapon {:#x} already holds another LMT; its weapon motion is skipped", m.def.name, bank, wp);
        }
        return false;
    }
    if (!lmt_file_exists(m.def.lmt.weapon)) { note("%s: nativePC\\%s.lmt not found", m.def.name.c_str(), m.def.lmt.weapon.c_str()); return false; }
    if (!devil4_sdk::load_motion_bank((void*)wp, m.def.lmt.weapon.c_str(), bank)) return false;
    const uintptr_t rsrc = devil4_sdk::get_motion_bank((void*)wp, bank);
    if (entry) *entry = { wp, bank, rsrc, false }; else weapon_loads().push_back({ wp, bank, rsrc, false });
    spdlog::info("MoveDef: {}: '{}' -> bank {} of weapon {:#x}", m.def.name, m.def.lmt.weapon, bank, wp);
    return true;
}

// Every tick of the stage: while the body plays the entry's block, the held weapon (of the file's weapon_class) plays the
// same block of the <lmt weapon=> file. The pending weapons' recorded body motion is kept in step meanwhile, so they don't
// drop to their idle under the move; once the body leaves the block (a cancel, a hand-off, the move's end) they do.
void drive_weapon(const Move& m, PlayerState& s, uintptr_t pl) {
    if (s.weapon_word < 0 || s.weapon_override) return;
    if ((int)at<uint32_t>(pl, pl::mMotionCtrl0No) != s.body_word) return;
    const uintptr_t wp = (uintptr_t)devil4_sdk::held_weapon((void*)pl);
    if (!wp || !weapon_is(wp, m.def.lmt.weapon_class)) return;
    if (!ensure_weapon_bank(m, wp, s.weapon_word >> 8)) return;
    if (!s.weapon_started) {
        weapon_play(s, wp, s.weapon_word, 0.0f, false);
        s.weapon_started = true;
    }
    if (takes_pending(wp) && at<int32_t>(wp, kWpPending) == -1) at<uint32_t>(wp, kWpSeenBody) = at<uint32_t>(pl, pl::mMotionCtrl0No);
}

void fire_weapon_motion(const Move& m, PlayerState& s, const xmlmove::FxEvent& e, uintptr_t pl) {
    const uintptr_t wp = (uintptr_t)devil4_sdk::held_weapon((void*)pl);
    if (!wp) return;
    const std::string& cls = e.weapon_block >= 0 && e.weapon_class.empty() ? m.def.lmt.weapon_class : e.weapon_class;
    if (!weapon_is(wp, cls)) return;
    int word = e.weapon_motion;
    if (e.weapon_block >= 0) {
        const int bank = m.def.lmt.weapon.empty() ? -1 : weapon_bank_for(m.def.lmt.weapon);
        if (bank < 0 || !ensure_weapon_bank(m, wp, bank)) return;
        word = (bank << 8) | e.weapon_block;
    }
    weapon_play(s, wp, word, e.start, e.loop);
    s.weapon_override = true;
    if (takes_pending(wp)) at<uint32_t>(wp, kWpSeenBody) = at<uint32_t>(pl, pl::mMotionCtrl0No);
}

// After every player tick: an entry that put a motion on a weapon and that the player has left (another attack, the body
// off the entry's block: a cancel, the end, a hand-off). A weapon that played nothing before (0xFFFF: Red Queen,
// Rebellion, Yamato, every weapon without motions of its own) goes back to nothing, so it doesn't keep the move's last
// pose; the pending weapons drop to their idle by themselves, and the others' own code sets their next motion.
void restore_weapons(uintptr_t pl) {
    const uint32_t atck = at<uint32_t>(pl, pl::mAtckId);
    const int body = (int)at<uint32_t>(pl, pl::mMotionCtrl0No);
    for (auto& up : moves()) {
        const Move& m = *up;
        for (PlayerState& s : up->states) {
            if (s.player != pl || !s.weapon_unit) continue;
            if (covers(m, atck) && (m.def.overlay || body == s.body_word)) continue;      // still in the entry
            const uintptr_t wp = s.weapon_unit;
            s.weapon_unit = 0;
            if (takes_pending(wp) || s.weapon_prev != 0xFFFF) continue;
            if ((uintptr_t)devil4_sdk::held_weapon((void*)pl) != wp) continue;           // put away: it may be gone
            set_motion_ex(wp, 0xFFFF, A_LOOP_OFF, 0.0f);
        }
    }
}

void fire_fx(const Move& m, PlayerState& s, const xmlmove::FxEvent& e, uintptr_t pl) {
    switch (e.kind) {
    case xmlmove::FxEvent::WEAPON_MOTION: fire_weapon_motion(m, s, e, pl); return;
    case xmlmove::FxEvent::SHAPE: {
        model_shape::List l;
        l.shw = e.shw;
        l.speed = e.speed;
        l.rate = e.rate;
        l.frame = e.start;
        l.loop = e.loop;
        l.hold = e.hold;
        std::string error;
        if (!model_shape::play(shape_model(e.on, pl), e.shape_list, l, error)) note("<shape %s>: %s", e.shw.c_str(), error.c_str());
        return;
    }
    case xmlmove::FxEvent::SHAPE_STOP: model_shape::stop(shape_model(e.on, pl), e.shape_list); return;
    case xmlmove::FxEvent::EFFECT: {
        void* parent = (void*)pl;
        if (e.joint == "weapon") { parent = devil4_sdk::held_weapon((void*)pl); if (!parent) return; }
        const uint32_t material = e.material == -2 ? devil4_sdk::ground_material((void*)pl) : (uint32_t)e.material;
        void* effect = nullptr;
        if (e.list >= 0) effect = devil4_sdk::effect_const(e.list, e.index, parent, (uint32_t)e.group, material, e.unit_line, (void*)pl);
        else             effect = devil4_sdk::effect_generator((char*)e.efl.c_str(), (void*)pl, (uint8_t)e.unit_line, (uint32_t)e.group, material);
        if (effect) devil4_sdk::register_effect(effect, (void*)pl, e.type, e.id);
        return;
    }
    case xmlmove::FxEvent::SE:     devil4_sdk::play_player_se((void*)pl, e.id); return;
    case xmlmove::FxEvent::KILL:   devil4_sdk::kill_effect((void*)pl, e.id); return;
    case xmlmove::FxEvent::FINISH: devil4_sdk::finish_effect((void*)pl, e.id); return;
    }
}

// Once per entry (or per loop with repeat="loop"), when the motion frame passes the event's frame: prev < frame <= cur.
// The first tick after the request has prev = -1, so events at or before the start frame fire then.
void run_fx(const Move& m, const xmlmove::Stage& st, PlayerState& s, uintptr_t pl) {
    if (st.fx.empty()) return;
    const uint32_t motion = at<uint32_t>(pl, pl::mMotionCtrl0No);
    const float cur = at<float>(pl, pl::mMotionFrame0);
    if (motion != s.fx_motion) { s.fx_motion = motion; s.fx_fired = 0; s.fx_prev = -1.0f; }
    if (cur < s.fx_prev) {                                            // the block looped: re-arm the looping events
        for (size_t i = 0; i < st.fx.size() && i < 64; ++i) if (st.fx[i].repeat) s.fx_fired &= ~(1ull << i);
        s.fx_prev = -1.0f;
    }
    for (size_t i = 0; i < st.fx.size() && i < 64; ++i) {
        const uint64_t bit = 1ull << i;
        if (s.fx_fired & bit) continue;
        if (s.fx_prev < st.fx[i].frame && st.fx[i].frame <= cur) { s.fx_fired |= bit; fire_fx(m, s, st.fx[i], pl); }
    }
    s.fx_prev = cur;
}

// ---- <shell>s ----------------------------------------------------------------------------------------------------
// One spawn per shell per entry: stage shells when the motion reaches their frame, launch shells at the launch. The
// direction's <slot damage_type_b=> overrides the shell's reaction (Gerb's launching up jump, slamming dive).
uint32_t g_entry_serial = 0;

void fire_shell(const Move& m, PlayerState& s, uintptr_t pl, size_t i) {
    s.shells_fired |= 1u << i;
    xmlmove::Shell d = m.stage().shells[i];
    if (const xmlmove::Slot* sl = slot_for(m.stage(), s.dir); sl && sl->damage_type_b >= 0) d.damage_type_b = sl->damage_type_b;
    if (!spawn_shell(d, pl, s.dir_vec, m.def.id, s.entry_serial)) note("%s: <shell> %u did not spawn", m.def.name.c_str(), (unsigned)i);
}

void run_shells(const Move& m, PlayerState& s, uintptr_t pl) {
    const std::vector<xmlmove::Shell>& shells = m.stage().shells;
    const float frame = at<float>(pl, pl::mMotionFrame0);
    for (size_t i = 0; i < shells.size() && i < 32; ++i)
        if (!shells[i].in_launch && !(s.shells_fired & (1u << i)) && frame >= shells[i].frame) fire_shell(m, s, pl, i);
}

void launch_shells(const Move& m, PlayerState& s, uintptr_t pl) {
    const std::vector<xmlmove::Shell>& shells = m.stage().shells;
    for (size_t i = 0; i < shells.size() && i < 32; ++i)
        if (shells[i].in_launch && !(s.shells_fired & (1u << i))) fire_shell(m, s, pl, i);
}

// ---- stage transitions (<next>) --------------------------------------------------------------------------------
// <next hit="true">: the player's attack has hit. Each base's hitMessage (Dante 0x7BA2B0, vtable slot 37; Nero
// 0x7E6500) sets a byte its setActionUpperBdy clears, so it covers the current attack: Dante +0x14D95 (Trickster dash ->
// Mustang and Air Mustang read it), Nero +0xCD81. Both skip some of their own attack ids (Dante 8 / 9 / 38 / 41: only
// some hits; Nero 0x1C / 0x1D / 0x26 / 0x24 / 0x25 / 0x21 / 0x29 / 9-0x1A), which a class's own ids share.
bool attack_hit(uintptr_t pl, int character) {
    if (!player_types::has_base_object(pl)) return own_object::attack_hit(pl);   // an own object keeps it (sdk/OwnObject)
    return at<uint8_t>(pl, base_of(character) == player_types::kNero ? 0xCD81 : 0x14D95) != 0;
}

bool check_wall(uintptr_t pl);

bool next_fires(const xmlmove::Next& n, const PlayerState& s, uintptr_t pl) {
    if (n.always) return true;
    const MtVector3& vel = at<MtVector3>(pl, pl::mVel);
    if (n.motion_end && !at<bool>(pl, pl::mMotionFrameEnd0)) return false;
    if (n.landing) {
        const uintptr_t coll = at<uintptr_t>(pl, pl::mCollMgr);
        if (!(vel.y <= 0.0f && coll && at<bool>(coll, 0x1C))) return false;
    }
    if (n.frame >= 0.0f && at<float>(pl, pl::mMotionFrame0) < n.frame) return false;
    if (n.ticks >= 0 && s.stage_ticks < n.ticks) return false;
    if (n.byte >= 0 && contact_value(pl, n.byte) != (uint8_t)n.value) return false;
    if (n.button && (n.presses > 0 || n.presses_below > 0)) {   // at least / fewer than N presses in the last `within` ticks
        const int count = presses_within(pl, idle_index(n.button), n.within);
        if (n.presses > 0 && count < n.presses) return false;
        if (n.presses_below > 0 && count >= n.presses_below) return false;
    } else if (n.button && n.idle >= 0) {               // the mash stopped: no press of that button for `idle` ticks
        const int i = idle_index(n.button);
        if (i < 0 || s.idle[i] < n.idle) return false;
    } else if (n.button) {
        const uint32_t word = n.held ? at<uint32_t>(pl, pl::mBtnOn) : at<uint32_t>(pl, pl::mBtnTrg);
        if (!(word & n.button)) return false;
        if (n.held_since && (s.released & n.button)) return false;   // let go since the move started: never again
    }
    if (n.stick_neutral && at<int>(pl, pl::mAnlgPow) != 0) return false;
    if (n.wall && !check_wall(pl)) return false;
    if (n.hit && !attack_hit(pl, character_of(pl))) return false;
    return n.frame >= 0.0f || n.ticks >= 0 || n.motion_end || n.landing || n.byte >= 0 || n.button || n.hit || n.wall ||
           n.presses > 0 || n.presses_below > 0;   // no condition = never
}

// Returns true when the stage ended (the caller returns at once). "exit" leaves through the neutral transition; a move
// name hands off the Stinger way: setActionAtck(id, both halves) then that move's state function this same tick.
bool run_nexts(Move& m, uintptr_t pl);

// ---- the LMT bank, per player object ---------------------------------------------------------------------------
// The bank is ready only when it holds the LMT this move loaded: a bank another mod filled first (Gerb's, the wall
// run's, a second XML move's) would play that file's blocks under our slot numbers (a six-block file asked for slot 8
// wedges the motion controller: T-pose, frames stuck). Such a conflict is reported once and the move refuses.
bool ready(Move& m, uintptr_t pl) {
    if (m.motion_set >= 0) return motion_registry::ready(m.motion_set, pl);   // installs the player's banks when needed
    if (m.def.lmt.bank < 0) return true;
    const uintptr_t existing = devil4_sdk::get_motion_bank((void*)pl, m.def.lmt.bank);
    PlayerState& s = m.state_for(pl);
    return existing != 0 && existing == s.bank_rsrc;
}

// Another loaded move of this character put `existing` into the same bank from the same file (a move and its hand-off
// finisher share one LMT): the bank is ours too.
bool loaded_by_same_file(const Move& m, uintptr_t pl, uintptr_t existing) {
    for (const auto& up : moves()) {
        const Move& o = *up;
        if (&o == &m || o.def.character != m.def.character || o.def.lmt.bank != m.def.lmt.bank) continue;
        if (_stricmp(o.def.lmt.path.c_str(), m.def.lmt.path.c_str()) != 0) continue;
        for (const PlayerState& os : o.states) if (os.player == pl && os.bank_rsrc == existing) return true;
    }
    return false;
}

void ensure_bank(Move& m, uintptr_t pl) {
    if (m.motion_set >= 0) return;          // the registry installs in ready(), from the player's own tick (never from on_frame)
    const xmlmove::Lmt& l = m.def.lmt;
    if (!pl || l.bank < 10 || l.bank > 14 || l.path.empty()) return;     // 0-9 are setup banks, 15 Nero's Buster bank
    if (m.bank_failed_for == pl) return;
    PlayerState& s = m.state_for(pl);
    const uintptr_t existing = devil4_sdk::get_motion_bank((void*)pl, l.bank);
    if (existing != 0) {
        if (existing == s.bank_rsrc) return;                            // ours
        if (loaded_by_same_file(m, pl, existing)) { s.bank_rsrc = existing; s.bank_conflict = false; return; }
        if (!s.bank_conflict) {
            s.bank_conflict = true;
            spdlog::warn("MoveDef: {}: bank {} of player {:#x} already holds another LMT ({:#x}): another mod's (Gerb / WallRun / "
                         "another XML move)? pick a free bank in <lmt bank=>; the move refuses to start", m.def.name, l.bank, pl, existing);
        }
        return;
    }
    if (!lmt_file_exists(l.path)) {
        spdlog::warn("MoveDef: {}: nativePC\\{}.lmt not found; the move refuses to start until it is", m.def.name, l.path);
        m.bank_failed_for = pl;
        return;
    }
    if (!devil4_sdk::load_motion_bank((void*)pl, l.path.c_str(), l.bank)) { m.bank_failed_for = pl; return; }
    s.bank_rsrc = devil4_sdk::get_motion_bank((void*)pl, l.bank);
    s.bank_conflict = false;
    spdlog::info("MoveDef: {}: '{}' -> bank {} of player {:#x} ({:#x})", m.def.name, l.path, l.bank, pl, s.bank_rsrc);
}

// ---- the state function ----------------------------------------------------------------------------------------
void run_stage(Move& m, uintptr_t pl);

bool run_nexts(Move& m, uintptr_t pl) {
    const xmlmove::Stage& st = m.stage();
    const PlayerState& s = m.state_for(pl);
    for (const xmlmove::Next& n : st.nexts) {
        if (!next_fires(n, s, pl)) continue;
        if (n.to == "exit") {
            note("%s: exit (<next>)", m.def.name.c_str());
            if (!(at<uint32_t>(pl, pl::mActStat) & 0x1) && (n.fall_interp >= 0.0f || n.fall_gravity_mode)) {
                // SE's attack falls (UpSwordJump, Rasen Tensho): their blend, the stage's own gravity kept
                const float g = n.fall_gravity_mode == 1 ? (s.gravity_set ? s.gravity : st.launch.gravity)
                              : n.fall_gravity_mode == 2 ? n.fall_gravity : 1000000.0f;
                fall_with(pl, n.fall_interp >= 0.0f ? n.fall_interp : 20.0f, g);
            } else {
                exit_move(pl);
            }
            return true;
        }
        Move* other = find_move_by_name(n.to);
        if (!other || other->def.character != m.def.character) {
            note("%s: <next to='%s'> names no loaded move of this character", m.def.name.c_str(), n.to.c_str());
            return false;
        }
        if (!other->enabled) continue;
        note("%s -> %s (hand-off)", m.def.name.c_str(), other->def.name.c_str());
        {   // the hold latches go on (Rapid Slash -> its dash -> Rasen Tensho)
            PlayerState& to = other->state_for(pl);
            to.released = s.released | ~at<uint32_t>(pl, pl::mBtnOn);
            to.handoff = true;
        }
        set_action_atck(pl, other->def.id, -1);           // mAtckId = other, phases zeroed, AST_ATCK, gate closed
        run_stage(*other, pl);                            // its entry this tick, as Stinger runs Million Stab's
        return true;
    }
    return false;
}

// The ground snap (mActLimit bit 0, `fall`; Vibed/RE/player_move_pipeline.md "Ground moves on uneven floor"): the
// attack action's table row has it off and every vanilla ground attack turns it on, so a stage started standing does
// the same, every tick, until a launch that rises (or sets status="jump") takes him off the ground. Without it a ground
// move kept its start height: over a slope or a step down he left the floor and the next ground test made him fall.
void snap_ground(const PlayerState& s, uintptr_t pl) {
    if (s.snap) at<uint32_t>(pl, pl::mActLimit) |= 1u;
}

// uPlayer::moveGround 0x7AEA60 (__userpurge: edi = the player, push yaw; retn 4): mVel.xz = mMoveVel along `yaw` on the
// floor's slope. SE's moveGround stops below 0.001 (DX9's doesn't).
void move_ground(uintptr_t pl, float yaw) {
    float& speed = at<float>(pl, pl::mMoveVel);
    if (speed < 0.001f) speed = 0.0f;
    const uintptr_t fn = 0x007AEA60;
    __asm {
        pushad
        mov edi, pl
        push yaw
        call fn
        popad
    }
}
// uPlayer::calcSpeedXZ 0x7ACAB0 (__userpurge: esi = the player, float yaw; retn 4): one tick of mAddSpd along `yaw`
void calc_speed_xz(uintptr_t pl, float yaw) {
    const uintptr_t fn = 0x007ACAB0;
    __asm {
        pushad
        mov esi, pl
        push yaw
        call fn
        popad
    }
}
// uPlayer::requestSetMotionAttribute 0x8213B0 (__usercall: ecx = the player, edi = the controller, si = the attribute)
void request_attr(uintptr_t pl, uint32_t attr) {
    const uintptr_t fn = 0x008213B0;
    __asm {
        pushad
        mov ecx, pl
        xor edi, edi
        mov esi, attr
        call fn
        popad
    }
}

// requestSetMotionAttribute's opposite (DX9 has none as a function): the lower layer's clear word +0x28C0 gets the
// bits, its set word +0x28BE loses them, the coats' copies (+0x2972 / +0x2974 with mpCoatMdl +0x20C0, +0x29AE / +0x29B0
// with +0x20C4) the same, as 0x8213B0 writes them the other way
void clear_attr(uintptr_t pl, uint32_t attr) {
    const uint16_t a = (uint16_t)attr;
    at<uint16_t>(pl, 0x28C0) |= a;   at<uint16_t>(pl, 0x28BE) &= (uint16_t)~a;
    if (at<uintptr_t>(pl, 0x20C0)) { at<uint16_t>(pl, 0x2974) |= a; at<uint16_t>(pl, 0x2972) &= (uint16_t)~a; }
    if (at<uintptr_t>(pl, 0x20C4)) { at<uint16_t>(pl, 0x29B0) |= a; at<uint16_t>(pl, 0x29AE) &= (uint16_t)~a; }
}

// the lock-on target's point (vtable slot 170 getLockOnTarget(1, 0, 0): cLockOnTarget +0x10), false = none
bool lockon_point(uintptr_t pl, float out[3]) {
    using Fn = uintptr_t(__fastcall*)(uintptr_t, void*, int, int, int);
    const uintptr_t t = ((Fn)(*(const uintptr_t* const*)pl)[170])(pl, nullptr, 1, 0, 0);
    if (!t || !*(const uintptr_t*)(t + 8)) return false;
    std::memcpy(out, (const void*)(t + 0x10), 12);
    return true;
}

// uPlayer::checkStingerWall 0x804C90 (eax = the player; al): a wall (channel 0x20000) 45 cm up, 100 cm ahead
bool check_wall(uintptr_t pl) {
    uint8_t r = 0;
    const uintptr_t fn = 0x00804C90;
    __asm {
        pushad
        mov eax, pl
        call fn
        mov r, al
        popad
    }
    return r != 0;
}

// The stinger jump off a ledge, as Dante's sub_7B8D90 starts it with his parameters: uPlayer::checkStingerJump 0x804020
// (eax = the player, push yaw = mRotate.mTarget; al) against FALLSTOP faces ahead, then mSJumpParam +0x1520 (valid,
// event 0, speeds +0x1524 / +0x1528 / +0x152C, yaw +0x1530, start point +0x1540), setAction(9) and moveActStingerJump
// 0x8227E0 (eax = the player) this tick. True = he jumped (action 9 took over). The yaw is his facing (mRotate.mNow
// +0x1710, what <ground> moves along without angle="target"), not Dante's mRotate.mTarget. It is read from memory again
// after the call: a float local can live in an xmm register across an __asm block, and checkStingerJump uses them (the
// jump took garbage angles, -4802 rad, and turned Vergil's Rapid Slash around at every ledge until 2026-12-05).
bool stinger_jump(const xmlmove::Stage& st, uintptr_t pl) {
    const uint32_t yaw_bits = at<uint32_t>(pl, 0x1710);
    uint8_t hit = 0;
    const uintptr_t check = 0x00804020;
    __asm {
        pushad
        mov eax, pl
        push yaw_bits
        call check
        mov hit, al
        popad
    }
    if (hit != 1) return false;
    at<uint32_t>(pl, 0x1530) = at<uint32_t>(pl, 0x1710);
    at<float>(pl, 0x1524) = st.stinger_xz;
    at<float>(pl, 0x1528) = st.stinger_y;
    at<float>(pl, 0x152C) = st.stinger_add;
    at<uint8_t>(pl, 0x1520) = 1;
    at<uint8_t>(pl, 0x1521) = 0;
    at<float>(pl, 0x1540) = at<float>(pl, 0x30);
    at<float>(pl, 0x1544) = at<float>(pl, 0x34);
    at<float>(pl, 0x1548) = at<float>(pl, 0x38);
    using SetAction = void(__fastcall*)(uintptr_t, void*, int);
    ((SetAction)(*(const uintptr_t* const*)pl)[101])(pl, nullptr, 9);
    const uintptr_t move = 0x008227E0;
    __asm {
        pushad
        mov eax, pl
        call move
        popad
    }
    return true;
}

// the stage's motion frame for its frame gates: 0 on the stage's first tick, whose frame is still the previous
// motion's (the stage's motion is only requested; the game applies it after the action runs). The stinger jump fired on
// Rapid Slash's first tick that way, before its start motion's frame 5.
float stage_frame(const PlayerState& s, uintptr_t pl) {
    return s.stage_ticks <= 1 ? 0.0f : at<float>(pl, pl::mMotionFrame0);
}

// the player's fall gravity, pl_param[94] (+0x1E9C, +376 = -1.5), what setActionFall's 1000000 stands for
float player_fall_gravity(uintptr_t pl) {
    const uintptr_t data = at<uintptr_t>(pl, 0x1E9C);
    return data ? *(const float*)(data + 376) : -1.5f;
}

// The stage's per-tick SE pieces besides <ground> / <drift>: the turn wait, the near-target attribute, the <gravity>
// events, the stinger jump. True = the stinger jump took over.
bool drive_stage_extras(const xmlmove::Stage& st, PlayerState& s, uintptr_t pl) {
    const float frame = stage_frame(s, pl);
    if (st.lockon_turn >= 0.0f && s.stage_ticks <= kTurnGraceTicks) lockon_turn(pl, st.lockon_turn);
    if (s.turn_wait) {
        if (!at<uint8_t>(pl, 0x1708)) {          // mRotate.mIsMove: the turn is done, the motion plays
            s.turn_wait = false;
            at<float>(pl, kModelSlot0Speed) = st.speed;
            if (const uintptr_t coat = at<uintptr_t>(pl, 0x20C4)) at<float>(coat, kModelSlot0Speed) = st.speed;
        } else {
            at<float>(pl, kModelSlot0Speed) = 0.0f;
            if (const uintptr_t coat = at<uintptr_t>(pl, 0x20C4)) at<float>(coat, kModelSlot0Speed) = 0.0f;
        }
    }
    if (st.near_dist > 0.0f) {
        float t[3];
        const float* p = &at<float>(pl, 0x30);
        const bool in_range = lockon_point(pl, t) && (t[0] - p[0]) * (t[0] - p[0]) + (t[2] - p[2]) * (t[2] - p[2]) < st.near_dist * st.near_dist;
        if (in_range) request_attr(pl, st.near_attr);
        else clear_attr(pl, st.near_attr);
    }
    for (size_t i = 0; i < st.gravities.size(); ++i) {
        if (frame < st.gravities[i].frame || (s.gravities_fired & (1u << i))) continue;
        s.gravities_fired |= 1u << i;
        s.gravity = st.gravities[i].fall ? player_fall_gravity(pl) : st.gravities[i].value;
        s.gravity_set = true;
    }
    for (size_t i = 0; i < st.statuses.size(); ++i) {    // <status>: SE setJumpStat(1) / setLandStat(1) from that frame
        if (frame < st.statuses[i].frame || (s.statuses_fired & (1u << i))) continue;
        s.statuses_fired |= 1u << i;
        uint32_t& stat = at<uint32_t>(pl, pl::mActStat);
        if (st.statuses[i].jump) {                       // air: AST_JUMP, no ground snap, mJump.moveAng = mRotate.mTarget
            at<uint32_t>(pl, pl::mActLimit) &= ~1u;
            stat = (stat & ~3u) | 2u;
            at<float>(pl, 0x16C0) = at<float>(pl, 0x170C);
            s.snap = false;
        } else {                                         // ground: AST_STAND, the snap on
            stat = (stat & ~3u) | 1u;
            at<uint32_t>(pl, pl::mActLimit) |= 1u;
            s.snap = true;
        }
    }
    if (st.stinger && frame >= st.stinger_from && (at<uint32_t>(pl, pl::mActStat) & 0x1) && stinger_jump(st, pl)) return true;
    return false;
}

// <ground> / <drift> in their frames, then the <attr>s reached (xmlmove::MoveRange)
void drive_moves(const xmlmove::Stage& st, PlayerState& s, uintptr_t pl) {
    const float frame = stage_frame(s, pl);
    for (const xmlmove::MoveRange& r : st.moves) {
        if (frame < r.from || frame >= r.to) continue;
        float& speed = at<float>(pl, pl::mMoveVel);
        if (r.speed >= 0.0f) speed = r.speed;
        speed *= r.mul;
        const float yaw = r.travel ? at<float>(pl, pl::mJumpMoveAng)    // mJump.moveAng (the way he is moving)
                                   : at<float>(pl, r.target ? 0x170C : 0x1710);   // mRotate.mTarget / mNow
        if (r.air) {
            calc_speed_xz(pl, yaw);
        } else {
            at<uint32_t>(pl, pl::mActLimit) |= 1u;
            move_ground(pl, yaw);
        }
    }
    for (size_t i = 0; i < st.attrs.size(); ++i) {
        if (frame < st.attrs[i].frame || (s.attrs_fired & (1u << i))) continue;
        s.attrs_fired |= 1u << i;
        request_attr(pl, st.attrs[i].attr);
    }
}

void run_stage(Move& m, uintptr_t pl) {
    const xmlmove::Stage& st = m.stage();
    const xmlmove::Launch& L = st.launch;
    int& phase = at<int>(pl, pl::mBdyActionLowerPhase);
    MtVector3& vel = at<MtVector3>(pl, pl::mVel);
    MtVector3& acc = at<MtVector3>(pl, pl::mAcc);
    PlayerState& s = m.state_for(pl);

    switch (phase) {
    case PHASE_ENTRY: {
        ++m.entries;
        ++s.used;
        if (s.handoff) s.handoff = false;                              // a hand-off: the hold latches came with it
        else s.released = ~at<uint32_t>(pl, pl::mBtnOn);               // started from its row: what's held now counts
        ensure_bank(m, pl);
        if (!ready(m, pl)) {
            if (m.motion_set >= 0)
                note("%s: nativePC\\%s.lmt isn't on player %p (%s; see the log): leaving",
                     m.def.name.c_str(), m.def.lmt.path.c_str(), (void*)pl, motion_registry::describe(m.motion_set, pl).c_str());
            else
                note("%s: bank %d of player %p is empty or holds another mod's LMT (nativePC\\%s.lmt missing, or the bank is taken: see the log): leaving",
                     m.def.name.c_str(), m.def.lmt.bank, (void*)pl, m.def.lmt.path.c_str());
            exit_move(pl);
            return;
        }
        glm::vec3 dv;
        const int dir = resolve_dir(m, pl, dv);
        const int motion = motion_for(m, pl, dir);
        if (motion < 0) {
            note("%s: no motion for direction %s (no <slot> and no motion=)", m.def.name.c_str(), xmlmove::dir_name(dir));
            devil4_sdk::neutral_air_transition((uPlayer_old*)pl);
            return;
        }
        s.dir = dir; s.dir_vec = dv;
        for (int& i : s.idle) i = 0;                                   // the starting press counts as a press
        if (st.stop || st.stop_vel) {
            vel.x = vel.y = vel.z = 0.0f; acc.x = acc.y = acc.z = 0.0f;
        }
        if (st.stop) {
            at<float>(pl, pl::mMoveVel) = 0.0f; at<float>(pl, pl::mMoveAcc) = 0.0f;
            clear_add_speed(pl);
        }
        if (L.present && L.face && dir != xmlmove::UP && dir != xmlmove::DOWN && (dir != xmlmove::BACK || L.face == 2))
            face(pl, yaw_of(dv));                                      // face="true": a back jump keeps facing (Gerb)
        if (st.air_jump.cost > 0) at<char>(pl, pl::mWJumpCnt) += (char)st.air_jump.cost;
        if (st.ctn_bank >= 0) devil4_sdk::borrow_ctn((void*)pl, (uint32_t)st.ctn_bank, (uint32_t)st.ctn_slot);
        request_motion(pl, motion, st.attr, st.interp, st.start, st.speed);
        if (st.lockon_turn >= 0.0f) lockon_turn(pl, st.lockon_turn);
        s.turn_wait = st.wait_turn && at<uint8_t>(pl, 0x1708) != 0;     // mRotate.mIsMove: hold the motion until it ends
        {   // the held weapon mirrors the block of the move's own LMT (<lmt weapon=>): drive_weapon from the next tick
            const xmlmove::Slot* sl = slot_for(st, dir);
            const int block = sl ? sl->block : st.block;
            const int wbank = !m.def.lmt.weapon.empty() && block >= 0 ? weapon_bank_for(m.def.lmt.weapon) : -1;
            s.body_word = motion;
            s.weapon_word = wbank >= 0 ? (wbank << 8) | block : -1;
            s.weapon_started = s.weapon_override = false;
        }
        s.script_set = false;
        s.jump_held = st.eat_press != 0;
        s.wait_ticks = s.stuck_ticks = 0; s.last_frame = -1.0f;
        s.stage_ticks = 0;
        s.snap = (at<uint32_t>(pl, pl::mActStat) & 0x1) != 0;          // action 12 keeps the stand / jump bits it found
        snap_ground(s, pl);
        s.attrs_fired = 0;
        s.gravity_set = false; s.gravities_fired = 0; s.statuses_fired = 0;
        s.fx_fired = 0; s.fx_prev = -1.0f; s.fx_motion = 0xFFFF;
        s.entry_serial = ++g_entry_serial; s.shells_fired = 0;          // the previous entry's shells end
        note("%s start: %s, motion %04X, player %p", m.def.name.c_str(), xmlmove::dir_name(dir), motion, (void*)pl);
        phase = PHASE_WAIT;
        return;
    }
    case PHASE_WAIT: {
        acc.x = acc.y = acc.z = 0.0f;
        snap_ground(s, pl);
        ++s.stage_ticks;
        count_idle(s, pl);
        eat_held_press(st, s, pl);
        arm_script(st, s, pl);
        if (direct_normals(st)) drive_normals(st, pl);
        if (!st.speeds.empty()) drive_speed(st, pl);
        drive_moves(st, s, pl);
        if (drive_stage_extras(st, s, pl)) return;                     // the stinger jump took over
        open_cancel_gate(st, pl);
        run_fx(m, st, s, pl);
        drive_weapon(m, s, pl);
        run_shells(m, s, pl);
        if (st.enemy_step && !gate_open(st, pl) && check_enemy_step(pl)) return;      // stepped: action 25 took over
        if (run_nexts(m, pl)) return;
        if (!L.present) { phase = PHASE_AIRBORNE; return; }                             // no ballistics: just the motion
        if (at<float>(pl, pl::mMotionFrame0) < L.frame) {
            if (++s.wait_ticks > st.watchdog) {
                note("%s: motion did not reach the launch frame %.1f in %d ticks (frame %.1f, controller plays %04X): block missing / empty, or bank %s taken?",
                     m.def.name.c_str(), L.frame, st.watchdog, at<float>(pl, pl::mMotionFrame0), at<uint32_t>(pl, pl::mMotionCtrl0No), bank_text(m).c_str());
                exit_move(pl);
            }
            return;
        }
        const xmlmove::Slot* sl = slot_for(st, s.dir);                // a direction's own speed / rise (Gerb's up / down)
        const float speed = sl && sl->speed >= 0.0f ? sl->speed : L.speed;
        const float rise  = sl && sl->has_rise ? sl->rise : L.rise;
        if (L.keep_speed) {                                       // SE: clearSpd, vel.y, setJumpStat (moveAng = mTarget)
            const glm::vec3 had(vel.x, 0.0f, vel.z);
            if (L.carry && glm::length(had) > at<float>(pl, pl::mMoveVel)) {   // moving by velocity: that becomes the speed
                at<float>(pl, pl::mMoveVel) = glm::length(had);
                at<float>(pl, pl::mJumpMoveAng) = yaw_of(had);
            }
            if (L.carry) at<float>(pl, pl::mMoveVel) *= L.carry_share;   // carry="0.2": keep that share
            vel.x = vel.z = 0.0f; vel.y = rise;
            if (!L.carry) at<float>(pl, pl::mJumpMoveAng) = at<float>(pl, 0x170C);   // carry: the direction stays
        } else {
            const glm::vec3 v = s.dir_vec * speed + glm::vec3(0.0f, rise, 0.0f);
            vel.x = v.x; vel.y = v.y; vel.z = v.z;
            const glm::vec3 xz(v.x, 0.0f, v.z);                   // keep the game's own XZ model in step
            at<float>(pl, pl::mMoveVel) = glm::length(xz);
            at<float>(pl, pl::mMoveAcc) = 0.0f;
            if (glm::length(xz) > 1e-4f) at<float>(pl, pl::mJumpMoveAng) = yaw_of(xz);
            clear_add_speed(pl);
        }
        if (st.status_jump) at<uint32_t>(pl, pl::mActStat) = (at<uint32_t>(pl, pl::mActStat) & ~0x1u) | 0x2u;
        if (rise > 0.0f || st.status_jump) {                          // off the ground: no more snap
            s.snap = false;
            at<uint32_t>(pl, pl::mActLimit) &= ~1u;
        }
        if (L.fx.effect) {
            float q[4];
            const float roll = sl && sl->has_roll ? sl->roll : L.fx.roll;
            if (L.fx.tilt == 0.0f && roll == 0.0f) { const float* g = &at<float>(pl, pl::mQuat); q[0] = g[0]; q[1] = g[1]; q[2] = g[2]; q[3] = g[3]; }
            else basis_quat(pl, s.dir_vec, L.fx.tilt, roll, q);
            devil4_sdk::effect_stay(L.fx.list, L.fx.index, q, &at<float>(pl, pl::mPos), (void*)pl);
        }
        if (L.fx.se) devil4_sdk::play_player_se((void*)pl, L.fx.se_id);
        phase = PHASE_AIRBORNE;
        launch_shells(m, s, pl);
        return;
    }
    case PHASE_AIRBORNE: {
        snap_ground(s, pl);
        ++s.stage_ticks;
        count_idle(s, pl);
        eat_held_press(st, s, pl);
        arm_script(st, s, pl);
        if (direct_normals(st)) drive_normals(st, pl);
        if (!st.speeds.empty()) drive_speed(st, pl);
        drive_moves(st, s, pl);
        if (drive_stage_extras(st, s, pl)) return;                     // the stinger jump took over
        open_cancel_gate(st, pl);
        run_fx(m, st, s, pl);
        drive_weapon(m, s, pl);
        run_shells(m, s, pl);
        if (st.enemy_step && !gate_open(st, pl) && check_enemy_step(pl)) return;
        if (run_nexts(m, pl)) return;
        const uintptr_t coll = at<uintptr_t>(pl, pl::mCollMgr);
        if (st.land == "exit" && L.present && vel.y <= 0.0f && coll && at<bool>(coll, 0x1C)) { set_action_land(pl); return; }   // mLand (ballistic moves only)
        if (L.present) {
            vel.y += (s.gravity_set ? s.gravity : L.gravity) * at<float>(pl, pl::m_delta_time);
            if (vel.y < -L.max_fall) vel.y = -L.max_fall;
        }
        acc.x = acc.y = acc.z = 0.0f;
        const float frame = at<float>(pl, pl::mMotionFrame0);         // watchdog: the exits need the motion to play
        s.stuck_ticks = (frame == s.last_frame) ? s.stuck_ticks + 1 : 0;
        s.last_frame = frame;
        if (s.stuck_ticks > st.watchdog) {
            note("%s: motion frame stuck at %.1f for %d ticks (controller plays %04X): block missing / empty, or bank %s taken?",
                 m.def.name.c_str(), frame, st.watchdog, at<uint32_t>(pl, pl::mMotionCtrl0No), bank_text(m).c_str());
            exit_move(pl);
        }
        return;
    }
    default:
        return;
    }
}

// ---- loading ---------------------------------------------------------------------------------------------------
bool validate(const xmlmove::File& f) {
    if (f.name.empty())            { spdlog::error("MoveDef: {}: <move> needs a name", f.source); return false; }
    if (f.character < 0) {
        spdlog::error("MoveDef: {}: character '{}' is no registered character (nero / pl000, dante / pl006, or one a plugin adds)",
                      f.source, f.character_name);
        return false;
    }
    if (f.stages.empty())          { spdlog::error("MoveDef: {}: no <stage>", f.source); return false; }
    if (f.stages[0].motion > 0xFFF) {  // the bank is one nibble; .ctn banks 10-29 (Buster grabs) play from motion bank 15
        spdlog::error("MoveDef: {}: motion= bank {} is past 15 (motion banks are 0-15; a Buster grab plays from bank 15)", f.source, f.stages[0].motion >> 8);
        return false;
    }
    if (f.overlay && own_table(f.character)) {   // its ids are its own: there's no vanilla move under them
        spdlog::error("MoveDef: {}: {} has an attack table of its own: no vanilla moves to overlay", f.source, f.character_name);
        return false;
    }
    if (f.overlay) {               // a vanilla move's overlay: its <next>s, its runtime timeline, its script changes
        if (f.id == 0 || f.id >= min_id(f.character)) { spdlog::error("MoveDef: {}: an overlay's id must be a vanilla atckId (below {:#x})", f.source, min_id(f.character)); return false; }
        const xmlmove::Stage& st = f.stages[0];
        const bool script = !st.cancels.empty() || !st.triggers.empty();
        if (st.nexts.empty() && st.fx.empty() && !script) {
            spdlog::error("MoveDef: {}: an overlay needs <next>s, timeline events (<effect> / <se> ...) or <cancel> / <trigger>s", f.source);
            return false;
        }
        if (script && st.motion < 0) {
            spdlog::error("MoveDef: {}: an overlay's <cancel> / <trigger>s need the stage's motion= (the vanilla motion whose .ctn script they change)", f.source);
            return false;
        }
        return true;
    }
    if (f.id < min_id(f.character)) { spdlog::error("MoveDef: {}: id {:#x} is below the first free id {:#x} for that character", f.source, f.id, min_id(f.character)); return false; }
    // no <table> = a hand-off-only move: no row, reached through another move's <next to=> (it still gets its id)
    if (f.lmt.bank >= 0 && (f.lmt.bank < 10 || f.lmt.bank > 14)) { spdlog::error("MoveDef: {}: <lmt bank> must be 10-14", f.source); return false; }
    if (!f.lmt.coat.empty() && f.lmt.bank >= 0) { spdlog::error("MoveDef: {}: <lmt coat=> needs the registry form (leave bank= out)", f.source); return false; }
    if (!f.lmt.weapon.empty() && f.lmt.weapon_class.empty()) {
        spdlog::error("MoveDef: {}: <lmt weapon=> needs weapon_class= (the weapon the file was made for, e.g. uPlWpGilgamesh)", f.source);
        return false;
    }
    if (!f.lmt.weapon.empty() && weapon_bank_for(f.lmt.weapon) < 0) {
        spdlog::error("MoveDef: {}: more than {} different <lmt weapon=> files: no weapon bank left", f.source, kWeaponBankLast - kWeaponBankFirst + 1);
        return false;
    }
    for (const xmlmove::FxEvent& e : f.stages[0].fx)
        if (e.kind == xmlmove::FxEvent::WEAPON_MOTION && e.weapon_block >= 0 && f.lmt.weapon.empty()) {
            spdlog::error("MoveDef: {}: <weapon_motion block=> plays a block of <lmt weapon=>, which the file doesn't have", f.source);
            return false;
        }
    const xmlmove::Stage& st = f.stages[0];
    if (st.slots.empty() && st.block < 0 && st.motion < 0) { spdlog::error("MoveDef: {}: the stage needs <slot>s, block= or motion=", f.source); return false; }
    if (st.block >= 0 && st.motion >= 0) { spdlog::error("MoveDef: {}: block= and motion= on one stage: block= plays the move's own LMT, motion= a vanilla motion", f.source); return false; }
    if (st.block > 255) { spdlog::error("MoveDef: {}: block= {} is past 255", f.source, st.block); return false; }
    if ((!st.slots.empty() || st.block >= 0) && f.lmt.path.empty()) { spdlog::error("MoveDef: {}: <slot>s and block= need an <lmt path=>", f.source); return false; }
    // motion= in a runtime bank (the motion registry's: 10-14, Nero's 4 / 6-9) plays whatever was put there, unless it
    // is this file's own fixed bank
    const int mb = st.motion >= 0 ? (st.motion >> 8) & 0xF : -1;
    if (mb >= 0 && mb != f.lmt.bank && (mb >= 10 && mb <= 14 || (base_of(f.character) == player_types::kNero && (mb == 4 || (mb >= 6 && mb <= 9))))) {
        spdlog::error("MoveDef: {}: motion= names runtime bank {}, whose blocks belong to the motion registry: use block= for the move's own <lmt>", f.source, mb);
        return false;
    }
    return true;
}

// The row's CMD_ID byte: the move's own <command> bit when the <input> names it (or names nothing and the move has one),
// a shared command's bit when it names that, else the number given, else 0 (the attr's plain button).
uint32_t command_id_for(const Move& m) {
    const std::string& c = m.def.table.command;
    if (m.def.command.present && (c.empty() || c == m.def.command.name)) return m.cmd_bit >= 0 ? (uint32_t)m.cmd_bit : 0;
    if (c.empty()) return 0;
    if (const SharedCommand* sc = find_shared(m.def.character, c)) return sc->bit >= 0 ? (uint32_t)sc->bit : 0;
    char* end = nullptr;
    const unsigned long v = std::strtoul(c.c_str(), &end, 0);
    if (end == c.c_str()) { spdlog::error("MoveDef: {}: <input command='{}'> names no <command> of this file, no shared command of the character, and is no number", m.def.name, c); return 0; }
    return (uint32_t)v;
}

// cancelId word: yCancelInfo { cmdNo:1, cmdId:1, cmdOr:1, dmy:21, val:8 } (RE/player_move_pipeline.md); the vanilla
// rows' 0x07000005 = "or: window C_ALL open", 1 = "window C_NORM0 open".
uint32_t cancel_word(bool cmd_no, bool cmd_id, bool cmd_or, uint32_t val) {
    return (val << 24) | (cmd_no ? 1u : 0u) | (cmd_id ? 2u : 0u) | (cmd_or ? 4u : 0u);
}

// The row's five cancelId words: cancel_words= as given, else <follows> / <window> encoded (a <follows> with a window is
// two words), else the hand-coded rows' default. `pending` = every file parsed this load, for names not yet loaded.
bool cancel_words_for(const Move& m, const std::vector<xmlmove::File>& pending, uint32_t out[5]) {
    const xmlmove::Table& t = m.def.table;
    for (int i = 0; i < 5; ++i) out[i] = t.cancel_words[i];
    if (t.explicit_words || (t.follows.empty() && t.windows.empty())) return true;
    for (int i = 0; i < 5; ++i) out[i] = 0;
    int n = 0;
    auto push = [&](uint32_t w) { if (n < 5) out[n++] = w; else ++n; };
    for (const xmlmove::Follows& f : t.follows) {
        uint32_t prev = 0;
        if (const Move* other = find_move_by_name(f.move)) prev = other->def.id;
        else {
            for (const xmlmove::File& pf : pending) if (!pf.commands_only && pf.name == f.move && pf.character == m.def.character) { prev = pf.id; break; }
        }
        if (!prev) {
            char* end = nullptr; const unsigned long v = std::strtoul(f.move.c_str(), &end, 0);   // a vanilla atckId number
            if (end != f.move.c_str()) prev = (uint32_t)v;
        }
        if (!prev) { spdlog::error("MoveDef: {}: <follows move='{}'> names no loaded move of this character and is no id", m.def.name, f.move); return false; }
        push(cancel_word(false, true, f.any, prev));
        if (f.window >= 0) push(cancel_word(true, false, f.any, (uint32_t)f.window));
    }
    for (const xmlmove::Window& w : t.windows) push(cancel_word(true, false, w.any, (uint32_t)w.category));
    if (n > 5) { spdlog::error("MoveDef: {}: <follows> / <window> need {} cancel words, the row holds 5", m.def.name, n); return false; }
    return true;
}

void build_command(Move& m) {
    const xmlmove::Command& c = m.def.command;
    if (!c.present) return;
    using namespace input_commands;
    m.cmd = Command{};
    m.cmd.condition(c.condition).active(c.active);
    for (const xmlmove::CommandStep& s : c.steps) {
        if (s.type == 1) m.cmd.button(s.btn, s.mode, s.timer);
        else             m.cmd.lever(s.lever, s.mode, s.timer);
    }
    m.cmd.head();                      // refresh num / data: the runner reads this object's header in place (reload rebuilds it)
}

void add_move(xmlmove::File&& f, const std::vector<xmlmove::File>& pending) {
    if (!validate(f)) return;
    if (Move* dup = find_move(move_key(f.character), f.id)) {
        if (!(dup->def.overlay && f.overlay)) {   // overlays own no row: several files may cover one vanilla id
            spdlog::error("MoveDef: {}: id {:#x} is already '{}' ({})", f.source, f.id, dup->def.name, dup->def.source);
            return;
        }
    }
    auto up = std::make_unique<Move>();
    Move& m = *up;
    m.def = std::move(f);
    const int base = base_of(m.def.character);   // the SDK services below are per base (sdk/PlayerTypes.hpp)
    if (m.def.overlay) {               // no row, no registry entry, no bank: the vanilla tick finds it by id
        moves().push_back(std::move(up));
        spdlog::info("MoveDef: loaded overlay '{}' on vanilla id {:#x} ({})", moves().back()->def.name, moves().back()->def.id, character_name(moves().back()->def.character));
        return;
    }
    // the command
    if (m.def.command.present) {
        build_command(m);
        const int bit = input_commands::next_free_bit(base);   // per base: move_registry's numbering
        if (bit < 0 || !input_commands::add_for(base, m.cmd.head(), bit, &m.enabled, &predicate_thunk, &m)) {
            spdlog::error("MoveDef: {}: no free command bit ({}'s 85-95 all taken); the move is not loaded", m.def.name,
                          character_name(base));
            return;
        }
        m.cmd_bit = bit;
    }
    m.cmd_id = command_id_for(m);
    if (m.def.table.present) {
        uint32_t cw[5];
        if (!cancel_words_for(m, pending, cw)) return;
        // the row: {attr, id, level, info, command, weapon, style, etc, as, cancelId[5]}
        const xmlmove::Table& t = m.def.table;
        const uint32_t info = (t.start ? 1u : 0u) | (t.cancel ? 2u : 0u) | (t.repeat ? 4u : 0u);
        const uint32_t words[14] = { t.attr, m.def.id, t.level, info, (m.cmd_id & 0xFF) | 0x100u, (uint32_t)t.weapon, (uint32_t)t.style,
                                     t.etc, t.air, cw[0], cw[1], cw[2], cw[3], cw[4] };
        m.row_marker = own_table(m.def.character) ? player_classes::add_row(move_key(m.def.character), words)
                                                  : MoveTable::add_row(base, words);
    }
    if (!move_registry::register_move(move_key(m.def.character), m.def.id, &m.enabled, &run_move, &move_gate, &m)) {
        spdlog::error("MoveDef: {}: the move registry is full ({} moves); the move won't run", m.def.name, move_registry::kMaxMoves);
    }
    register_lmt(m);
    moves().push_back(std::move(up));
    apply_row(*moves().back());
    spdlog::info("MoveDef: loaded '{}' ({}, id {:#x}, row marker {} (0 = hand-off only), command bit {})", moves().back()->def.name,
                 character_name(moves().back()->def.character), moves().back()->def.id, moves().back()->row_marker, moves().back()->cmd_bit);
}

void add_shared_commands(const xmlmove::File& f) {
    for (const xmlmove::Command& c : f.shared_commands) {
        if (f.character < 0) { spdlog::error("MoveDef: {}: shared <command> '{}' needs a registered character ('{}' isn't one)", f.source, c.name, f.character_name); continue; }
        if (find_shared(f.character, c.name)) { spdlog::error("MoveDef: {}: shared command '{}' is already defined", f.source, c.name); continue; }
        auto up = std::make_unique<SharedCommand>();
        SharedCommand& sc = *up;
        sc.def = c; sc.character = f.character; sc.source = f.source;
        sc.cmd.condition(c.condition).active(c.active);
        for (const xmlmove::CommandStep& s : c.steps) {
            if (s.type == 1) sc.cmd.button(s.btn, s.mode, s.timer);
            else             sc.cmd.lever(s.lever, s.mode, s.timer);
        }
        const int base = base_of(f.character);
        const int bit = input_commands::next_free_bit(base);
        if (bit < 0 || !input_commands::add_for(base, sc.cmd.head(), bit, &mod_enabled, &shared_predicate, &sc)) {
            spdlog::error("MoveDef: {}: no free command bit for shared command '{}'", f.source, c.name);
            continue;
        }
        sc.bit = bit;
        shared_commands().push_back(std::move(up));
        spdlog::info("MoveDef: shared command '{}' ({}) on bit {}", c.name, character_name(f.character), bit);
    }
}

// The dispatch detours call this for every tick of a vanilla move (MoveRegistry::vanilla_tick): an overlay with that id
// evaluates its <next>s, on the stage's motion only when motion= is given. True = a hand-off happened and the game's
// function must not run this tick (its phase word now belongs to the new move).
bool __stdcall overlay_tick(int base, uint32_t id, uintptr_t pl) {
    if (!mod_enabled) return false;
    const int character = character_of(pl);   // `base` is the dispatch's (Nero's or Dante's code); the player may be another character on it
    for (auto& up : moves()) {
        Move& m = *up;
        if (!m.def.overlay || !m.enabled || base_of(m.def.character) != base || !player_types::runs_on(m.def.character, character)) continue;
        if (!covers(m, id)) continue;
        const xmlmove::Stage& st = m.stage();
        if (st.motion >= 0 && (int)at<uint32_t>(pl, pl::mMotionCtrl0No) != st.motion) continue;
        PlayerState& s = m.state_for(pl);
        const uint32_t now = at<uint32_t>(pl, pl::mMotionCtrl0No);
        if (now != s.ticks_motion) { s.ticks_motion = now; s.stage_ticks = 0; }
        ++s.stage_ticks;
        count_idle(s, pl);
        if (!st.cancels.empty()) open_cancel_gate(st, pl);   // the game's function may open it later than the file's first cancel
        run_fx(m, st, s, pl);
        if (run_nexts(m, pl)) { ++m.entries; return true; }
    }
    return false;
}

// ---- synthesised scripts on vanilla motions (an overlay's <cancel> / <trigger>s) ---------------------------------
// uPlayer::updateMotion 0x820F50 picks a new motion's .ctn script (cCharTblMgr::set 0x42BA50, or the inlined override
// lookup: cursor = top, mIsDone off) and the next tick's updateCharTbl 0x7AB720 runs it. In between (the hook after
// updateMotion, 0x7A86A0) the lower half's script (manager 1 at +0x1DF8, controller 0's) is replaced by the game's own
// with the overlay's commands merged in by frame: a stage with <cancel>s replaces the script's cancel commands (contact
// set 1), one with <trigger>s its set-0 commands (stage triggers, camera / pad vibration); what the file doesn't name
// stays the game's. At equal frames the file's commands come after the game's, so they win a shared byte.
constexpr uintptr_t kLowerCharTblMgr = 0x1DF8;      // cCharTblMgr: +0x0C mpDataTop, +0x10 mpDataCrnt, +0x14 mIsDone

struct ScriptCmd { float key; const uint8_t* src; uint8_t own[8]; uint8_t len; };   // key: the frame waited for, FLT_MAX = the motion's end

// The game's script as commands keyed by frame, without the kinds the overlay replaces. False + why for a script the
// merge can't keep (12 vanilla scripts loop; no vanilla wait has a mode other than 0).
bool read_game_script(const uint8_t* p, std::vector<ScriptCmd>& out, bool drop_cancels, bool drop_moves, const char*& why) {
    float key = 0.0f;
    for (size_t off = 0; off < 1024;) {
        const uint8_t* c = p + off;
        switch (c[0]) {
        case 0x00: {
            if (c[1] != 0) { why = "it has a wait with a mode other than 0"; return false; }
            float f; std::memcpy(&f, &c[4], 4);
            key = f < 0.0f ? FLT_MAX : (std::max)(key, f);   // a wait for a passed frame passes at once: same key
            off += 8;
            break;
        }
        case 0x01: case 0x02: {
            const size_t n = c[0] == 0x01 ? 8 : 4;
            const bool cancel = c[1] == ctn::CONTACT_CANCEL;
            if (!(cancel ? drop_cancels : drop_moves)) out.push_back(ScriptCmd{ key, c, {}, (uint8_t)n });
            off += n;
            break;
        }
        case 0x03: why = "it loops (a looping motion's script)"; return false;
        case 0xFF: return true;
        default:   why = "it has an unknown opcode"; return false;
        }
    }
    why = "it has no end within 1 KB";
    return false;
}

bool build_overlay_script(const xmlmove::Stage& st, const uint8_t* game, PlayerState& s, const char*& why) {
    std::vector<ScriptCmd> cmds;
    if (!read_game_script(game, cmds, !st.cancels.empty(), !st.triggers.empty(), why)) return false;
    auto add = [&](float frame, const ctn::Script& one) {   // every 8-byte command `one` holds (a cancel may be several)
        for (size_t at_ = 0; at_ + 8 <= one.len; at_ += 8) {
            ScriptCmd c{ frame < 0.0f ? 0.0f : frame, nullptr, {}, 8 };
            std::memcpy(c.own, one.bytes + at_, 8);
            cmds.push_back(c);
        }
    };
    ctn::Script one;
    for (const xmlmove::Cancel& c : st.cancels)   { one.reset(); emit_cancel(one, c);  add(c.frame, one); }
    for (const xmlmove::Trigger& t : st.triggers) { one.reset(); emit_trigger(one, t); add(t.frame, one); }
    std::stable_sort(cmds.begin(), cmds.end(), [](const ScriptCmd& a, const ScriptCmd& b) { return a.key < b.key; });
    auto& sc = s.script;
    sc.reset();
    float cur = 0.0f;
    for (const ScriptCmd& c : cmds) {
        if (c.key != cur) { sc.wait(c.key == FLT_MAX ? -1.0f : c.key); cur = c.key; }
        sc.raw(c.src ? c.src : c.own, c.len);
    }
    sc.end();
    if (sc.overflow) { why = "the merged script is longer than 1 KB"; return false; }
    return true;
}

// After updateMotion: a lower-half script that hasn't run yet, on an attack an overlay covers, on the motion it names.
void __stdcall after_update_motion(uintptr_t pl) {
    if (pl) restore_weapons(pl);                       // every tick, whatever the action: leaving the move restores
    if (pl) log_presses(pl);                           // <next presses=>: presses over game time
    if (!mod_enabled || !pl || at<uint32_t>(pl, pl::mBdyActionLowerNo) != 12) return;
    // A stage's own script and gate on its entry tick, right after updateMotion set its motion (cCharTblMgr::set
    // loaded the bank slot's script and cleared the contact bytes): SE's attacks open the gate in their first tick
    // (setBasicLandAction / setBasicAirAtckAction) and read their windows from the motion's frame 0 the tick after.
    // Done on the stage's first WAIT tick instead, the slot's script ran for a tick and every cancel came a tick late.
    if (Move* own = find_move_for(pl, at<uint32_t>(pl, pl::mAtckId)); own && own->enabled && !own->def.overlay) {
        PlayerState& s = own->state_for(pl);
        const xmlmove::Stage& st = own->stage();
        if (!s.script_set && at<int>(pl, pl::mBdyActionLowerPhase) == PHASE_WAIT && s.stage_ticks == 0 &&
            (int)at<uint32_t>(pl, pl::mMotionCtrl0No) == s.body_word) {
            arm_script(st, s, pl);
            if (direct_normals(st)) drive_normals(st, pl);
            open_cancel_gate(st, pl);
        }
        return;
    }
    const uintptr_t mgr = pl + kLowerCharTblMgr;
    const uint8_t* top = at<const uint8_t*>(mgr, 0x0C);
    if (!top || top != at<const uint8_t*>(mgr, 0x10) || at<bool>(mgr, 0x14)) return;
    const uint32_t id = at<uint32_t>(pl, pl::mAtckId);
    const int motion = (int)at<uint32_t>(pl, pl::mMotionCtrl0No);
    const int character = character_of(pl);
    for (auto& up : moves()) {
        Move& m = *up;
        if (!m.def.overlay || !m.enabled || !player_types::runs_on(m.def.character, character) || !covers(m, id)) continue;
        const xmlmove::Stage& st = m.stage();
        if (st.motion != motion || (st.cancels.empty() && st.triggers.empty())) continue;
        PlayerState& s = m.state_for(pl);
        if (top == s.script.data() || top == s.refused_top) return;          // ours already / refused once
        const char* why = "";
        if (!build_overlay_script(st, top, s, why)) {
            s.refused_top = top;
            if (!m.merge_warned) {
                m.merge_warned = true;
                spdlog::warn("MoveDef: {}: the game's script of motion {:04X} can't take the file's <cancel> / <trigger>s: {}; it runs unchanged",
                             m.def.name, motion, why);
            }
            note("%s: script of %04X kept (%s)", m.def.name.c_str(), motion, why);
            return;
        }
        at<const uint8_t*>(mgr, 0x0C) = s.script.data();
        at<const uint8_t*>(mgr, 0x10) = s.script.data();
        ++m.scripts;
        note("%s: script on motion %04X (%u bytes)", m.def.name.c_str(), motion, (unsigned)s.script.len);
        return;                                                              // the first overlay that names the motion wins
    }
}

// The 6 bytes after the call to updateMotion in uPlayer::main (lea eax, [edi + 0x1D88]; edi = the player), re-executed.
naked void detour_after_update_motion() {
    _asm {
        pushad
        push edi
        call after_update_motion
        popad
        lea eax, [edi + 0x1D88]
        jmp dword ptr [jmp_ret_motion]
    }
}

} // namespace

// ---- public ----------------------------------------------------------------------------------------------------
void __stdcall run_move(uintptr_t player, uint32_t atck_id) {
    Move* m = find_move_for(player, atck_id);
    if (m && m->enabled) run_stage(*m, player);
}

// A <shell>'s lifetime (MoveDefShell.cpp): its entry is still the running one. Lower action 12 = attack (setActionAtck);
// a landing, a cancel into a jump or another action, a hand-off (mAtckId changes) or a new entry (serial) ends it.
bool shell_alive(uintptr_t player, uint32_t move_id, uint32_t serial) {
    const Move* m = player ? find_move_for(player, move_id) : nullptr;
    if (!m || !player) return false;
    for (const PlayerState& s : m->states) {
        if (s.player != player) continue;
        return s.entry_serial == serial && at<uint32_t>(player, pl::mBdyActionLowerNo) == 12 && at<uint32_t>(player, pl::mAtckId) == move_id;
    }
    return false;                      // the player's state was evicted: not ours any more
}

void apply_rows() { for (auto& m : moves()) apply_row(*m); }

void load_all() {
    namespace fs = std::filesystem;
    if (!fs::exists(folder)) { spdlog::info("MoveDef: no {} folder, nothing to load", folder); return; }
    std::vector<std::string> files;
    for (const fs::directory_entry& e : fs::directory_iterator(folder))
        if (e.is_regular_file() && _stricmp(e.path().extension().string().c_str(), ".xml") == 0) files.push_back(e.path().string());
    std::sort(files.begin(), files.end());
    // pass 1: parse everything, so names resolve whatever the file order; a file naming a character nobody has
    // registered yet waits for it (a plugin adds its characters at start-up, after this: on_character_added)
    std::vector<xmlmove::File> parsed;
    for (const std::string& p : files) {
        xmlmove::File f;
        if (!xmlmove::load(p.c_str(), f)) continue;
        if (f.character < 0 && !f.character_name.empty()) {
            waiting().push_back(p);
            spdlog::info("MoveDef: {}: character '{}' isn't registered yet; the file loads when it is", p, f.character_name);
            continue;
        }
        parsed.push_back(std::move(f));
    }
    // pass 2: the shared commands (a move's <input> may name one from another file)
    for (const xmlmove::File& f : parsed) add_shared_commands(f);
    // pass 3: the moves, with every parsed file in reach for <follows move=> names
    for (xmlmove::File& f : parsed) if (!f.commands_only) add_move(std::move(f), parsed);
    spdlog::info("MoveDef: {} move(s), {} shared command(s) loaded from {}", moves().size(), shared_commands().size(), folder);
}

// sdk/PlayerTypes' listener: a character was added (a plugin's, at start-up): load the waiting files that name it, the
// same three passes as load_all over them. Their rows go in before the game hands its tables to a player (plugins add
// characters while dmc4_hook starts).
void on_character_added(int character) {
    std::vector<xmlmove::File> parsed;
    std::vector<std::string> still;
    for (const std::string& p : waiting()) {
        xmlmove::File f;
        if (!xmlmove::load(p.c_str(), f)) continue;
        if (f.character < 0) { still.push_back(p); continue; }
        parsed.push_back(std::move(f));
    }
    waiting() = std::move(still);
    if (parsed.empty()) return;
    for (const xmlmove::File& f : parsed) add_shared_commands(f);
    for (xmlmove::File& f : parsed) if (!f.commands_only) add_move(std::move(f), parsed);
    spdlog::info("MoveDef: character {} registered: its waiting files are in ({} move(s) loaded in all)", character_name(character), moves().size());
}

// Re-read every loaded move's file: tunables, slots, cancels, launch, command steps change in place; the id, the row
// and the command bit stay. A file whose id isn't loaded yet needs a restart (its row must exist before the game
// hands the table to a player).
void reload() {
    namespace fs = std::filesystem;
    if (!fs::exists(folder)) return;
    bool registry_lmt = false;          // a reloaded move plays a registry set: its file may have been re-exported
    for (const fs::directory_entry& e : fs::directory_iterator(folder)) {
        if (!e.is_regular_file() || _stricmp(e.path().extension().string().c_str(), ".xml") != 0) continue;
        xmlmove::File f;
        if (!xmlmove::load(e.path().string().c_str(), f)) continue;
        if (f.character < 0 && !f.character_name.empty()) continue;   // its character isn't registered: still waiting
        if (f.commands_only) {
            for (const xmlmove::Command& c : f.shared_commands)
                if (SharedCommand* sc = find_shared(f.character, c.name)) {
                    sc->def = c;
                    sc->cmd = input_commands::Command{};
                    sc->cmd.condition(c.condition).active(c.active);
                    for (const xmlmove::CommandStep& s : c.steps) { if (s.type == 1) sc->cmd.button(s.btn, s.mode, s.timer); else sc->cmd.lever(s.lever, s.mode, s.timer); }
                    sc->cmd.head();
                } else spdlog::warn("MoveDef: {}: new shared command '{}' needs a restart", f.source, c.name);
            continue;
        }
        if (!validate(f)) continue;
        Move* m = f.overlay ? find_overlay(f.source) : find_move(move_key(f.character), f.id);
        if (!m) { spdlog::warn("MoveDef: {}: new move '{}' (id {:#x}) needs a restart to get its row", f.source, f.name, f.id); continue; }
        if (m->def.character != f.character) { spdlog::warn("MoveDef: {}: the character of a loaded move can't change (restart)", f.source); continue; }
        const bool had_cmd = m->def.command.present;
        // the LMT: register the file's (an unchanged one gets the same set back), then let go of the old; players keep
        // the old placement until no registry motion plays (motion_registry)
        const motion_registry::Handle old_set = m->motion_set;
        const std::string old_owner = "MoveDef " + m->def.name;
        const int old_character = m->def.character;
        const bool old_reserved = m->def.lmt.bank >= 0 && !m->def.lmt.path.empty();
        m->def = std::move(f);
        m->motion_set = -1;
        if (old_reserved && (old_owner != "MoveDef " + m->def.name || m->def.lmt.bank < 0))
            motion_registry::reserve(old_owner.c_str(), base_of(old_character), -1);
        register_lmt(*m);
        if (old_set >= 0) motion_registry::remove(old_set);
        if (m->def.command.present && had_cmd) build_command(*m);          // the steps are read in place by the game
        else if (m->def.command.present != had_cmd) spdlog::warn("MoveDef: {}: adding / removing <command> needs a restart", m->def.source);
        m->cmd_id = command_id_for(*m);
        m->bank_failed_for = 0;
        m->merge_warned = false;
        for (PlayerState& ps : m->states) ps.refused_top = nullptr;
        apply_row(*m);
        if (m->motion_set >= 0) registry_lmt = true;
        spdlog::info("MoveDef: reloaded '{}'", m->def.name);
    }
    // an unchanged <lmt> gets its set back without a rebuild, and the registry caches file bytes: read them again
    // (players get the new bytes once none of their registry motions plays)
    if (registry_lmt) motion_registry::refresh();
}

// A starter file in the moves folder (example.xml, never overwritten): one complete move inside a comment, so it loads
// as nothing until the two comment lines around it are deleted. The move plays Nero's own Streak finish (bank 3 block
// 0x17, with its .ctn script) on lock-on + back, forward + melee, so it needs no files of its own.
void write_example() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(folder, ec);
    const fs::path p = fs::path(folder) / "example.xml";
    if (fs::exists(p)) { spdlog::info("MoveDef: {} already exists", p.string()); return; }
    std::ofstream out(p);
    out << "<!-- XML move example (guide: docs\\movedef.html in the dmc4_hook repo).\n"
           "     A new Nero move on lock-on + back, forward + melee, on the ground: it plays the game's own Streak finish\n"
           "     (motion 3:0x17 with its cancel script) with its dust effect, then returns to standing. While it is on, it\n"
           "     takes the place of any game move with the same input.\n"
           "     To try it: delete the line right after this comment (it opens the comment around the move) and the last\n"
           "     line of the file (it closes it), save, restart the game, and look for my_first_move under Moves in the\n"
           "     panel. Then copy this file under a new name and make it your own:\n"
           "     every file needs its own name and id (Nero 0x34 and up, Dante 0x6D and up, a character with an attack table of its own 1 and up). character= is pl000 / nero,\n"
           "     pl006 / dante, or a character a plugin adds (its name or file prefix; it shares its base's ids). -->\n"
           "<!--\n"
           "<move name=\"my_first_move\" character=\"pl000\" id=\"0x60\" version=\"2\">\n"
           "  <table attr=\"command\" air=\"ground\" start=\"true\" cancel=\"true\">\n"
           "    <input command=\"my_input\"/>\n"
           "  </table>\n"
           "  <command name=\"my_input\" condition=\"lockon\">\n"
           "    <lever dir=\"centred\"/>\n"
           "    <lever dir=\"back\" timer=\"15\"/>\n"
           "    <lever dir=\"forward\" timer=\"15\"/>\n"
           "    <btn id=\"melee\"/>\n"
           "  </command>\n"
           "  <stage name=\"main\" motion=\"3:0x17\" ctn=\"3:0x17\" interp=\"4\" stop=\"true\" land=\"none\" eat_press=\"melee\">\n"
           "    <effect frame=\"0\" list=\"1\" index=\"0xE\" material=\"ground\"/>\n"
           "    <next on=\"motion_end\" to=\"exit\"/>\n"
           "  </stage>\n"
           "</move>\n"
           "-->\n";
    spdlog::info("MoveDef: wrote {}", p.string());
}

// Rollback netplay: every move's per-player states and its tick go with the frames. A reload between a save and a load
// (another number of moves) leaves the states as they are.
void save_rollback(std::vector<uint8_t>& out) {
    for (const auto& m : moves()) {
        const uint8_t* s = (const uint8_t*)m->states;
        out.insert(out.end(), s, s + sizeof m->states);
        const uint8_t* t = (const uint8_t*)&m->tick;
        out.insert(out.end(), t, t + sizeof m->tick);
    }
}

void load_rollback(const uint8_t* in, size_t bytes) {
    const size_t each = sizeof(Move::states) + sizeof(Move::tick);
    if (bytes != each * moves().size()) return;
    for (const auto& m : moves()) {
        std::memcpy(m->states, in, sizeof m->states);
        std::memcpy(&m->tick, in + sizeof m->states, sizeof m->tick);
        in += each;
    }
}

} // namespace movedef

// ---------------------------------------------------------------------------------------------------------------
// The Mod: hooks, config, GUI.
// ---------------------------------------------------------------------------------------------------------------
using namespace movedef;

std::optional<std::string> MoveDef::on_initialize() {
    rollback::add("MoveDef states", &movedef::save_rollback, &movedef::load_rollback);
    blown_rate::install();   // SE's launch-speed rates from any .atk's "ATKX" block (sdk/BlownRate)
    hit_slow::install();     // and its per-hit slows (sdk/HitSlow)
    load_all();
    player_types::on_added(&on_character_added);   // files naming a character added later (a plugin's) load then
    move_registry::set_vanilla_tick(&overlay_tick);
    if (!input_commands::hook_installed) {       // Gerb installs the same hook when it is built in; one installer only
        if (!install_hook_absolute(0x7A83B5, hook_cmd, &input_commands::detour, &input_commands::jmp_ret, 8)) {
            spdlog::error("MoveDef: failed to hook uPlayer::main after executeCommandCheck (0x7A83B5)");
            return "Failed to init MoveDef (command hook)";
        }
        input_commands::hook_installed = true;
    }
    if (!install_hook_absolute(0x803880, hook_wjump, &detour_wjump_check, &jmp_ret_wjump, 6)) {
        spdlog::error("MoveDef: failed to hook uPlayer::checkWJumpBegin (0x803880)");
        return "Failed to init MoveDef (air hike hook)";
    }
    if (!install_hook_absolute(0x7A86A0, hook_motion, &detour_after_update_motion, &jmp_ret_motion, 6)) {
        spdlog::error("MoveDef: failed to hook uPlayer::main after updateMotion (0x7A86A0)");
        return "Failed to init MoveDef (script hook)";
    }
    return Mod::on_initialize();
}

void MoveDef::on_frame(fmilliseconds& dt) {
    if (!mod_enabled) return;
    uPlayer_old* pl = devil4_sdk::get_local_player();
    if (!pl) return;
    const int character = character_of((uintptr_t)pl);
    for (auto& m : moves()) if (m->enabled && player_types::runs_on(m->def.character, character)) ensure_bank(*m, (uintptr_t)pl);
}

void MoveDef::on_gui_frame(int display) {
    if (display != DISPLAY_SYSTEM_A) return;
    ImGui::PushID("MoveDef");
    if (ImGui::Checkbox(_("XML moves (MoveDef)"), &mod_enabled)) apply_rows();
    ImGui::SameLine();
    help_marker(_("Player moves defined in nativePC\\movedef\\*.xml (guide: docs\\movedef.html in the hook's repo). Each file adds a "
                  "move-list entry, an input and an animation bank, or adds ways out of one of the game's moves. Reload re-reads the "
                  "loaded files; a new file needs a restart."));
    ImGui::SameLine();
    if (ImGui::Button(_("Reload"))) reload();
    ImGui::TextDisabled(_("Put move .xml files in %s and restart the game. Guide: docs\\movedef.html in the hook's repo."), folder);
    if (ImGui::Button(_("Open folder"))) {            // made when missing, so a first-time user has somewhere to put a file
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        ShellExecuteA(nullptr, "open", std::filesystem::absolute(folder, ec).string().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    ImGui::SameLine();
    if (ImGui::Button(_("Create example"))) write_example();
    ImGui::SameLine();
    help_marker(_("Open folder opens the moves folder in Explorer (it is made if missing). Create example writes example.xml "
                  "there: a complete move inside a comment, which loads as nothing until you delete the two comment lines around "
                  "it. Files are read when the game starts; Reload only updates files already loaded."));
    if (ImGui::TreeNode(_("Moves"))) {
        if (moves().empty()) ImGui::TextDisabled("%s", _("none loaded"));
        for (auto& up : moves()) {
            Move& m = *up;
            ImGui::PushID(&m);
            if (ImGui::Checkbox(m.def.name.c_str(), &m.enabled)) apply_row(m);
            ImGui::SameLine();
            if (m.def.overlay)
                ImGui::Text("%s overlay on vanilla id %#x | hand-offs %d | scripts %d", character_name(m.def.character), m.def.id, m.entries, m.scripts);
            else
                ImGui::Text("%s id %#x | lmt '%s' %s | command bit %d (row cmd %u) | entries %d",
                            character_name(m.def.character), m.def.id, m.def.lmt.path.c_str(),
                            m.motion_set >= 0 ? motion_registry::describe(m.motion_set, (uintptr_t)devil4_sdk::get_local_player()).c_str()
                                              : ("bank " + std::to_string(m.def.lmt.bank)).c_str(),
                            m.cmd_bit, m.cmd_id, m.entries);
            ImGui::PopID();
        }
        ImGui::TreePop();
    }
    if (uPlayer_old* pl = devil4_sdk::get_local_player()) {
        const uintptr_t P = (uintptr_t)pl;
        ImGui::Text("actStat %02X  frame %.1f  phase %d  atckId %u  wjump %d  air hikes suppressed %d",
                    at<uint32_t>(P, pl::mActStat), at<float>(P, pl::mMotionFrame0), at<int>(P, pl::mBdyActionLowerPhase),
                    at<uint32_t>(P, pl::mAtckId), (int)at<char>(P, pl::mWJumpCnt), g_suppressed);
        ImGui::Text("shells alive %d, hits %d", shells_alive(), shell_hits());
        ImGui::TextWrapped("last: %s", g_last_event);
    }
    ImGui::PopID();
}

void MoveDef::on_config_load(const utility::Config& cfg) {
    mod_enabled = cfg.get<bool>("movedef_enabled").value_or(true);
    for (auto& m : moves()) m->enabled = cfg.get<bool>("movedef_" + m->def.name).value_or(true);
    apply_rows();
}

void MoveDef::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("movedef_enabled", mod_enabled);
    for (auto& m : moves()) cfg.set<bool>("movedef_" + m->def.name, m->enabled);
}
