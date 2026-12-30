#pragma once
// enemy_classes - enemy classes on the exe's sample enemy uEmSample (Vibed/RE/enemy_machinery.md, Vibed/NGEnemies;
// plugin API 39, api->enemies).
//
// uEmSample (DTI 0xE596A8, 0x20E0 bytes, vtable 0xBD9030, 105 slots) is a complete enemy in the shipped exe: think
// tables, walk / turn / attack / guard states, and the generic damage / blown / High Time / air / grab / die states with
// DMC4's damage messages. A class here is a uEmSample object with the class's fields after it and its own copy of the
// vtable:
// - slot 5 setup: uEmSample's (em000's paths; while it runs, the class's redirects swap a requested path for the
//   class's: sdk/ResourceHooks), then the class's setup;
// - slot 30 main: uEmSample's (its states 1-17 run, 10-17 being DMC4's damage handling), then the class's update. The
//   class's own states are 18 and up: uEmSample's state switch has no case for them, so only the update runs them
//   (before it, uEm019_00::updatePos 0x66F740 as uEmSample's states end with: velocity / acceleration into position);
// - slot 0 the deleting destructor: the class's destroy first;
// - uEmSample::checkAction 0x72BF50 (each state's "what next" at its motion's end; usercall eax = the enemy) asks the
//   class's think first: a state > 0 is requested, 0 lets uEmSample's think tables decide.
// The state is byte +0x14 (its phase +0x15); a request is the dword +0xEA0 (state, phase 0), applied by uActor::move
// 0x4A7399 on the next frame.
// Each class is also a class of the game's own tree (sdk/DtiNodes), "u" + its name under uEmSample: a .pla (a room's enemy
// set scr\\st<N>\\data\\emset<N>) creates it like any stock enemy, and uEnemy's mEnemyCreateData places it (mPos, mRotY,
// mAimPlayer; mAppearType stays 0; mParam[3] is the class's own, create_param). Spawning from code is dmc4_hook EnemySpawn's route: the object, its spawn coordinates (+0x1380)
// and appear type (+0x1398) before it joins line 15 (without them it falls through the floor).
#include <cstdint>
#include <string>
#include <vector>

