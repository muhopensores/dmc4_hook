#include "HitSlow.hpp"
#include "BlownRate.hpp"
#include "FrameHooks.hpp"
#include "LastHit.hpp"
#include "Rollback.hpp"
#include "../utility/FunctionHook.hpp"
#include <spdlog/spdlog.h>
#include <memory>

#undef naked
#define naked __declspec(naked)

namespace hit_slow {
namespace {

constexpr uintptr_t kWorkRate = 0xCF4;   // uDevil4Model::mWorkRate.mWorkRate

struct Slot {
    uintptr_t actor;
    float rate;
    float timer;   // game frames left
    float saved;   // its own mWorkRate before the slow
    uint32_t held; // later hits without a slow don't end it (a negative timer in the .atk)
};
constexpr int kSlots = 32;
Slot g_slots[kSlots];          // a rollback range: the slows go back with the frames
uint32_t g_next;

template <typename T> T& at(uintptr_t p, uintptr_t off) { return *reinterpret_cast<T*>(p + off); }
bool alive(uintptr_t u) {
    const uint32_t s = u ? at<uint32_t>(u, 4) & 7 : 0;
    return s == 1 || s == 2;
}
void restore(Slot& s) {
    if (alive(s.actor)) at<float>(s.actor, kWorkRate) = s.saved;
    s = Slot{};
}

Slot* slot_of(uintptr_t actor) {
    for (Slot& x : g_slots) {
        if (x.actor == actor) return &x;
    }
    return nullptr;
}
void start(uintptr_t victim, float rate, float timer, bool held) {
    Slot* s = slot_of(victim);
    if (!s) {
        for (Slot& x : g_slots) {
            if (!x.actor) { s = &x; break; }
        }
        if (!s) {
            s = &g_slots[g_next++ % kSlots];
            restore(*s);
        }
        s->actor = victim;
        s->saved = at<float>(victim, kWorkRate);
    }
    s->rate = rate;
    s->timer = timer;
    s->held = held ? 1u : 0u;
    at<float>(victim, kWorkRate) = s->saved * rate;
}

void __stdcall on_hit(uintptr_t group, uintptr_t victim) {
    last_hit::note(group, victim);
    float rate = 1.0f;
    int timer = 0;
    if (!victim || !blown_rate::atkx_slow(group, rate, timer)) {
        return;
    }
    if (timer == 0 || rate == 1.0f) {   // setDeltaTimeRate(rate, timer <= 0): back to 1.0
        Slot* s = slot_of(victim);
        if (s && !s->held) restore(*s);
        return;
    }
    start(victim, rate, (float)(timer < 0 ? -timer : timer), timer < 0);
}

// one game tick of the slows' timers. Offline at FRAME_END; under netplay at TICK_START, which runs for every tick it
// simulates, re-simulated ones included (FRAME_END runs on forward ticks only: after a rollback the timers, which the
// slots' rollback range had put back, missed the re-simulated ticks and ran out later on one machine than the other,
// so an enemy kept its slowed rate there: a desync, 2026-12-13)
void count_down() {
    const uintptr_t main = *reinterpret_cast<const uintptr_t*>(0xE5574C);   // sDevil4Main: mDeltaTime +0x68
    const float dt = main ? at<float>(main, 0x68) : 1.0f;
    for (Slot& s : g_slots) {
        if (!s.actor) continue;
        if (!alive(s.actor)) { s = Slot{}; continue; }
        s.timer -= dt;
        if (s.timer <= 0.0f) restore(s);
        else at<float>(s.actor, kWorkRate) = s.saved * s.rate;   // kept, should the game write it
    }
}
void frame_end(void*) {
    if (!frame_hooks::ticks_driven()) count_down();
}
void tick_start(void*) {
    if (frame_hooks::ticks_driven()) count_down();
}

// uActor::damagePreMessage 0x4A80C8 `cmp dword ptr [ebp+0B4h], 0Dh`: ebp = the attack's cCollisionGroup, edi = the struck
// actor, esi = its group
uintptr_t ret_hit;
naked void detour_hit() {
    __asm {
        pushad
        pushfd
        push edi
        push ebp
        call on_hit
        popfd
        popad
        jmp dword ptr [ret_hit]
    }
}

std::unique_ptr<FunctionHook> g_hook;
int g_state = 0;

} // namespace

bool slow(uintptr_t actor, float rate, float frames, bool held) {
    if (!install() || !alive(actor) || rate < 0.0f || frames <= 0.0f) return false;
    start(actor, rate, frames, held);
    return true;
}

bool install() {
    if (g_state) return g_state > 0;
    g_hook = std::make_unique<FunctionHook>(0x4A80C8, (void*)&detour_hit);
    if (!g_hook->create()) {
        spdlog::error("HitSlow: no hook at 0x4A80C8 (uActor::damagePreMessage)");
        g_state = -1;
        return false;
    }
    ret_hit = g_hook->get_original();
    frame_hooks::install();
    frame_hooks::add(frame_hooks::FRAME_END, &frame_end, nullptr, "HitSlow");
    frame_hooks::add(frame_hooks::TICK_START, &tick_start, nullptr, "HitSlow");
    rollback::add_range("HitSlow", g_slots, sizeof g_slots);
    g_state = 1;
    spdlog::info("HitSlow: in (SE slows from .atk ATKX blocks)");
    return true;
}

} // namespace hit_slow
