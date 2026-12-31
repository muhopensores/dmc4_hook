#include "LastHit.hpp"
#include "Clones.hpp"
#include "FrameHooks.hpp"
#include "HitSlow.hpp"
#include "ShellOwner.hpp"

namespace last_hit {
namespace {

struct Entry {
    uintptr_t victim;
    uintptr_t attacker;
    uint32_t tick;
};
constexpr int kEntries = 64;
constexpr uint32_t kForgotten = 600;   // game frames: a new unit at a dead one's address must not inherit its attacker
Entry g_entries[kEntries];
int g_next = 0;
uint32_t g_tick = 0;

void frame_end(void*) { ++g_tick; }
void count_ticks() {
    static bool counting = false;
    if (counting) return;
    counting = true;
    frame_hooks::install();
    frame_hooks::add(frame_hooks::FRAME_END, &frame_end, nullptr, "LastHit");
}

} // namespace

void note(uintptr_t attack_group, uintptr_t victim) {
    constexpr uintptr_t kGroupManager = 0x98, kManagerActor = 0xD8;   // cCollisionGroup::mpCollisionMgr, its report actor
    const uintptr_t manager = attack_group ? *reinterpret_cast<const uintptr_t*>(attack_group + kGroupManager) : 0;
    const uintptr_t reported = manager ? *reinterpret_cast<const uintptr_t*>(manager + kManagerActor) : 0;
    if (!victim || !reported) return;
    uintptr_t attacker = shell_owner::of(reported);
    if (const uintptr_t copied = attacker ? clones::owner_of(attacker) : 0) attacker = copied;
    Entry* entry = nullptr;
    for (Entry& kept : g_entries)
        if (kept.victim == victim) entry = &kept;
    if (!entry) entry = &g_entries[g_next++ % kEntries];
    *entry = {victim, attacker, g_tick};
}

uintptr_t attacker_of(uintptr_t victim) {
    hit_slow::install();   // the hook that tells
    count_ticks();
    for (const Entry& kept : g_entries)
        if (victim && kept.victim == victim) return g_tick - kept.tick <= kForgotten ? kept.attacker : 0;
    return 0;
}

} // namespace last_hit
