#pragma once

#include "ChainSolver.hpp"
#include <cstdint>

// The hook chain solver's settings stored in the chain file itself (2026-12-02; plan Vibed\ModelExt\chain_file_properties.md,
// spec Vibed\ModelExt\schema.md "Chain file properties"). A .clt / .phs (rCnsChain, XFS) may carry extra properties named
// mHk*: the game's MtSerializer looks every property up by name and type in the class and skips the ones it doesn't know
// (mappingObject 0x8CA380 flags them, skipProperty 0x8CA480 skips any type), so the stock game loads such a file as
// before. While an rCnsChain deserializes (the XFS wrapper 0x466510, ecx = the object), the skipped mHk* properties are
// read here instead and kept per rCnsChain resource; a resource's entry is replaced whenever that resource loads again.
//
// Encoding (layout 0, rCnsChain): lists = f32 (0x0C) arrays of 1-8 values root to tail; scalars u32 / s32 / f32, attr 0;
// bools type 0x03 size 1. An item count of 0 (or an absent property) = auto / default.
namespace chain_file_props {

// which settings a source sets (a file's properties, a <physics> entry's attributes): merged per setting
enum Field : uint32_t {
    F_SUBSTEPS = 1u << 0, F_ITERATIONS = 1u << 1, F_STIFFNESS = 1u << 2, F_PIN = 1u << 3, F_LIMIT = 1u << 4,
    F_DAMPING = 1u << 5, F_RADIUS = 1u << 6, F_GRAVITY = 1u << 7, F_INERTIA = 1u << 8, F_INERTIA_MOVE = 1u << 9,
    F_INERTIA_TURN = 1u << 10, F_FRICTION = 1u << 11, F_DAMP_TO = 1u << 12, F_GROUND = 1u << 13, F_SELF = 1u << 14,
    F_BACKSTOP = 1u << 15, F_AXIS = 1u << 16,
};

struct Props {
    uint32_t version = 0;           // mHkVersion (0 = no extension)
    bool solver = false;            // mHkSolver: the hook's solver on every model using the chain
    uint32_t mask = 0;              // the settings the file sets
    chain_solver::Settings settings;
};

// The chain file's properties for an rCnsChain resource; false when it has none (a vanilla file). Any thread.
bool get(uintptr_t res, Props& out);
// Some loaded chain file turns the solver on by itself (no list needed for it to run). Any thread.
bool any_solver();
// `src`'s settings named in `mask` over `dst`
void merge(uint32_t mask, const chain_solver::Settings& src, chain_solver::Settings& dst);

// the hooks (installed by ModelExtension): the XFS load wrapper 0x466510 (thiscall: ecx the object, the stream; retn 4)
// and MtSerializer::skipProperty 0x8CA480 (eax the reader, the property record; retn 4)
constexpr uintptr_t kXfsLoad = 0x466510, kSkipProperty = 0x8CA480;
extern uintptr_t orig_xfs_load, orig_skip;
bool __fastcall detour_xfs_load(uintptr_t obj, int edx, uintptr_t stream);
void detour_skip();

} // namespace chain_file_props
