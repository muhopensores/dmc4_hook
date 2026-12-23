#pragma once

#include <cstdint>

// The registry of custom move ids (MoveDef D19). A mod that adds a kAtckDefTbl row with a new atckId registers the id
// here with its enable flag and its per-tick state function; MoveTable's detours then consult the registry instead of
// hand-written per-mod compares:
//   - the ID gate (uPlayer::checkAtck 0x803C67, the unlocked-moves bitset test) lets a registered id through while its
//     mod is enabled (`id_allowed`);
//   - the dispatch hooks (Nero uPlayerNero::moveActAtckL 0x7F9CDB, Dante 0x7CD1A1) call the id's state function every
//     tick the move is the player's attack (`dispatch`); an id nobody claims does nothing, like the vanilla default.
// Two bugs came from the hand-written chains this replaces: a bypass chain that returned early when one mod was off
// hid every later mod's id, and Dante's dispatch gated on one mod froze players with that mod off (2026-10-22/24).
//
// Registration is static data (plain arrays), so a mod may register from its on_initialize whatever the mod order.
// `character` is the owner of the attack table the row is in: a base (NERO / DANTE: their tables, MoveTable) or a
// player class with a table of its own (sdk/PlayerClasses table_owner; its ids are its own, from 1, and its slot 156
// dispatches them here; ids it hasn't registered are refused by checkAtck's gate).
// Ids are per character (Nero's new ids start at 0x34, Dante's at 0x6D), and so is the gate: Nero's custom ids overlap
// Dante's vanilla ones (Gerb 0x40 / 0x41, FreeRide 0x42), and a character-agnostic gate unlocked those Dante moves
// whenever the Nero mod was on (until 2026-11-04).
namespace move_registry {

    enum Character : int { NERO = 0, DANTE = 1 };

    // the state function MoveTable calls every tick while the move is the current attack: (player, atckId)
    typedef void (__stdcall *StateFn)(uintptr_t player, uint32_t atck_id);

    constexpr int kMaxMoves = 1024;  // a ported character brings its whole move list (SE Vergil: 67 rows; Ryu's NG3 /
                                     // NG4 actions ~170: 256 filled up on 2026-12-21 and Vergil's moves failed to register)

    // A per-player gate (optional): false keeps the id locked for that player. `character` here is the BASE whose table
    // holds the row (sdk/PlayerTypes.hpp); characters built on that base share its rows and ids, so a move of one of
    // them gates the others' players out (MoveDef does, by player_types::runs_on).
    typedef bool (__stdcall *Gate)(uintptr_t player, void* ctx);

    // A ready gate for a move that belongs to one character (a mod's Dante-only or Nero-only move): ctx =
    // (void*)character (player_types numbering, = this file's NERO / DANTE). Lets through that character's players and
    // characters whose parent chain reaches it (player_types::runs_on), not other characters built on the same base.
    bool __stdcall gate_character(uintptr_t player, void* ctx);

    // Register `id` of `character`; `enabled` is read live (null = always on); `fn` may be null (gate only, e.g. a
    // native routine the dispatch hook already reaches another way); `gate` may be null (every player of the base).
    // Re-registering the same (character, id) replaces. Returns false when the table is full.
    bool register_move(int character, uint32_t id, const bool* enabled, StateFn fn, Gate gate = nullptr, void* gate_ctx = nullptr);
    void unregister_move(int character, uint32_t id);

    // read by MoveTable's detours
    bool __stdcall id_allowed(int character, uint32_t id);                        // an enabled entry of this character + id
    bool __stdcall id_allowed_for(int character, uint32_t id, uintptr_t player); // ... whose gate lets this player through
    bool registered(int character, uint32_t id);                                 // an entry exists (enabled or not)
    void __stdcall dispatch(int character, uint32_t id, uintptr_t player);        // run the entry's fn if enabled

    // A tick on a VANILLA move (MoveDef overlays): called by the dispatch detours before the game's own state function
    // for ids they don't own; returning true means "handled, skip the game's function this tick" (a hand-off happened).
    typedef bool (__stdcall *VanillaTick)(int character, uint32_t id, uintptr_t player);
    void set_vanilla_tick(VanillaTick fn);
    bool __stdcall vanilla_tick(int character, uint32_t id, uintptr_t player);    // false when none is set

    // readout
    struct Entry { int character; uint32_t id; const bool* enabled; StateFn fn; Gate gate; void* gate_ctx; };
    int count();
    const Entry& entry(int i);

} // namespace move_registry
