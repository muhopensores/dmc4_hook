#include "EnemyClasses.hpp"
#include "BladePath.hpp"
#include "../dev/decals/Decals.hpp"
#include "Devil4.hpp"
#include "DtiNodes.hpp"
#include "sMediator.hpp"
#include "ResourceHooks.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <cmath>
#include <cstdio>
#include <windows.h>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <memory>

namespace enemy_classes {
namespace {

constexpr uintptr_t kSampleVtable = 0x00BD9030;
constexpr uintptr_t kSampleDti = 0x00E596A8;      // uEmSample::DTI
constexpr uintptr_t kCreateParams = 0x13A8;       // mEnemyCreateData (+0x1370) .mParam[3] +0x38
constexpr int kSampleSlots = 105;
constexpr uintptr_t kSampleCtor = 0x0072B330;     // this in esi
constexpr uintptr_t kCheckAction = 0x0072BF50;    // usercall: eax = the enemy, edi = its cThinkMgr
constexpr uintptr_t kUpdatePos = 0x0066F740;      // uEm019_00::updatePos: eax = the actor (velocity, acceleration -> position)
constexpr uintptr_t kQuat = 0x40;                 // uCoord::mQuat (x y z w)
constexpr uintptr_t kSetMotionEx = 0x009F9FD0;    // eax motion, edx layer, xmm1 interp, xmm3 speed; stack this, start, attr
constexpr uintptr_t kUnitAllocator = 0x00E1434C;  // the Unit heap (vtable slot 5: alloc(size, align))
constexpr uintptr_t kSpawnCoords = 0x1380, kAppearType = 0x1398, kStateByte = 0x14, kPhaseByte = 0x15,
                    kStateRequest = 0xEA0, kDeltaTime = 0x10, kTrackedMotion = 0x2010;
// its damage block (uDamage): hit points +0x18, maximum +0x1C, dead +0x8C (uDamage::calc 0x51C11D). Once dead,
// uEmSample::damageMessage 0x72EFA0 ignores every hit; dieMessage 0x72F280 only *requests* the dying state (+0xEA0), so
// any request made after it brought the enemy back: fighting on, no damage taken, no reactions (the user, 2026-12-26)
constexpr uintptr_t kDamageBlock = 0x1504, kHitPoint = kDamageBlock + 0x18, kMaxHitPoint = kDamageBlock + 0x1C, kDead = kDamageBlock + 0x8C;
constexpr int kDyingState = 17;
constexpr int kEnemyLine = 15;
constexpr int kSlotSetup = 5, kSlotMain = 30, kSlotDestructor = 0, kSlotMotionEnd = 74;
constexpr int kSlotAttackMessage = 44;   // uEmSample::attackMessage 0x72F260 (thiscall, 2 args, retn 8): guard, state 7
// the contact messages uDamage::calc 0x51BE10 sends the enemy it hit (thiscall: attacker's group, own group; retn 8),
// one a hit: 48 a hit under its interrupt / blown thresholds (0x51C41D; uEmSample's is an empty stub), 49
// interruptMessage 0x72F0F0 (0x51C4C8: damage state 10 / 13), 50 blownMessage 0x72F130 (0x51C48A: uEmSample acts only on
// knock kinds 4 / 5 and push shells, so Streak, Calibur, Shuffle change nothing there)
constexpr int kSlotHitMessage = 48, kSlotInterruptMessage = 49, kSlotBlownMessage = 50;
constexpr int kSlotBusterMessage = 87, kSlotSnatchMessage = 88;   // Nero's grabs (their thunks name the slots by number)

struct Registered {
    Class cls;
    dti_nodes::Node node = {};          // in the game's class tree, for .pla files
    void* node_table[2] = {};
    std::string node_name;
    uintptr_t table[kSampleSlots] = {};
    std::vector<uint32_t> step_table;   // the game's layout: 8 dwords a point, a joint of -1 ends it
};

// the step points (uActor::isEmJump 0x4AB170 / calcEmJumpMask): +0x1318 the table (32 bytes a point: joint, radius,
// two unread words, offset x y z, an unread word; joint -1 ends it), +0x131C the mask of live points, +0x1320 on
constexpr uintptr_t kStepTable = 0x1318, kStepMask = 0x131C, kStepOn = 0x1320;
void build_step_table(Registered& entry) {
    entry.step_table.clear();
    for (const StepPoint& point : entry.cls.step_points) {
        uint32_t words[8] = {};
        words[0] = static_cast<uint32_t>(point.joint);
        std::memcpy(&words[1], &point.radius, 4);
        std::memcpy(&words[4], point.offset, 12);
        const float one = 1.0f;
        std::memcpy(&words[7], &one, 4);
        entry.step_table.insert(entry.step_table.end(), words, words + 8);
    }
    const uint32_t end[8] = {0xFFFFFFFFu, 0, 0, 0, 0, 0, 0, 0};
    entry.step_table.insert(entry.step_table.end(), end, end + 8);
}
void install_step_points(uintptr_t enemy, const Registered& entry) {
    const size_t count = entry.cls.step_points.size();
    if (!count || count > 31) return;
    *reinterpret_cast<uintptr_t*>(enemy + kStepTable) = reinterpret_cast<uintptr_t>(entry.step_table.data());
    *reinterpret_cast<uint32_t*>(enemy + kStepMask) = (1u << count) - 1u;
    *reinterpret_cast<uint8_t*>(enemy + kStepOn) = 1;
}
std::deque<Registered> g_classes;
uintptr_t g_sample[kSampleSlots] = {};
std::unique_ptr<FunctionHook> g_check_action_hook;
uintptr_t g_check_action_original = 0;
thread_local const Registered* g_setting_up = nullptr;   // the class whose setup is running on this thread

template <typename T> T& at(uintptr_t base, uintptr_t offset) { return *reinterpret_cast<T*>(base + offset); }

const Registered* registered_of(uintptr_t enemy) {
    if (!enemy) return nullptr;
    const uintptr_t vtable = at<uintptr_t>(enemy, 0);
    for (const Registered& entry : g_classes)
        if (vtable == reinterpret_cast<uintptr_t>(entry.table)) return &entry;
    return nullptr;
}

bool dead(uintptr_t enemy) { return at<uint8_t>(enemy, kDead) != 0; }
// a dead enemy stays dying, whatever asked for another state since (uEmSample's own grab states included)
void keep_dying(uintptr_t enemy) {
    if (dead(enemy) && at<uint8_t>(enemy, kStateByte) != kDyingState && at<uint8_t>(enemy, kStateRequest) != kDyingState)
        at<uint32_t>(enemy, kStateRequest) = kDyingState;
}

// ---- the replaced slots ----
void __fastcall s_setup(uintptr_t enemy, void*) {
    const Registered* entry = registered_of(enemy);
    g_setting_up = entry;
    reinterpret_cast<void(__fastcall*)(uintptr_t, void*)>(g_sample[kSlotSetup])(enemy, nullptr);
    g_setting_up = nullptr;
    if (entry) install_step_points(enemy, *entry);
    if (entry && entry->cls.setup) entry->cls.setup(enemy, reinterpret_cast<void*>(enemy + kSampleSize), entry->cls.user);
}
void __fastcall s_main(uintptr_t enemy, void*) {
    reinterpret_cast<void(__fastcall*)(uintptr_t, void*)>(g_sample[kSlotMain])(enemy, nullptr);
    const Registered* entry = registered_of(enemy);
    if (entry && at<uint8_t>(enemy, kStateByte) >= kFirstOwnState) {   // as uEmSample's states end
        const uintptr_t update_pos = kUpdatePos;
        __asm {
            pushad
            mov eax, enemy
            call update_pos
            popad
        }
    }
    if (entry && entry->cls.update)
        entry->cls.update(enemy, reinterpret_cast<void*>(enemy + kSampleSize), at<float>(enemy, kDeltaTime), entry->cls.user);
    if (entry) keep_dying(enemy);
}
// the attacking group of the last attack that hit each class enemy (the contact messages): its attack entry is a copy in
// the group at +0xA4 (uDamage::calc 0x51BE4C: lea ebp, [group + 0A4h], the kAttackStatus it applies)
constexpr uintptr_t kGroupAttackStatus = 0xA4;
constexpr size_t kAttackStatusSize = 0x58;
// ... copied when the message comes (the group can be gone later: a finished move, a shell; reading through a kept
// pointer crashed in an enemy's update, the user's test 2026-12-18), with the attacker: [[group + 0x98] + 0xD8], as
// uDamage::calc 0x51BE2C / 0x51BE3A takes it
constexpr uintptr_t kGroupOwner = 0x98, kOwnerActor = 0xD8;
struct AttackCopy {
    uint8_t status[kAttackStatusSize];
    uintptr_t attacker;
    int kind;          // 0 hit, 1 interrupt, 2 blown, 3 the Snatch reached it, 4 a Buster's grab reached it (no damage)
    uint32_t serial;   // counts its hits
    float knock[3];    // the victim's mDamageVec as the message came
    float point[3], swing[3];   // last_hit_point
    int joint;
};
std::unordered_map<uintptr_t, AttackCopy> g_attacks;
// uActor::mDamageVec: the knock direction uActor::calcDamageVec 0x4A9BD0 works out before the damage messages (by the
// attack's blown angle type: 0 from the attacker's position to the victim, 1 the attacker's facing), unit length
constexpr uintptr_t kDamageVec = 0x12F0;
// where a group was struck (world; uDamage reads it, and uEnemy::damageMessage 0x7334C0 copies it onto the enemy, but only after
// these messages) and the shape struck: +0x4 its .col entry, +0x4 there the joint's number
constexpr uintptr_t kGroupContact = 0x30, kGroupStruck = 0x40;

// a contact message: the hit remembered for last_hit (the attacker's group comes first)
void __cdecl record_hit(uintptr_t enemy, uintptr_t attacker_group, uintptr_t own_group, int kind) {
    if (!registered_of(enemy) || !attacker_group) return;
    AttackCopy& copy = g_attacks[enemy];
    std::memcpy(copy.status, reinterpret_cast<const void*>(attacker_group + kGroupAttackStatus), kAttackStatusSize);
    const uintptr_t owner = at<uintptr_t>(attacker_group, kGroupOwner);
    copy.attacker = owner ? at<uintptr_t>(owner, kOwnerActor) : 0;
    copy.kind = kind;
    ++copy.serial;
    for (int axis = 0; axis < 3; ++axis) {
        copy.knock[axis] = at<float>(enemy, kDamageVec + 4 * axis);
        copy.point[axis] = own_group ? at<float>(own_group, kGroupContact + 4 * axis) : 0.0f;
    }
    const uintptr_t struck = own_group ? at<uintptr_t>(own_group, kGroupStruck) : 0;
    const uintptr_t entry = struck ? at<uintptr_t>(struck, 4) : 0;
    copy.joint = entry ? at<int32_t>(entry, 4) : -1;
    blade_path::through(attacker_group, copy.point, copy.swing);
}
// the three messages: the hit recorded, then uEmSample's own with every register as it came
__declspec(naked) void s_hit_message() {
    __asm {
        pushad
        push 0
        push dword ptr [esp + 0x2C]             // its own group
        push dword ptr [esp + 0x2C]             // the attacker's
        push ecx
        call record_hit
        add esp, 16
        popad
        jmp dword ptr [g_sample + 4 * 48]
    }
}
__declspec(naked) void s_interrupt_message() {
    __asm {
        pushad
        push 1
        push dword ptr [esp + 0x2C]             // its own group
        push dword ptr [esp + 0x2C]             // the attacker's
        push ecx
        call record_hit
        add esp, 16
        popad
        jmp dword ptr [g_sample + 4 * 49]
    }
}
__declspec(naked) void s_blown_message() {
    __asm {
        pushad
        push 2
        push dword ptr [esp + 0x2C]             // its own group
        push dword ptr [esp + 0x2C]             // the attacker's
        push ecx
        call record_hit
        add esp, 16
        popad
        jmp dword ptr [g_sample + 4 * 50]
    }
}
// Nero's grabs reaching it: uEnemy::grabMessage 0x734EE0 (slot 55) asks, by the attacker's group kind,
// - 5, the Snatch (the long grab): slot 88 (+0x160; thiscall: the right hand, the attacker's group, the victim's
//   group; retn 0Ch); uEmSample's (0x72F2A0, grabLongMessage) starts its grabFar state when it may;
// - 6, the Buster (the short grab), when the player's Buster target is this enemy: slot 87 (+0x15C; thiscall: the
//   player, the attacker's group, the victim's group); uEmSample's (0x726A00) is a stub returning 0 = not grabbed, so
//   a Buster only bounces off these classes.
// Both are recorded (kinds 3 and 4) for the class to act on, then uEmSample's own runs
__declspec(naked) void s_snatch_message() {
    __asm {
        pushad
        push 3
        push dword ptr [esp + 0x30]
        push dword ptr [esp + 0x30]
        push ecx
        call record_hit
        add esp, 16
        popad
        jmp dword ptr [g_sample + 4 * 88]
    }
}
__declspec(naked) void s_buster_message() {
    __asm {
        pushad
        push 4
        push dword ptr [esp + 0x30]
        push dword ptr [esp + 0x30]
        push ecx
        call record_hit
        add esp, 16
        popad
        jmp dword ptr [g_sample + 4 * 87]
    }
}

// an attack is coming at it (sent as the attack swings, hit or not): the class decides whether uEmSample answers
// (state 7, its guard)
void __fastcall s_attack_message(uintptr_t enemy, void*, uintptr_t attacker_group, uintptr_t own_group) {
    const Registered* entry = registered_of(enemy);
    const bool guard = entry && entry->cls.attacked &&
                       entry->cls.attacked(enemy, reinterpret_cast<void*>(enemy + kSampleSize), entry->cls.user) != 0;
    if (guard)
        reinterpret_cast<void(__fastcall*)(uintptr_t, void*, uintptr_t, uintptr_t)>(g_sample[kSlotAttackMessage])(
            enemy, nullptr, attacker_group, own_group);
}
void* __fastcall s_destructor(uintptr_t enemy, void*, int flags) {
    decals::forget_model(enemy);
    const Registered* entry = registered_of(enemy);
    g_attacks.erase(enemy);
    if (entry && entry->cls.destroy) entry->cls.destroy(enemy, reinterpret_cast<void*>(enemy + kSampleSize), entry->cls.user);
    return reinterpret_cast<void*(__fastcall*)(uintptr_t, void*, int)>(g_sample[kSlotDestructor])(enemy, nullptr, flags);
}

// while a class's setup runs: its redirects (path only: em000's Collision path names all four collision files)
void redirect_paths(uintptr_t* args) {
    const Registered* entry = g_setting_up;
    if (!entry || args[1] < 0x10000) return;
    const char* path = reinterpret_cast<const char*>(args[1]);
    for (const Redirect& redirect : entry->cls.redirects)
        if (_stricmp(path, redirect.from.c_str()) == 0) {
            args[1] = reinterpret_cast<uintptr_t>(redirect.to.c_str());
            return;
        }
}

// uEmSample::checkAction: the class's think first
int g_think_taken = 0;
int __cdecl think_for(uintptr_t enemy) {
    const Registered* entry = registered_of(enemy);
    if (!entry || !entry->cls.think) return 0;
    const int next = entry->cls.think(enemy, reinterpret_cast<void*>(enemy + kSampleSize), entry->cls.user);
    if (next <= 0) return 0;
    request_state(enemy, next);
    return 1;
}
__declspec(naked) void check_action_detour() {
    __asm {
        pushad
        push eax
        call think_for
        add esp, 4
        mov g_think_taken, eax
        popad
        cmp g_think_taken, 0
        jne taken
        jmp g_check_action_original
    taken:
        ret
    }
}

bool install() {
    static int state = 0;
    if (state) return state > 0;
    state = -1;
    blade_path::install();
    std::memcpy(g_sample, reinterpret_cast<const void*>(kSampleVtable), sizeof g_sample);
    if (!resource_hooks::install() || !resource_hooks::add_before(&redirect_paths)) {
        spdlog::error("EnemyClasses: no resource hook: enemy classes' files can't be redirected");
        return false;
    }
    auto hook = std::make_unique<FunctionHook>(kCheckAction, reinterpret_cast<uintptr_t>(&check_action_detour));
    g_check_action_original = static_cast<uintptr_t>(hook->get_original());
    if (!g_check_action_original || !hook->create()) {
        spdlog::error("EnemyClasses: failed to hook uEmSample::checkAction ({:x})", kCheckAction);
        return false;
    }
    g_check_action_hook = std::move(hook);
    state = 1;
    return true;
}

// ---- the object, and the class in the game's tree ----
uintptr_t create(const Registered& entry) {
    const uintptr_t allocator = *reinterpret_cast<const uintptr_t*>(kUnitAllocator);
    if (!allocator) return 0;
    const uint32_t size = (kSampleSize + entry.cls.fields_size + 15) & ~15u;
    using AllocFn = void*(__fastcall*)(uintptr_t self, void* edx, uint32_t size, uint32_t align);
    void* memory = reinterpret_cast<AllocFn>((*reinterpret_cast<const uintptr_t* const*>(allocator))[5])(allocator, nullptr, size, 16);
    if (!memory) return 0;
    const uintptr_t ctor = kSampleCtor;
    __asm {
        pushad
        mov esi, memory
        call ctor
        popad
    }
    const uintptr_t enemy = reinterpret_cast<uintptr_t>(memory);
    at<uintptr_t>(enemy, 0) = reinterpret_cast<uintptr_t>(entry.table);
    std::memset(reinterpret_cast<void*>(enemy + kSampleSize), 0, size - kSampleSize);
    return enemy;
}

// newInstance of a class's node: uEnemySetCtrl (sub_738040) / uPlacement put it on its line and fill mEnemyCreateData
void* __fastcall s_new_instance(dti_nodes::Node* node, void*) {
    for (const Registered& entry : g_classes)
        if (node == &entry.node) return reinterpret_cast<void*>(create(entry));
    return nullptr;
}
bool g_nodes_made = false;
void create_node(Registered& entry) {
    auto* sample = reinterpret_cast<dti_nodes::Node*>(kSampleDti);
    entry.node_name = "u" + entry.cls.name;
    if (dti_nodes::find(entry.node_name.c_str())) {
        spdlog::error("EnemyClasses: the game already has a class {}: .pla files can't create this one", entry.node_name);
        entry.node_name.clear();
        return;
    }
    entry.node_table[0] = reinterpret_cast<void* const*>(sample->vtable)[0];
    entry.node_table[1] = reinterpret_cast<void*>(&s_new_instance);
    dti_nodes::construct(&entry.node, entry.node_name.c_str(), sample, (kSampleSize + entry.cls.fields_size + 15) & ~15u);
    entry.node.vtable = entry.node_table;
    spdlog::info("EnemyClasses: {} in the class tree (id {:08x})", entry.node_name, entry.node.id);
}

} // namespace

int add(const Class& cls) {
    if (!install()) return -1;
    g_classes.emplace_back();
    Registered& entry = g_classes.back();
    entry.cls = cls;
    build_step_table(entry);
    std::memcpy(entry.table, g_sample, sizeof entry.table);
    entry.table[kSlotSetup] = reinterpret_cast<uintptr_t>(&s_setup);
    entry.table[kSlotMain] = reinterpret_cast<uintptr_t>(&s_main);
    entry.table[kSlotAttackMessage] = reinterpret_cast<uintptr_t>(&s_attack_message);
    static_assert(kSlotHitMessage == 48 && kSlotInterruptMessage == 49 && kSlotBlownMessage == 50, "the thunks' slots");
    entry.table[kSlotHitMessage] = reinterpret_cast<uintptr_t>(&s_hit_message);
    entry.table[kSlotInterruptMessage] = reinterpret_cast<uintptr_t>(&s_interrupt_message);
    entry.table[kSlotBlownMessage] = reinterpret_cast<uintptr_t>(&s_blown_message);
    entry.table[kSlotSnatchMessage] = reinterpret_cast<uintptr_t>(&s_snatch_message);
    entry.table[kSlotBusterMessage] = reinterpret_cast<uintptr_t>(&s_buster_message);
    entry.table[kSlotDestructor] = reinterpret_cast<uintptr_t>(&s_destructor);
    spdlog::info("EnemyClasses: enemy class {} registered ({} bytes of its own, {} redirect(s))", cls.name, cls.fields_size,
                 cls.redirects.size());
    if (g_nodes_made) create_node(entry);
    return static_cast<int>(g_classes.size()) - 1;
}
void create_nodes() {
    if (g_nodes_made) return;
    g_nodes_made = true;
    for (Registered& entry : g_classes) create_node(entry);
}
std::string unit_name(int id) { return id >= 0 && id < static_cast<int>(g_classes.size()) ? g_classes[id].node_name : std::string(); }
uint32_t create_param(uintptr_t enemy, int index) {
    return registered_of(enemy) && index >= 0 && index < 3 ? at<uint32_t>(enemy, kCreateParams + 4 * index) : 0;
}

uintptr_t spawn(int id, const float pos[3]) {
    if (id < 0 || id >= static_cast<int>(g_classes.size()) || !pos) return 0;
    const uintptr_t enemy = create(g_classes[id]);
    if (!enemy) return 0;
    for (int axis = 0; axis < 3; ++axis) at<float>(enemy, kSpawnCoords + 4 * axis) = pos[axis];
    at<int32_t>(enemy, kAppearType) = 0;
    devil4_sdk::sUnit_spawn(reinterpret_cast<void*>(enemy), kEnemyLine);
    return enemy;
}

int class_of(uintptr_t enemy) {
    const Registered* entry = registered_of(enemy);
    for (size_t index = 0; entry && index < g_classes.size(); ++index)   // a deque: no pointer arithmetic
        if (&g_classes[index] == entry) return static_cast<int>(index);
    return -1;
}
void* fields(uintptr_t enemy) { return registered_of(enemy) ? reinterpret_cast<void*>(enemy + kSampleSize) : nullptr; }

int state(uintptr_t enemy, int* phase) {
    if (!registered_of(enemy)) return -1;
    const int now = at<uint8_t>(enemy, kStateByte);
    if (dead(enemy) && now != kDyingState) {   // killed, its dying state not begun yet
        if (phase) *phase = 0;
        return kDyingState;
    }
    if (phase) *phase = at<uint8_t>(enemy, kPhaseByte);
    return now;
}
void request_state(uintptr_t enemy, int next) {
    if (!registered_of(enemy) || next < 0 || next > 0xFE) return;
    if (dead(enemy) && next != kDyingState) return;
    at<uint32_t>(enemy, kStateRequest) = static_cast<uint32_t>(next);   // state, phase 0, the two sub bytes 0
}
void set_phase(uintptr_t enemy, int phase) {
    if (registered_of(enemy) && phase >= 0 && phase <= 0xFF) at<uint8_t>(enemy, kPhaseByte) = static_cast<uint8_t>(phase);
}

bool play(uintptr_t enemy, int motion, float interp, float start, float speed) {
    if (!registered_of(enemy) || motion < 0 || motion > 0xFFFE) return false;
    const uintptr_t function = kSetMotionEx;
    __asm {
        pushad
        push 0              // attr
        push start          // start frame
        push enemy          // this
        movss xmm1, interp
        movss xmm3, speed
        mov eax, motion
        xor edx, edx        // layer 0
        call function
        popad
    }
    at<uint32_t>(enemy, kTrackedMotion) = static_cast<uint32_t>(motion);   // as uEmSample's states do
    return true;
}
bool motion_end(uintptr_t enemy) {
    if (!registered_of(enemy)) return false;
    const uintptr_t function = (*reinterpret_cast<const uintptr_t* const*>(enemy))[kSlotMotionEnd];
    return reinterpret_cast<bool(__fastcall*)(uintptr_t, void*, int)>(function)(enemy, nullptr, 0);
}
// the frame its body motion is on: uModel's motion layer 0 (+0x348, what uEmSample::damage keys its push table on)
constexpr uintptr_t kMotionFrame = 0x348;
float motion_frame(uintptr_t enemy) { return registered_of(enemy) ? at<float>(enemy, kMotionFrame) : 0.0f; }

// ---- routes: the room's node graph (rRouteNode, e.g. scr\st307\data\st307-ground-00) through uEmSample's own route
// members. uEmSample::preMain (sub_72F6E0 0x72F6E0) asks sRouteQ for a path from itself to the player whenever its
// route resource (+0x201C) is set and no request is out (block +8 == -1); the worker fills the block (+0x2020: +0x20 a
// route was found, +0x24 its node count, +0xC the node he heads for, +0x28.. the node ids). sub_72F390 0x72F390 (eax =
// the enemy; uEmSample::walkPath runs it every tick) steps along it: the next node's centre goes to +0x20D0, a node
// within 150 cm counts as reached, and the route is dropped (asked again by preMain) when he strays from it or, every
// 30 frames, when the way to the goal is blocked. Nothing loads the resource for a class made here: set_route does.
constexpr uintptr_t kRouteResource = 0x201C, kRouteBlock = 0x2020, kRouteFound = 0x2040, kRouteCount = 0x2044,
                    kRouteGoal = 0x20D0;
constexpr uintptr_t kRouteNodeDti = 0xE57A38;        // rRouteNode::DTI
constexpr uintptr_t kRouteRequestClear = 0x4552A0;   // stdcall (the block): takes its request off sRouteQ, zeroes it
constexpr uintptr_t kRouteStep = 0x72F390;           // eax = the enemy
constexpr uintptr_t kResourceManager = 0xE552D0, kResourceCreate = 0x8DF530, kResourceRelease = 0x8DDA00;

bool set_route(uintptr_t enemy, const char* path) {
    if (!registered_of(enemy)) return false;
    char room_path[96];
    if (!path || !*path) {   // the room's ground route
        const sMediator* mediator = devil4_sdk::get_sMediator();
        if (!mediator) return false;
        std::snprintf(room_path, sizeof room_path, "scr\\st%03u\\data\\st%03u-ground-00", mediator->roomID, mediator->roomID);
        path = room_path;
    }
    const uintptr_t block = enemy + kRouteBlock, manager = *reinterpret_cast<const uintptr_t*>(kResourceManager);
    const uintptr_t old_resource = at<uintptr_t>(enemy, kRouteResource);
    uintptr_t resource = 0;
    const uintptr_t release_function = kResourceRelease, create_function = kResourceCreate, dti = kRouteNodeDti;
    reinterpret_cast<int(__stdcall*)(uintptr_t)>(kRouteRequestClear)(block);
    if (old_resource) {
        __asm {
            pushad
            mov edi, old_resource
            mov eax, manager
            call release_function   // cResource::release: eax = the manager, edi = the resource
            popad
        }
    }
    __asm {
        pushad
        push 1
        push path
        push dti
        mov eax, manager
        call create_function        // sResource::create: eax = the manager; DTI, path, flags; retn 0Ch
        mov resource, eax
        popad
    }
    at<uintptr_t>(enemy, kRouteResource) = resource;
    if (!resource) spdlog::warn("EnemyClasses: no route file {}", path);
    return resource != 0;
}

bool path_goal(uintptr_t enemy, float* out3) {
    if (!out3 || !registered_of(enemy) || !at<uintptr_t>(enemy, kRouteResource)) return false;
    const uintptr_t function = kRouteStep;
    __asm {
        pushad
        mov eax, enemy
        call function
        popad
    }
    if (!at<uint32_t>(enemy, kRouteFound) || !at<uint32_t>(enemy, kRouteCount)) return false;
    for (int axis = 0; axis < 3; ++axis) out3[axis] = at<float>(enemy, kRouteGoal + 4 * axis);
    return true;
}

// the ground check of uEmSample::moveEx's uCollisionMgr::checkScr (the collision manager at +0x1710, its
// mCheckGroundEnable +0x32): off, a held enemy placed every tick goes where it's put (upside down, its shapes met the
// floor and moveEx's correction held it ~4 m up)
constexpr uintptr_t kCollisionMgr = 0x1710, kCheckGroundEnable = 0x32, kCheckWallEnable = 0x31;
int ground_check(uintptr_t enemy, int on) {
    if (!registered_of(enemy)) return -1;
    uint8_t& flag = at<uint8_t>(enemy, kCollisionMgr + kCheckGroundEnable);
    const int was = flag ? 1 : 0;
    if (on == 0 || on == 1) flag = static_cast<uint8_t>(on);
    return was;
}

// its wall check (mCheckWallEnable +0x31): on, the stage keeps it ~1.2 m off a wall (the claw ninja stopped 124 cm
// from one, test instance 2026-12-19)
int wall_check(uintptr_t enemy, int on) {
    if (!registered_of(enemy)) return -1;
    uint8_t& flag = at<uint8_t>(enemy, kCollisionMgr + kCheckWallEnable);
    const int was = flag ? 1 : 0;
    if (on == 0 || on == 1) flag = static_cast<uint8_t>(on);
    return was;
}

// what the stage stops of it (sub_513B60; uCollisionMgr::checkGround stands it on the lower end): a capsule from +0x140 to +0x150,
// radius +0x160, from its position. uEmSample's setup gives every enemy 150 - 250 cm up with a radius of 150, a body 3 m
// wide and 4 m tall: a human-sized enemy stayed 1.2 m off walls and couldn't pass under a bridge 3.3 m up (2026-12-29)
constexpr uintptr_t kStageCapsule = 0x140, kStageCapsuleEnd = 0x150, kStageCapsuleRadius = 0x160;
bool stage_body(uintptr_t enemy, float radius, float height) {
    if (!registered_of(enemy) || !(radius >= 10.0f) || !(height >= radius * 2.0f)) return false;
    at<MtVector3>(enemy, kCollisionMgr + kStageCapsule) = {0.0f, radius, 0.0f};
    at<MtVector3>(enemy, kCollisionMgr + kStageCapsuleEnd) = {0.0f, height - radius, 0.0f};
    at<float>(enemy, kCollisionMgr + kStageCapsuleRadius) = radius;
    return true;
}

// mFall +0x3C: the stage step (sub_513B60) skips the ledge walls (.sbc special 0x10000000) while it's on. uEm010 / uEm012
// set it in their blown states (damageBlown 0x5A8F8A) and clear it on landing; uEmSample never does
constexpr uintptr_t kOverLedges = 0x3C;
int over_ledges(uintptr_t enemy, int on) {
    if (!registered_of(enemy)) return -1;
    uint8_t& flag = at<uint8_t>(enemy, kCollisionMgr + kOverLedges);
    const int was = flag ? 1 : 0;
    if (on == 0 || on == 1) flag = static_cast<uint8_t>(on);
    return was;
}

// uEmSample's setup writes 1000 to both (0x72BB01) and nothing resets them; its lock-on target copies them every frame
// (0x72C5EF), so the reticle follows
bool set_hit_points(uintptr_t enemy, float points) {
    if (!registered_of(enemy) || dead(enemy) || !(points > 0.0f)) return false;
    at<float>(enemy, kHitPoint) = points;
    at<float>(enemy, kMaxHitPoint) = points;
    return true;
}

bool kill(uintptr_t enemy) {   // as uDamage::calc and dieMessage 0x72F280 do it
    if (!registered_of(enemy) || dead(enemy)) return false;
    at<float>(enemy, kHitPoint) = 0.0f;
    at<uint8_t>(enemy, kDead) = 1;
    at<uint32_t>(enemy, kStateRequest) = kDyingState;
    return true;
}

// ---- attack turns ---- uEnemy +0x1400 = its uEnemySetCtrl (written by the set at 0x738345), whose +0x5C is its list of
// sEnemyCtrl's (sEnemyCtrl::getPermitAttack 0x48AD00: 0-7, -1 = all eight taken). The calls go to the functions' entries, so
// EnemyAI's hooks there (Provoke, no attacks) count for these enemies too
constexpr uintptr_t kEnemySet = 0x1400, kSetTurns = 0x5C, kEnemyCtrl = 0x00E558AC;
constexpr uint32_t kTurnLists = 8;
bool turn_list(uintptr_t enemy, uintptr_t& ctrl, uint32_t& list) {
    if (!registered_of(enemy)) return false;
    ctrl = at<uintptr_t>(kEnemyCtrl, 0);
    const uintptr_t set = at<uintptr_t>(enemy, kEnemySet);
    if (!ctrl || !set) return false;
    list = at<uint32_t>(set, kSetTurns);
    return list < kTurnLists;
}
uint32_t turn_free(uintptr_t ctrl, uint32_t list) {
    uint32_t answer = 0;
    const uintptr_t function = 0x0048ADA0;
    __asm {
        push esi
        mov eax, ctrl
        mov esi, list
        call function
        pop esi
        movzx eax, al
        mov answer, eax
    }
    return answer;
}
uint32_t turn_take(uintptr_t ctrl, uint32_t list, float frames, uintptr_t enemy) {   // time, enemy on the stack; retn 8
    uint32_t answer = 0;
    const uintptr_t function = 0x0048AE10;
    __asm {
        push edi
        push enemy
        push frames
        mov eax, ctrl
        mov edi, list
        call function
        pop edi
        movzx eax, al
        mov answer, eax
    }
    return answer;
}
void turn_give_back(uintptr_t ctrl, uint32_t list, uintptr_t enemy) {   // eax = the list, ecx = sEnemyCtrl; retn 4
    const uintptr_t function = 0x0048AE80;
    __asm {
        push enemy
        mov eax, list
        mov ecx, ctrl
        call function
    }
}
int attack_turn(uintptr_t enemy, float frames) {
    uintptr_t ctrl = 0;
    uint32_t list = 0;
    if (!turn_list(enemy, ctrl, list)) return -1;
    if (!turn_free(ctrl, list)) return 0;
    if (!(frames > 0.0f)) return 1;
    return turn_take(ctrl, list, frames, enemy) ? 1 : 0;
}
void attack_turn_end(uintptr_t enemy) {
    uintptr_t ctrl = 0;
    uint32_t list = 0;
    if (turn_list(enemy, ctrl, list)) turn_give_back(ctrl, list, enemy);
}

float yaw(uintptr_t enemy) {
    if (!registered_of(enemy)) return 0.0f;
    const float y = at<float>(enemy, kQuat + 4), w = at<float>(enemy, kQuat + 12);
    return 2.0f * std::atan2(y, w);
}
void set_yaw(uintptr_t enemy, float angle) {
    if (!registered_of(enemy)) return;
    at<float>(enemy, kQuat) = 0.0f;
    at<float>(enemy, kQuat + 4) = std::sin(angle * 0.5f);
    at<float>(enemy, kQuat + 8) = 0.0f;
    at<float>(enemy, kQuat + 12) = std::cos(angle * 0.5f);
}

// copies a kAttackStatus into out (false = it couldn't be read)
bool read_status(uintptr_t status, Hit& out) {
    __try {
        std::memcpy(out.name, reinterpret_cast<const void*>(status), sizeof out.name);
        out.name[sizeof out.name - 1] = 0;
        out.damage = *reinterpret_cast<const float*>(status + 0x14);
        out.attack_level = *reinterpret_cast<const int*>(status + 0x18);
        out.attack_level_interrupt = *reinterpret_cast<const int*>(status + 0x1C);
        out.attack_level_blown = *reinterpret_cast<const int*>(status + 0x20);
        out.damage_type = *reinterpret_cast<const int*>(status + 0x2C);
        out.damage_type_interrupt = *reinterpret_cast<const int*>(status + 0x30);
        out.damage_type_blown = *reinterpret_cast<const int*>(status + 0x34);
        out.blown_angle_type = *reinterpret_cast<const int*>(status + 0x50);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool last_hit(uintptr_t enemy, Hit& out) {
    out = Hit{};
    if (!registered_of(enemy)) return false;
    const auto landed = g_attacks.find(enemy);   // the contact messages' copy
    if (landed == g_attacks.end()) return false;
    read_status(reinterpret_cast<uintptr_t>(landed->second.status), out);
    out.attacker = landed->second.attacker;
    out.kind = landed->second.kind;
    out.serial = landed->second.serial;
    for (int axis = 0; axis < 3; ++axis) out.knock_direction[axis] = landed->second.knock[axis];
    return true;
}

bool last_hit_point(uintptr_t enemy, float* point3, float* swing3, int* joint) {
    const auto landed = registered_of(enemy) ? g_attacks.find(enemy) : g_attacks.end();
    if (landed == g_attacks.end()) return false;
    if (point3) std::copy(landed->second.point, landed->second.point + 3, point3);
    if (swing3) std::copy(landed->second.swing, landed->second.swing + 3, swing3);
    if (joint) *joint = landed->second.joint;
    return true;
}

// uEnemy::mpEmDamageEffect +0x1418: what a hit plays (cUtil::setDamageEffect 0x460430), 14 pairs of effect list and number, 0xFFFF
// none. uEmSample's own (0xC791B0): (0, 0) the flash, (0, 1) the line of the cut, (5, 2) and (5, 3) the Scarecrow's straw
bool body_spray(uintptr_t enemy, bool on) {
    constexpr uintptr_t kDamageEffects = 0x1418, kSampleEffects = 0xC791B0;
    constexpr int kPairs = 14, kStraw = 2, kStrawPairs = 2;
    if (!registered_of(enemy)) return false;
    static uint32_t clean[kPairs * 2];
    static const bool made = [] {
        std::memcpy(clean, reinterpret_cast<const void*>(kSampleEffects), sizeof clean);
        std::fill(clean + kStraw * 2, clean + (kStraw + kStrawPairs) * 2, 0xFFFFu);
        return true;
    }();
    at<uintptr_t>(enemy, kDamageEffects) = on || !made ? kSampleEffects : reinterpret_cast<uintptr_t>(clean);
    return true;
}

// uEmSample's action status +0xEA8: its states write it (footwork 1, damage 9, damage in the air 10, guard 17); the
// game reads bit 0x2 as "in the air" (interruptMessage 0x72F0FA) and bit 0x10 as guarding (uDamage::calc 0x51BEDB)
constexpr uintptr_t kActionStatus = 0xEA8;
int action_status(uintptr_t enemy) { return registered_of(enemy) ? at<int32_t>(enemy, kActionStatus) : 0; }
void set_action_status(uintptr_t enemy, int status) {
    if (registered_of(enemy)) at<int32_t>(enemy, kActionStatus) = status;
}

// velocity / acceleration: uEm019_00::updatePos 0x66F740 reads +0xEC0 (uActor::mVel) and +0x1F90
constexpr uintptr_t kVelocity = 0xEC0, kAcceleration = 0x1F90;
void velocity(uintptr_t enemy, float* out3) {
    if (!out3) return;
    for (int axis = 0; axis < 3; ++axis) out3[axis] = registered_of(enemy) ? at<float>(enemy, kVelocity + 4 * axis) : 0.0f;
}
void set_velocity(uintptr_t enemy, const float* vel3) {
    if (!vel3 || !registered_of(enemy)) return;
    for (int axis = 0; axis < 3; ++axis) at<float>(enemy, kVelocity + 4 * axis) = vel3[axis];
}
void set_acceleration(uintptr_t enemy, const float* acc3) {
    if (!acc3 || !registered_of(enemy)) return;
    for (int axis = 0; axis < 3; ++axis) at<float>(enemy, kAcceleration + 4 * axis) = acc3[axis];
}

} // namespace enemy_classes
