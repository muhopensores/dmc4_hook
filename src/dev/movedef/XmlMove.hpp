#pragma once
// MoveDef: one player move read from an XML file (E:\DMC mod stuffs\Vibed\MoveDef\schema.md, v0.2; user guide
// docs\movedef.html). Parsing only;
// dev/movedef/MoveDef.cpp runs it. The subset of XML used: elements, attributes, comments. Numbers accept decimal or 0x hex.
#include <cstdint>
#include <string>
#include <vector>

namespace xmlmove {

// directions a <slot> / <launch> can name, Gerb's order (= its LMT slots)
enum Dir : int { FORWARD = 0, DOWN = 1, BACK = 2, LEFT = 3, RIGHT = 4, UP = 5, DIR_COUNT = 6 };
int dir_from_name(const char* name);        // -1 unknown
const char* dir_name(int dir);

struct CommandStep {                        // one <btn> / <lever> of a <command>: the kCmdData fields
    int type = 1;                           // 1 BTN, 2 LEVER
    uint32_t btn = 0;                       // BTN: the button bits
    uint16_t mode = 1;                      // BTN: 1 trg / 2 rel / 3 on; LEVER: 1 target 45 / 2 target 70 / 3 screen
    uint16_t lever = 0;                     // LEVER: 0 centred / 1 forward / 4 back / 15 any
    int16_t timer = 0;                      // frames allowed from this step to the NEXT (<= 0 = no limit), the game's meaning
};

struct Command {                            // <command name= condition= predicate= active=>: an extra input command (MoveDef D17)
    bool present = false;
    std::string name;
    float side_angle = 50.0f;               // for predicate="stick_sideways" on a shared command (a move's own uses its <launch>)
    uint32_t condition = 0;                 // input_commands::CND_TYPE value (0 none, 1 lock-on, 2 dash, 3 laser)
    std::string predicate;                  // a runner-side per-tick check by name ("stick_sideways"), empty = none
    int16_t active = 1;
    std::vector<CommandStep> steps;
};

struct Follows { std::string move; int window = -1; bool any = false; };   // <follows move= window= or=>: a string step after `move`
struct Window  { int category = -1; bool any = false; };                   // <window category= or=>: a cancel window that must be open

struct Table {                              // <table>: the kAtckDefTbl row
    bool present = false;
    uint32_t attr = 2;                      // 0 melee, 1 gun, 2 command, 4 proper
    uint32_t level = 7;
    bool start = true, cancel = false, repeat = false;   // atckInfo bits 1 / 2 / 4
    std::string command;                    // <input command=>: a <command>'s name, or a CMD_ID number; empty = the attr's button
    int32_t weapon = -1, style = -1;
    uint32_t etc = 0;                       // atckConditionEtc (word 7)
    uint32_t air = 2;                       // atckAs: 1 ground, 2 air, 3 both, 0x40 fly
    bool explicit_words = false;            // cancel_words="..." given: used as they are
    uint32_t cancel_words[5] = { 1, 0, 0, 0, 0x07000005 };   // cancelId[5]: word 0 set by attr at load (command C_COMMAND, gun
                                                             // C_GUN, melee C_NORM0), or C_ALL; as the game's own rows
    std::vector<Follows> follows;           // the string position: resolved to ids across the loaded files (MoveDef D22)
    std::vector<Window> windows;
};

struct Slot {                                           // <slot dir= block=>: the LMT block (in <lmt bank=>) per direction
    int dir = 0; int block = 0;
    float speed = -1.0f;                                // speed= / rise=: this direction's <launch> values (Gerb's up / down
    bool has_rise = false; float rise = 0.0f;           // jumps), < 0 / absent = the launch's
    bool has_roll = false; float roll = 0.0f;           // effect_roll=: the take-off effect's roll for this direction (the dive's 180)
    int damage_type_b = -1;                             // damage_type_b=: the <shell>s' reaction for this direction (-1 = the shell's)
};

struct AttackFields {                                   // kAttackStatus values given in the file, < 0 = not given
    int damage_type = -1, damage_type_b = -1, level_i = -1, level_b = -1, attack_id = -1, range_type = -1, hit_stop = -1,
        hitmark = -1, hit_se = -1, attack_flag = -1, blown_angle = -1, element = -1;
    float damage = -1.0f, stylish_point = -1.0f, stylish_timer = -1.0f, dt_add = -1.0f;
};

struct Attack : AttackFields {                          // <attack name= [atk= entry=] .../> under <move> (D25): attack data for
    std::string name;                                   // the file's <shell attack=>s; without atk= / entry= it is defined by
    std::string atk;                                    // its values alone (the rest from kDefaultAttack, MoveDefShell.cpp),
    int entry = -1;                                     // with them it is that .atk entry with the values as overrides
    std::string entry_name;                             // entry="Dropkick": the entry by its mAsName
};

struct Shell : AttackFields {                           // <shell>: a code-defined attack capsule riding the player (D18, GerbShell's recipe)
    bool in_launch = false;                             // inside <launch>: spawned at the launch, along its direction
    float frame = 0.0f;                                 // in a <stage>: the motion frame it spawns at (once per entry)
    char atk[128] = "";                                 // rAttackStatusData path without extension (default Collision\pl000 / pl006)
    int entry = 0;                                      // the .atk entry copied into the group
    char entry_name[16] = "";                           // entry="Dropkick": the entry by its mAsName instead of its index
    std::string attack;                                 // attack="name": a <attack> of the file (resolved at load)
    bool defined = false;                               // the attack is defined in the file: no entry is read
    char as_name[16] = "";                              // its name (mAsName, which the style display shows)
    bool explicit_file = false;                         // atk= / entry= given on the shell itself
    int kind = 1;                                       // cCollisionGroup::mKind (1 = a player shell)
    uint32_t vsattr = 0;                                // 0 = the game's table for the kind
    int unit_line = 0x12;
    float radius = 60.0f, length = 120.0f, height = 80.0f, life = 90.0f;   // cm, cm along the direction, cm above the feet, ticks
    int knock = 0;                                      // 0 direction (ANG along the move's direction), 1 facing (ANG), 2 away (POS)
    float knock_angle = 0.0f;                           // degrees added to the knock yaw (0 / 1)
    bool one_hit = false, show = false;
    // the AttackFields are the kAttackStatus overrides, < 0 = the entry's (or the <attack>'s)
};

struct Cancel {                                         // <cancel frame= kind= categories=>
    float frame = 0.0f;
    uint8_t mode = 0x10;                                // 0x10 open, 0x20 close, 0x30 buffer
    std::vector<int> categories;                        // CANCEL_NO values; empty = every category
};

struct Trigger {                                        // <trigger byte= value= frame=>: a .ctn contact byte (set 0) for <next on="contact">
    float frame = 0.0f;
    int byte = 4;                                       // info index: 0 atck, 1 free2, 2 camVib, 3 free1, 4 free0, 5 padVib
    uint8_t value = 1;
};

struct Next {                                           // <next ... to=>: a stage transition, checked in order every tick
    std::string to;                                     // "exit", or a move name (same character; "move:name" accepted)
    float frame = -1.0f;                                // frame="N": the motion frame has reached N (a looping block wraps: N past its end never fires)
    int ticks = -1;                                     // ticks="N": N ticks since the stage started (overlays: since its motion started)
    bool motion_end = false;                            // on="motion_end"
    bool landing = false;                               // on="landing": vel.y <= 0 and ground contact
    bool always = false;                                // on="always"
    int byte = -1; int value = 0;                       // byte="free0" value="2": that contact byte equals value
    uint32_t button = 0; bool held = false;             // button="melee" [held="true"]: pressed this tick, or held
    bool wall = false;                                  // wall="true": a wall 45 cm up within 100 cm ahead (uPlayer::checkStingerWall)
    float fall_interp = -1.0f;                          // to="exit" in the air: the fall's blend (default 20)
    int fall_gravity_mode = 0;                          // fall_gravity: 0 the player's, 1 "keep" (the stage's gravity now), 2 a number
    float fall_gravity = 0.0f;
    bool held_since = false;                            // held="since_start": held on every tick since the move started
                                                        // from its row (hand-offs carry it: SE's hold latches)
    int idle = -1;                                      // button= with idle="N": that button has NOT been pressed for N ticks (a mash that stopped)
    bool stick_neutral = false;                         // stick="neutral": mAnlgPow == 0
    bool hit = false;                                   // hit="true": the move's attack has hit since its entry began (the
                                                        // base's hitMessage flag, cleared by every new action)
    int hit_from = -1;                                  // hit_from="N" (implies hit): the first hit of the stage landed on
                                                        // its tick N or later (an enemy hit in the first ticks, e.g. one
                                                        // the move starts beside and leaves, doesn't count)
    int presses = -1;                                   // presses="N" within="M" button=: at least N presses of that button
    int within = 0;                                     // in the player's last M ticks of game time, whatever moves ran
                                                        // (a row entry counts the presses of the move before it)
    int presses_below = -1;                             // presses_below="N" within="M" button=: fewer than N presses there
                                                        // (SE's mash end: CMD_RENDA_SHORT_LV0 off = under 3 in 30)
};

struct FxEvent {                                        // <effect> / <se> / <kill_effect> / <finish_effect> / <shape> / <shape_stop>
                                                        // in a <stage>: fired by frame
    enum Kind { EFFECT = 0, SE = 1, KILL = 2, FINISH = 3, SHAPE = 4, SHAPE_STOP = 5, WEAPON_MOTION = 6 } kind = EFFECT;
    // WEAPON_MOTION (<weapon_motion frame= block= | motion= [weapon_class=] [start=] [loop=]>): plays a motion on the held
    // weapon: block N of the <lmt weapon=> file, or motion= (bank:slot) of the weapon's own banks; the mirroring of
    // <lmt weapon=> stops for the rest of the entry. start= / loop= as for <shape>.
    int weapon_block = -1, weapon_motion = -1;
    std::string weapon_class;                           // "" = any held weapon (motion=), else that DTI class or derived
    float frame = 0.0f;
    bool repeat = false;                                // repeat="loop": re-armed when the motion frame wraps (a looping block)
    int list = -1, index = 0;                           // EFFECT by list / index of the effect table ...
    std::string efl;                                    // ... or by .efl path (effect_generator)
    std::string joint = "self";                         // self | weapon (the held weapon unit)
    int32_t group = -1;                                 // spawn masks: -1 = all
    int32_t material = -1;                              // -1 = all, -2 = "ground" (getEfctMtrlFlg under the player)
    int unit_line = 0x14;
    int type = 0, id = -1;                              // uPlayer::setEffect registration (id -1 = unnamed); KILL / FINISH: the id
    // SHAPE / SHAPE_STOP: a morph-target animation (.shw) on one of the model's four weight lists (sdk/ModelShape.hpp); the
    // model needs its .shp from a ModelExtension <shape>
    std::string shw;
    int shape_list = 1;                                 // list= 0-3 (ModelExtension's <shape shw=> is list 0)
    float speed = 1.0f, rate = 1.0f, start = 0.0f;      // speed=, rate=, start= (the .shw frame it starts on)
    bool loop = false;                                  // loop="true": keeps playing after the move
    bool hold = false;                                  // hold="true" (with loop false): keeps its last frame's weights; else
                                                        // the list is stopped at its end (ModelExtension's runner)
    int on = 0;                                         // on= 0 body (the player), 1 face (mpFaceMdl), 2 coat (mpCoatMdl),
                                                        // 3 weapon (the held weapon unit, a uModel)
};

struct Fx {                                             // <effect stay> / <se> inside <launch>
    bool effect = false; int list = 0, index = 0; float tilt = 0.0f, roll = 0.0f;
    bool se = false; int se_id = 0;
};

struct Launch {                                         // <launch>: the ballistic jump (Gerb / DanteAirDodge)
    bool present = false;
    float frame = 0.0f;
    std::string direction = "stick";                    // stick | facing | vertical (up on the ground, down in the air)
    float speed = 0.0f, rise = 0.0f, gravity = 0.0f, max_fall = 30.0f, side_angle = 50.0f;
    bool keep_speed = false;                            // speed="keep": the horizontal move speed stays (mMoveVel, mAddSpd),
                                                        // vel.xz = 0, the jump direction = mRotate.mTarget (SE setJumpStat)
    bool carry = false;                                 // speed="carry": keep_speed, but the jump direction stays the way he
                                                        // was moving (a <drift angle="travel"> carries him on: inertia)
    float carry_share = 1.0f;                           // carry="0.2": the share of the speed he keeps (with speed="carry")
    int face = 0;                                       // face="true" 1: turn toward forward / left / right (a back jump keeps
                                                        // facing, as Gerb's); "all" 2: back too; "false" 0
    Fx fx;
};

struct AirJump {                                        // <air_jump cost= required= suppress_air_hike= per_air=>
    int cost = 0;                                       // mWJumpCnt += cost at entry
    bool required = false;                              // the move needs an air jump left to start
    bool suppress_air_hike = false;                     // the air hike steps aside for this move's jump press
    int per_air = 0;                                    // starts between landings, 0 = no cap
};

struct SpeedRange {                                     // <speed from= to= value=>: the motion's speed while its frame is in [from, to)
    float from = 0.0f, to = 0.0f, value = 1.0f;
};

// <ground from= to= speed= mul= angle=> / <drift ...>: SE's per-tick horizontal move (Vibed/Vergil/se_physics.md):
// each tick the motion's frame is in [from, to), mMoveVel = (speed, or the one he has with speed="keep") x mul, then
// <ground>: the ground snap + uPlayer::moveGround (the floor's slope) toward the angle; <drift>: uPlayer::calcSpeedXZ
// (one tick of mAddSpd: the air). Rasen Tensho's wind-up and air drift, Rapid Slash's dash.
struct MoveRange {
    float from = 0.0f, to = 1e9f;
    float speed = -1.0f;                                // < 0: keep mMoveVel
    float mul = 1.0f;
    bool target = false;                                // angle="target": mRotate.mTarget; "facing" (default): mRotate.mNow
    bool travel = false;                                // angle="travel": mJump.moveAng, the way he is moving
    bool air = false;                                   // <drift>
};

struct GravityEvent {                                   // <gravity frame= value=>: the stage's gravity from that frame
    float frame = 0.0f;
    bool fall = false;                                  // value="fall": the player's fall gravity (pl_param[94], -1.5)
    float value = 0.0f;
};

struct AttrEvent {                                      // <attr frame= value=>: the lower motion's attribute from that frame
    float frame = 0.0f;
    uint32_t attr = 1;
};

struct StatusEvent {                                    // <status frame= value="jump|land">: SE's setJumpStat(1) /
    float frame = 0.0f;                                 // setLandStat(1) from that frame
    bool jump = true;
};

struct Stage {
    std::string name;
    int motion = -1;                                    // motion="bank:slot" as a word, when no <slot>s (a vanilla motion)
    int block = -1;                                     // block="N": block N of the move's own <lmt>, when no <slot>s
    int ctn_bank = -1, ctn_slot = -1;                   // ctn="bank:slot": the vanilla .ctn script borrowed for the motion
    uint32_t attr = 1;                                  // the request's attribute word (1 = A_NULL_TRANS_OFF)
    float interp = 4.0f, start = 0.0f, speed = 1.0f;
    bool stop = false;                                  // stop="true": zero the velocity / acceleration at entry (a stationary move)
    bool stop_vel = false;                              // stop="vel": SE's clearSpd: velocity / acceleration only, the move
                                                        // speed (mMoveVel) carries on (a dash into the next stage)
    bool status_jump = false;                           // status="jump": set AST_JUMP at the launch
    std::string land = "exit";                          // what a landing does: exit (setActionLand) | none
    bool enemy_step = true;                             // the enemy step can interrupt from frame 0 (checkEmJumpBegin)
    uint32_t eat_press = 0;                             // eat_press="jump": button bits eaten until released after entry
    int watchdog = 60;                                  // ticks without motion progress before the move bails out
    float lockon_turn = -1.0f;                          // lockon_turn="deg": at entry, turn toward the lock-on target (or the stick) at that many degrees a frame; < 0 = no
    std::vector<SpeedRange> speeds;                     // sorted by from at load
    std::vector<Slot> slots;
    std::vector<Cancel> cancels;                        // sorted by frame at load
    std::vector<Trigger> triggers;                      // sorted by frame at load
    std::vector<Next> nexts;
    std::vector<FxEvent> fx;                            // the runtime timeline, sorted by frame at load
    Launch launch;
    AirJump air_jump;
    std::vector<MoveRange> moves;                       // <ground> / <drift>, in file order
    std::vector<AttrEvent> attrs;                       // <attr>s, sorted by frame at load
    std::vector<GravityEvent> gravities;                // <gravity>s, sorted by frame at load (32 at most)
    std::vector<StatusEvent> statuses;                  // <status>es, sorted by frame at load (32 at most)
    bool wait_turn = false;                             // wait_turn="true": the motion holds its first frame until the
                                                        // lock-on turn (lockon_turn) has finished (SE UpSword phase 1)
    float near_dist = -1.0f;                            // near_target="cm": every tick, within that XZ distance of the
    uint32_t near_attr = 1;                             // lock-on target set near_attr (default null_trans_off), else clear it
    bool stinger = false;                               // stinger_jump="xz y add": the stinger jump off a ledge (DX9
    float stinger_xz = 0.0f, stinger_y = 0.0f, stinger_add = 0.0f;   // uPlayer::checkStingerJump), its speeds
    float stinger_from = 0.0f;                          // stinger_from="frame": armed from that frame
    std::vector<Shell> shells;                          // in the stage and in its <launch>
};

struct Lmt {                                            // <lmt path= [coat=] [weapon= weapon_class=] [bank=]>
    int bank = -1;                                      // no bank = placed by the motion registry (sdk/MotionRegistry.hpp);
    std::string path;                                   // bank 10-14 = loaded into that bank
    std::string coat;                                   // the coat's LMT, block j playing with block j of path (the game
                                                        // mirrors the body's motion word onto the coat; Dante's DT coat too)
    std::string weapon;                                 // the held weapon's LMT, block j played on the weapon while the
    std::string weapon_class;                           // stage plays block j of path, when the held weapon is of this class
                                                        // (DTI name, derived classes too: "uPlWpGilgamesh")
};

struct File {
    std::string source;                                 // the file path
    bool commands_only = false;                         // a <commands character=> file: shared <command>s, no move
    bool overlay = false;                               // overlay="true": `id` is a VANILLA move; the stage's <next>s run on it (no row, no motion)
    std::vector<uint32_t> extra_ids;                    // ids="28 29": further vanilla ids an overlay covers (a move with several rows)
    std::vector<Command> shared_commands;               // its <command>s (also any extra <command>s of a move file)
    std::string name;
    std::string character_name;                         // character= as written ("pl000", "dante", "pl030")
    int character = -1;                                 // its sdk/PlayerTypes number (0 Nero, 1 Dante, then added ones); -1 unknown
    uint32_t id = 0;                                    // atckId
    int version = 2;
    Lmt lmt;
    Table table;
    Command command;
    std::vector<Stage> stages;
    std::vector<Attack> attacks;                        // its <attack>s (D25)
};

bool load(const char* path, File& out);                 // false + spdlog::error on a missing / malformed file

// name tables shared with the runner
uint32_t button_bits(const char* name);                 // melee 1, gun 2, jump 4, lockon 0x10, style 0x200, or a number
int cancel_category(const char* name);                  // C_NORM0 .. C_ALL, -1 unknown
int contact_byte(const char* name);                     // atck / free2 / camVib / free1 / free0 / padVib -> info index, -1 unknown

} // namespace xmlmove