namespace enemy_classes {

struct Redirect {
    std::string from;   // a path uEmSample's setup requests ("model\\game\\em000\\em000")
    std::string to;     // the class's file instead
};

struct StepPoint {
    int joint = 0;
    float radius = 0.0f;
    float offset[3] = {0.0f, 0.0f, 0.0f};
};

struct Class {
    std::string name;
    std::vector<StepPoint> step_points;   // installed on each enemy after uEmSample's setup (the game's step table)
    uint32_t fields_size = 0;
    std::vector<Redirect> redirects;
    void (*setup)(uintptr_t enemy, void* fields, void* user) = nullptr;
    void (*update)(uintptr_t enemy, void* fields, float delta, void* user) = nullptr;
    int (*think)(uintptr_t enemy, void* fields, void* user) = nullptr;
    void (*destroy)(uintptr_t enemy, void* fields, void* user) = nullptr;
    int (*attacked)(uintptr_t enemy, void* fields, void* user) = nullptr;   // 1 = guard (uEmSample's answer); none = ignore
    void* user = nullptr;
};

constexpr uint32_t kSampleSize = 0x20E0;
constexpr int kFirstOwnState = 18;

int add(const Class& cls);                        // the class id, -1 when it can't (hooks)
void create_nodes();                              // the classes' DTI nodes (Rooms, once the game's tree is there)
std::string unit_name(int id);                    // the name a .pla uses ("uTacticalNinja"), empty = no such class
uint32_t create_param(uintptr_t enemy, int index);   // mEnemyCreateData.mParam[0-2] of its .pla unit, 0 when spawned by code
uintptr_t spawn(int id, const float pos[3]);      // a new enemy of the class on line 15, 0 = failed
int class_of(uintptr_t enemy);                    // -1 for any other unit
void* fields(uintptr_t enemy);                    // nullptr for any other unit
constexpr uintptr_t kDamageOffset = 0x1504;       // its uDamage (uEmSample's; its enemy id is em000's, whose is at 0x152C)
int state(uintptr_t enemy, int* phase);           // byte +0x14 (and +0x15); 17 (dying) from the moment it is killed
void request_state(uintptr_t enemy, int state);   // applied next frame, phase 0; a dead enemy only takes 17
void set_phase(uintptr_t enemy, int phase);
bool play(uintptr_t enemy, int motion, float interp, float start, float speed);   // uModel::setMotionEx, layer 0
bool motion_end(uintptr_t enemy);                 // vtable +0x128
float motion_frame(uintptr_t enemy);              // its body motion's frame (+0x348)
// the room's route graph: set_route loads an rRouteNode (nullptr = the room's scr\\st<room>\\data\\st<room>-ground-00)
// into uEmSample's route member, after which its preMain keeps a path to the player; path_goal steps along it and
// gives the next node's centre (false: no route file, no path yet, or the player is in reach without one)
bool set_route(uintptr_t enemy, const char* path);
bool path_goal(uintptr_t enemy, float* out3);
// its uCollisionMgr's ground check (mCheckGroundEnable): on 0 / 1, -1 = unchanged; returns the old value, -1 = not ours
int ground_check(uintptr_t enemy, int on);
int wall_check(uintptr_t enemy, int on);   // mCheckWallEnable, the same way
bool stage_body(uintptr_t enemy, float radius, float height);   // the capsule the stage stops, from its feet up
int over_ledges(uintptr_t enemy, int on);  // mFall: the ledge walls don't stop it, the same way
bool set_hit_points(uintptr_t enemy, float points);   // life and maximum; false: not ours, or dead
bool kill(uintptr_t enemy);   // outright, no hit: its dying state starts
// DMC4's attack turns (sEnemyCtrl's permits, Vibed\RE\think_mgr.md): one of its set's for `frames` (0 = only asks whether one is
// free): 1 granted, 0 none free, -1 it has no set or no list of turns
int attack_turn(uintptr_t enemy, float frames);
void attack_turn_end(uintptr_t enemy);
float yaw(uintptr_t enemy);                       // its facing, radians about +Y (from uCoord::mQuat +0x40)
void set_yaw(uintptr_t enemy, float yaw);
void velocity(uintptr_t enemy, float* out3);             // uActor::mVel +0xEC0
void set_velocity(uintptr_t enemy, const float* vel3);
void set_acceleration(uintptr_t enemy, const float* acc3);   // +0x1F90 (uEm019_00::updatePos's)
// the hit that last landed: the attack entry (a kAttackStatus, 0x58 bytes) of the attacker's group, copied as
// uDamage::calc sends the enemy its contact message (vtable slots 48 hit, 49 interrupt, 50 blown)
struct Hit {
    char name[16];
    float damage;
    int attack_level, attack_level_interrupt, attack_level_blown;
    int damage_type, damage_type_interrupt, damage_type_blown;
    int blown_angle_type;
    uintptr_t attacker;
    int kind;          // 0 a hit under its thresholds, 1 interrupt, 2 blown
    uint32_t serial;   // counts the enemy's hits
    float knock_direction[3];   // uActor::mDamageVec +0x12F0 as the message came
};
bool last_hit(uintptr_t enemy, Hit& out);
// where that hit landed, how far the attacking shape came to it there in the last tick, and the struck joint's number (-1 = none)
bool last_hit_point(uintptr_t enemy, float* point3, float* swing3, int* joint);
bool body_spray(uintptr_t enemy, bool on);        // the Scarecrow's straw on every hit (uEmSample's damage effects)
int action_status(uintptr_t enemy);               // +0xEA8
void set_action_status(uintptr_t enemy, int status);

} // namespace enemy_classes
