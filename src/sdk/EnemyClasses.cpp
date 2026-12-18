#include "EnemyClasses.hpp"
#include "Devil4.hpp"
#include "ResourceHooks.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>

namespace enemy_classes {
namespace {

constexpr uintptr_t kSampleVtable = 0x00BD9030;
constexpr int kSampleSlots = 105;
constexpr uintptr_t kSampleCtor = 0x0072B330;     // this in esi
constexpr uintptr_t kCheckAction = 0x0072BF50;    // usercall: eax = the enemy, edi = its cThinkMgr
constexpr uintptr_t kUpdatePos = 0x0066F740;      // uEm019_00::updatePos: eax = the actor (velocity, acceleration -> position)
constexpr uintptr_t kQuat = 0x40;                 // uCoord::mQuat (x y z w)
constexpr uintptr_t kSetMotionEx = 0x009F9FD0;    // eax motion, edx layer, xmm1 interp, xmm3 speed; stack this, start, attr
constexpr uintptr_t kUnitAllocator = 0x00E1434C;  // the Unit heap (vtable slot 5: alloc(size, align))
constexpr uintptr_t kSpawnCoords = 0x1380, kAppearType = 0x1398, kStateByte = 0x14, kPhaseByte = 0x15,
                    kStateRequest = 0xEA0, kDeltaTime = 0x10, kTrackedMotion = 0x2010;
constexpr int kEnemyLine = 15;
constexpr int kSlotSetup = 5, kSlotMain = 30, kSlotDestructor = 0, kSlotMotionEnd = 74;

struct Registered {
    Class cls;
    uintptr_t table[kSampleSlots] = {};
};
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

// ---- the replaced slots ----
void __fastcall s_setup(uintptr_t enemy, void*) {
    const Registered* entry = registered_of(enemy);
    g_setting_up = entry;
    reinterpret_cast<void(__fastcall*)(uintptr_t, void*)>(g_sample[kSlotSetup])(enemy, nullptr);
    g_setting_up = nullptr;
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
}
void* __fastcall s_destructor(uintptr_t enemy, void*, int flags) {
    const Registered* entry = registered_of(enemy);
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

} // namespace

int add(const Class& cls) {
    if (!install()) return -1;
    g_classes.emplace_back();
    Registered& entry = g_classes.back();
    entry.cls = cls;
    std::memcpy(entry.table, g_sample, sizeof entry.table);
    entry.table[kSlotSetup] = reinterpret_cast<uintptr_t>(&s_setup);
    entry.table[kSlotMain] = reinterpret_cast<uintptr_t>(&s_main);
    entry.table[kSlotDestructor] = reinterpret_cast<uintptr_t>(&s_destructor);
    spdlog::info("EnemyClasses: enemy class {} registered ({} bytes of its own, {} redirect(s))", cls.name, cls.fields_size,
                 cls.redirects.size());
    return static_cast<int>(g_classes.size()) - 1;
}

uintptr_t spawn(int id, const float pos[3]) {
    if (id < 0 || id >= static_cast<int>(g_classes.size()) || !pos) return 0;
    Registered& entry = g_classes[id];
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
    for (int axis = 0; axis < 3; ++axis) at<float>(enemy, kSpawnCoords + 4 * axis) = pos[axis];
    at<int32_t>(enemy, kAppearType) = 0;
    devil4_sdk::sUnit_spawn(memory, kEnemyLine);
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
    if (phase) *phase = at<uint8_t>(enemy, kPhaseByte);
    return at<uint8_t>(enemy, kStateByte);
}
void request_state(uintptr_t enemy, int next) {
    if (!registered_of(enemy) || next < 0 || next > 0xFE) return;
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

} // namespace enemy_classes
