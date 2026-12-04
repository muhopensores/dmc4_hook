#include "MoveRegistry.hpp"
#include "PlayerTypes.hpp"

namespace move_registry {

bool __stdcall gate_character(uintptr_t player, void* ctx) {
    return player_types::runs_on((int)(intptr_t)ctx, player_types::of(player));
}

namespace {
    Entry g_entries[kMaxMoves];
    int g_count = 0;

    int find(int character, uint32_t id) {
        for (int i = 0; i < g_count; ++i)
            if (g_entries[i].character == character && g_entries[i].id == id) return i;
        return -1;
    }
}

bool register_move(int character, uint32_t id, const bool* enabled, StateFn fn, Gate gate, void* gate_ctx) {
    int i = find(character, id);
    if (i < 0) {
        if (g_count >= kMaxMoves) return false;
        i = g_count++;
    }
    g_entries[i] = Entry{ character, id, enabled, fn, gate, gate_ctx };
    return true;
}

void unregister_move(int character, uint32_t id) {
    const int i = find(character, id);
    if (i < 0) return;
    for (int j = i + 1; j < g_count; ++j) g_entries[j - 1] = g_entries[j];
    --g_count;
}

bool __stdcall id_allowed(int character, uint32_t id) {
    const int i = find(character, id);
    if (i < 0) return false;
    const Entry& e = g_entries[i];
    return !e.enabled || *e.enabled;
}

bool __stdcall id_allowed_for(int character, uint32_t id, uintptr_t player) {
    const int i = find(character, id);
    if (i < 0) return false;
    const Entry& e = g_entries[i];
    if (e.enabled && !*e.enabled) return false;
    return !e.gate || e.gate(player, e.gate_ctx);
}

bool registered(int character, uint32_t id) { return find(character, id) >= 0; }

void __stdcall dispatch(int character, uint32_t id, uintptr_t player) {
    const int i = find(character, id);
    if (i < 0) return;
    const Entry& e = g_entries[i];
    if (e.fn && (!e.enabled || *e.enabled)) e.fn(player, id);
}

namespace { VanillaTick g_vanilla = nullptr; }
void set_vanilla_tick(VanillaTick fn) { g_vanilla = fn; }
bool __stdcall vanilla_tick(int character, uint32_t id, uintptr_t player) { return g_vanilla ? g_vanilla(character, id, player) : false; }

int count() { return g_count; }
const Entry& entry(int i) { return g_entries[i]; }

} // namespace move_registry
