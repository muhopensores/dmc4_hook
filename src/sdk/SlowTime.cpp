#include "SlowTime.hpp"
#include "Devil4.hpp"
#include "FrameHooks.hpp"
#include "LocalWorld.hpp"
#include "Players.hpp"
#include "PlayerShells.hpp"
#include "sArea.hpp"
#include "sWorkRate.hpp"
#include "sUnit.hpp"
#include "uFilter.hpp"
#include "../mods/AfterImage.hpp"
#include "../utility/FunctionHook.hpp"
#include "Rollback.hpp"
#include "TestSwitch.hpp"
#include <cstdlib>
#include <cstring>
#include <vector>
#include <spdlog/spdlog.h>
#include <cmath>
#include <memory>

#undef naked
#define naked __declspec(naked)

namespace slow_time {

bool universal_enabled = true;
bool world_enabled = true;

bool start_phases(uintptr_t player, bool freeze_only);

namespace {

enum Phase { kOff, kUniversal, kWorld };

struct State {
    Phase phase = kOff;
    uintptr_t owner = 0;
    uintptr_t room = 0;
    float elapsed = 0.0f;
    float saved_player = 1.0f, saved_enemy = 1.0f, saved_room = 1.0f;
    bool freeze_only = false;   // start_freeze: the universal phase, then off (no world phase)
} g_state;
int g_frame_hook = 0;
bool slowing() { return g_state.phase != kOff; }   // slow time runs

// ---- enemy effect spawns gated to frame crossings while slow time runs ----
constexpr uintptr_t kModelFrame = 0x348, kModelSpeed = 0x354, kModelDelta = 0x10;   // motion 0's frame / speed, the frame time
constexpr uintptr_t kSequence0 = 0x3F8, kSequence1 = 0x3FC;                         // uModel::mSequence[0] / [1]
constexpr uintptr_t kFootTest = 0x73665C, kFootAfterTest = 0x736662;   // setFootEffect: test [edi+3FCh], eax (6 bytes)
constexpr uintptr_t kAngeloEffects = 0x7271C0;   // uEmAngelo::setEffectFromMotSeq, thiscall: Angelo Bianco / Alto (via
                                                 // uEm005's), Credo (uEm023) and the other Angelo-based classes' vtables
constexpr uintptr_t kEm018Test = 0x643079, kEm018AfterTest = 0x643083;  // test [esi+3FCh], 80000000h (10 bytes)
constexpr uint32_t kAngeloSpawnBits = 0xE0000000u;                      // bits 29-31 (26 / 27 keep their handles)

// the enemy's motion passed a whole frame this tick (a step of a frame or more always does)
bool frame_crossed(uintptr_t model) {
    const float frame = *reinterpret_cast<const float*>(model + kModelFrame);
    const float step = *reinterpret_cast<const float*>(model + kModelSpeed) * *reinterpret_cast<const float*>(model + kModelDelta);
    return step >= 1.0f || std::floor(frame) != std::floor(frame - step);
}
bool spawn_now(uintptr_t model) { return !slowing() || frame_crossed(model); }

extern "C" int __cdecl foot_effect_test(uintptr_t model, uint32_t mask) {
    return (*reinterpret_cast<const uint32_t*>(model + kSequence1) & mask) && spawn_now(model) ? 1 : 0;
}
extern "C" int __cdecl em018_effect_test(uintptr_t model) {
    return (*reinterpret_cast<const uint32_t*>(model + kSequence1) & 0x80000000u) && spawn_now(model) ? 1 : 0;
}
uintptr_t g_foot_after = kFootAfterTest, g_em018_after = kEm018AfterTest;

// the original test's flags: ZF set = no effect (the jz after the two pushes)
naked void detour_foot_test() {
    __asm {
        pushad
        push eax
        push edi
        call foot_effect_test
        add esp, 8
        test eax, eax
        popad
        jmp dword ptr [g_foot_after]
    }
}
naked void detour_em018_test() {
    __asm {
        pushad
        push esi
        call em018_effect_test
        add esp, 4
        test eax, eax
        popad
        jmp dword ptr [g_em018_after]
    }
}

std::unique_ptr<FunctionHook> g_foot_hook, g_angelo_hook, g_em018_hook;
using AngeloEffects = void(__fastcall*)(uintptr_t enemy, void* unused_edx);
void __fastcall detour_angelo_effects(uintptr_t enemy, void* unused_edx) {
    const auto original = g_angelo_hook->get_original<std::remove_pointer_t<AngeloEffects>>();
    if (spawn_now(enemy)) {
        original(enemy, unused_edx);
        return;
    }
    uint32_t& bits = *reinterpret_cast<uint32_t*>(enemy + kSequence0);
    const uint32_t kept = bits;
    bits &= ~kAngeloSpawnBits;
    original(enemy, unused_edx);
    bits = (bits & ~kAngeloSpawnBits) | (kept & kAngeloSpawnBits);
}

void install_effect_gates() {
    static bool tried = false;
    if (tried) return;
    tried = true;
    auto make = [](uintptr_t at, void* detour, const char* what) {
        auto hook = std::make_unique<FunctionHook>(at, detour);
        if (!hook->create()) {
            spdlog::error("SlowTime: no hook at {:x} ({}): those enemy effects repeat in slow time", at, what);
            return std::unique_ptr<FunctionHook>();
        }
        return hook;
    };
    g_foot_hook = make(kFootTest, (void*)&detour_foot_test, "foot effects");
    g_angelo_hook = make(kAngeloEffects, (void*)&detour_angelo_effects, "Angelo effects");
    g_em018_hook = make(kEm018Test, (void*)&detour_em018_test, "uEm018 effects");
}
constexpr int kMaxShells = 128;
constexpr uintptr_t kWorkRatePointer = 0xE558D0;   // sWorkRate* (read each time: devil4_sdk::get_work_rate keeps its first read)

sWorkRate* work_rates() { return *reinterpret_cast<sWorkRate**>(kWorkRatePointer); }

// ---- the colour grade: two of the game's filters on the filter line, made at the start, written every frame ----
constexpr uintptr_t kHsvFilterCtor = 0x91CF40;          // uHSVFilter (allocates, returns the unit in eax)
constexpr uintptr_t kColourSpaceFilterCtor = 0x91D850;  // uColorSpaceFilter
constexpr uintptr_t kColourSpaceMatrix = 0x91DF60;      // uColorSpaceFilter: mMatrix from mAngle / mScale (thiscall)
constexpr int kFilterLine = 0x1D;                       // where Quicksilver puts its filters

// Under netplay the filters live in the local world (its heap and line, out of the rollback): made at FRAME_END, outside
// the simulation, on the rewound filter line a rewind brought back pairs no pointer here owned, each with its last grade,
// and they multiplied the picture to black (r25's host, 3 pairs; the guest 7, 2026-12-13).
uHSVFilter* g_hsv = nullptr;
uColorSpaceFilter* g_colour_space = nullptr;
int g_grade_line = kFilterLine;   // the line the filters were made on

void* construct(uintptr_t ctor) {
    void* made = nullptr;
    __asm {
        pushad
        call ctor
        mov made, eax
        popad
    }
    return made;
}

bool on_line(const void* unit, int line) {   // still alive (a room change may have taken the filter line's units)
    sUnit* units = devil4_sdk::get_sUnit();
    if (!unit || !units) return false;
    for (cUnit* walk = units->mMoveLine[line].mTop; walk; walk = walk->mp_next_unit)
        if (walk == unit) return true;
    return false;
}

void grade_make() {
    const int wanted_line = local_world::enabled() ? local_world::kLine : kFilterLine;
    if (wanted_line != g_grade_line) {   // the local world turned on or off: the old pair isn't ours to keep
        g_hsv = nullptr;
        g_colour_space = nullptr;
        g_grade_line = wanted_line;
    }
    const bool hsv_alive = on_line(g_hsv, g_grade_line);
    const bool colour_space_alive = on_line(g_colour_space, g_grade_line);
    if (hsv_alive && colour_space_alive) return;
    local_world::Scope local;   // inert while the local world is off
    if (!hsv_alive) {
        g_hsv = static_cast<uHSVFilter*>(construct(kHsvFilterCtor));
        if (g_hsv) devil4_sdk::sUnit_spawn(g_hsv, g_grade_line);
    }
    if (!colour_space_alive) {
        g_colour_space = static_cast<uColorSpaceFilter*>(construct(kColourSpaceFilterCtor));
        if (g_colour_space) devil4_sdk::sUnit_spawn(g_colour_space, g_grade_line);
    }
}

void grade_set(float saturation, const float scale[3]) {
    if (on_line(g_hsv, g_grade_line)) {
        g_hsv->mShiftHue = 0.0f;
        g_hsv->mShiftSaturation = saturation;
        g_hsv->mShiftValue = 0.0f;
    }
    if (on_line(g_colour_space, g_grade_line)) {
        g_colour_space->mAngle = {0.0f, 0.0f, 0.0f, g_colour_space->mAngle.w};
        g_colour_space->mScale = {scale[0], scale[1], scale[2], g_colour_space->mScale.w};
        reinterpret_cast<void(__thiscall*)(uColorSpaceFilter*)>(kColourSpaceMatrix)(g_colour_space);
    }
}

void grade_mix(float freeze_share, float strength) {   // freeze_share 1 = the freeze's grade, 0 = the world's; x strength
    const float saturation = (kWorldSaturation + (kFreezeSaturation - kWorldSaturation) * freeze_share) * strength;
    float scale[3];
    for (int channel = 0; channel < 3; ++channel) {
        const float full = kWorldScale[channel] + (kFreezeScale[channel] - kWorldScale[channel]) * freeze_share;
        scale[channel] = 1.0f + (full - 1.0f) * strength;
    }
    grade_set(saturation, scale);
}

void grade_remove() {
    local_world::Scope local;
    if (on_line(g_hsv, g_grade_line)) uactor_sdk::despawn(g_hsv);
    if (on_line(g_colour_space, g_grade_line)) uactor_sdk::despawn(g_colour_space);
    g_hsv = nullptr;
    g_colour_space = nullptr;
}

uintptr_t current_room() {
    const sArea* area = devil4_sdk::get_sArea();
    return area ? reinterpret_cast<uintptr_t>(area->aRoomPtr) : 0;
}

void set_rates(float player, float enemy, float room) {
    if (sWorkRate* rates = work_rates()) {
        rates->player_speed = player;
        rates->enemy_speed = enemy;
        rates->room_speed = room;
    }
}

void set_shell_speed(uintptr_t owner, float rate) {
    uint32_t shells[kMaxShells];
    const int count = player_shells::list(-1, owner, shells, kMaxShells);
    for (int index = 0; index < count && index < kMaxShells; ++index) player_shells::set_speed(shells[index], rate);
}

// ---- the simulation: one game tick (offline FRAME_END; under netplay TICK_START, every tick it simulates, re-simulated
// ones too), its state in g_state, which goes back with the frames with the speed rates it set (rollback, below) ----
void finish() {
    if (g_state.phase == kOff) return;
    set_rates(g_state.saved_player, g_state.saved_enemy, g_state.saved_room);
    if (player_info::index_of(g_state.owner) >= 0) set_shell_speed(g_state.owner, 1.0f);
    g_state.phase = kOff;
    g_state.owner = 0;
}

void apply_phase_rates() {
    if (g_state.phase == kUniversal) set_rates(kUniversalRate, kUniversalRate, kUniversalRate);
    else if (g_state.phase == kWorld) set_rates(g_state.saved_player, kWorldRate, kWorldRate);
}

void tick() {
    if (g_state.phase == kOff) return;
    if (player_info::index_of(g_state.owner) < 0 || current_room() != g_state.room) {
        finish();
        return;
    }
    g_state.elapsed += 1.0f;
    if (g_state.phase == kUniversal && g_state.elapsed >= kUniversalFrames) {
        if (!world_enabled || g_state.freeze_only) {
            finish();
            return;
        }
        g_state.phase = kWorld;
    }
    if (g_state.phase == kWorld && g_state.elapsed >= kTotalFrames) {
        finish();
        return;
    }
    apply_phase_rates();   // every tick: also after a rewind put other rates back
    if (g_state.phase == kWorld) set_shell_speed(g_state.owner, kWorldRate);   // shells fired during the slow slow too
}

// ---- the presentation: the colour grade and the after-images, from the state, once a shown frame (FRAME_END) ----
float g_trail_timer = 0.0f;
void present() {
    if (g_state.phase == kOff) {
        grade_remove();
        return;
    }
    grade_make();
    if (g_state.phase == kUniversal) {
        grade_mix(1.0f, 1.0f);
        return;
    }
    const float into = g_state.elapsed - kUniversalFrames, left = kTotalFrames - g_state.elapsed;
    const float freeze_share = universal_enabled && into < kGradeEase ? 1.0f - into / kGradeEase : 0.0f;
    const float strength = left < kGradeEase ? left / kGradeEase : 1.0f;
    grade_mix(freeze_share, strength);
    // no after-images under netplay: AfterImage keeps its pool of copies (units on the unit heap) in this DLL, and a
    // rewind gave their memory back to the heap while the pool still wrote their matrices and materials every frame
    // (a clone's head material and a body collision group corrupted, guest crashes on re-simulated ticks, 2026-12-13)
    if (frame_hooks::ticks_driven()) return;
    g_trail_timer -= 1.0f;
    if (g_trail_timer <= 0.0f && player_info::index_of(g_state.owner) >= 0) {
        after_image::spawn(g_state.owner);
        g_trail_timer = kTrailInterval;
    }
}

void frame_end(void*) {
    if (!frame_hooks::ticks_driven()) tick();
    present();
}
// test switch DMC4_TEST_SLOW=<ticks>[:<player>] (dev builds): slow time for player N (default 0) every <ticks> session
// ticks, keyed off the session's tick counter (frame_hooks::tick_frame, the same on every machine), so a netplay test
// starts it on the same tick everywhere without needing a perfect dodge
int g_test_every = 0, g_test_player = 0;
bool install_hooks();
void test_start() {
    const int frame = frame_hooks::tick_frame();
    if (g_test_every <= 0 || frame <= 0 || frame % g_test_every) return;
    if (const uintptr_t player = player_info::player(g_test_player)) start_phases(player, false);   // (with others in too)
}

void tick_start(void*) {
    test_start();
    if (frame_hooks::ticks_driven()) tick();
}

// rollback netplay: the state and the three rates it writes (sWorkRate may not be in the snapshot's heaps)
struct Saved {
    State state;
    float player_rate, enemy_rate, room_rate;
};
void save_state(std::vector<uint8_t>& out) {
    Saved saved{g_state, 1.0f, 1.0f, 1.0f};
    if (sWorkRate* rates = work_rates()) {
        saved.player_rate = rates->player_speed;
        saved.enemy_rate = rates->enemy_speed;
        saved.room_rate = rates->room_speed;
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(&saved);
    out.insert(out.end(), bytes, bytes + sizeof saved);
}
void load_state(const uint8_t* in, size_t bytes) {
    if (bytes < sizeof(Saved)) return;
    Saved saved;
    std::memcpy(&saved, in, sizeof saved);
    g_state = saved.state;
    set_rates(saved.player_rate, saved.enemy_rate, saved.room_rate);
}

bool install_hooks() {
    if (g_frame_hook) return true;
    if (!frame_hooks::install()) return false;
    g_frame_hook = frame_hooks::add(frame_hooks::FRAME_END, &frame_end, nullptr, "SlowTime");
    frame_hooks::add(frame_hooks::TICK_START, &tick_start, nullptr, "SlowTime");
    rollback::add("SlowTime", &save_state, &load_state);
    return g_frame_hook != 0;
}

} // namespace

// the start is game state (a perfect dodge in the collision pass, the same on every machine): the phase and the rates
// begin here, the grade and after-images follow at the next shown frame
bool start_phases(uintptr_t player, bool freeze_only) {
    if (!player || (!universal_enabled && (freeze_only || !world_enabled))) return false;
    install_effect_gates();
    if (!install_hooks()) return false;
    sWorkRate* rates = work_rates();
    if (!rates) return false;
    if (g_state.phase == kOff) {   // a restart keeps the rates found before the first start
        g_state.saved_player = rates->player_speed;
        g_state.saved_enemy = rates->enemy_speed;
        g_state.saved_room = rates->room_speed;
    } else if (g_state.owner != player) {
        set_shell_speed(g_state.owner, 1.0f);
    }
    g_state.owner = player;
    g_state.room = current_room();
    g_state.elapsed = 0.0f;
    g_state.freeze_only = freeze_only;
    if (universal_enabled) {
        g_state.phase = kUniversal;
    } else {
        g_state.elapsed = kUniversalFrames;
        g_state.phase = kWorld;
    }
    apply_phase_rates();
    g_trail_timer = 0.0f;
    return true;
}

// one player's dodge would slow the others too (co-op and PvP)
bool alone() { return player_info::count() <= 1; }
bool start(uintptr_t player) { return alone() && start_phases(player, false); }
bool start_freeze(uintptr_t player) { return alone() && start_phases(player, true); }

void install_test() {
    const char* value = test_switch("DMC4_TEST_SLOW");
    if (!value || !*value) return;
    g_test_every = std::atoi(value);
    if (const char* colon = std::strchr(value, ':')) g_test_player = std::atoi(colon + 1);
    if (g_test_every > 0 && install_hooks())
        spdlog::info("SlowTime: test start every {} session ticks for player {}", g_test_every, g_test_player + 1);
}

void stop() { finish(); }
bool active() { return g_state.phase != kOff; }

} // namespace slow_time
