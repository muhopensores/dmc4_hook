#pragma once

#include <cstdint>
#include "SwordBlur.hpp"

// Extra models attached to another model at runtime (hats, coats, accessories): RE note model_attachments.md (DX9). A
// plain uDevil4Model unit built by hand (its DTI's newInstance returns 0), given its .mod with uModel::setModel, with a
// copy of its vtable whose move does nothing and whose moveAfter (the serial pass after every unit's move and moveEx,
// where the players have finished their matrices) keeps it attached and then runs the model's own update, so it never
// lags its owner. Two modes:
//   - RIGID: the model follows one joint of the owner (uCoord parent = the owner, parent number = that joint NUMBER), with
//     an offset in that joint's frame: what weapons do;
//   - SKIN: every joint of the model whose number the owner also has copies the owner joint's world matrix each frame,
//     through a cCnsMatrix per joint (what Nero's face, hair and coat do, initModel 0x7E3760). Joints the owner lacks stay
//     plain FK from their parent, so chains can drive them (coat tails); a joint a chain holds is left to the chain. The
//     shared joints need the owner's bind pose, or the mesh comes out offset.
// The model follows the owner's visibility (the owner hidden, or a player's mbActorTrans off: cutscenes) and dies with it
// (an owner that isn't moving any more). Default line 29: after the players (13) and enemies (15+); a room change kills
// it, so attachments are spawned again per room.
namespace model_attach {

enum Mode : int { RIGID = 0, SKIN = 1 };
constexpr int kDefaultLine = 29;

struct Offset {                      // RIGID: the model's place in the owner joint's frame (cm, quaternion x y z w)
    float pos[3]   = { 0.0f, 0.0f, 0.0f };
    float quat[4]  = { 0.0f, 0.0f, 0.0f, 1.0f };
    float scale[3] = { 1.0f, 1.0f, 1.0f };
};

// The attached model (a uDevil4Model unit), 0 when the .mod doesn't load. `mod_path`: game path without extension.
// `joint` (RIGID): the owner's joint number (-1 = its root).
uintptr_t spawn(uintptr_t owner, const char* mod_path, Mode mode, int joint = -1, const Offset* offset = nullptr,
                int line = kDefaultLine);

// Lets go of the owner (its constraints off the model's joints) and kills the unit (the game frees it two passes later).
void despawn(uintptr_t model);

// RIGID: what it hangs on from now on: `parent` (a model; the owner or another attachment of it) and its joint number
// (-1 = its root), the offset kept. The owner (visibility, lifetime) stays. An attachment on another attachment must
// have been spawned after it (same line: the parent's matrices are updated first).
void set_parent(uintptr_t model, uintptr_t parent, int joint);

// the game's sword blur on it (sdk/SwordBlur: drawn while the owner's motion has the second event table's bit 31 on,
// killed with the model; the owner's own weapon blurs are kept hidden meanwhile). One per model; false = not made
bool add_sword_blur(uintptr_t model, const char* efl, const sword_blur::Level* levels, int level_count);

// RIGID: joint `joint_no` of the model (a joint NUMBER) placed at its owner's joint `owner_joint` (a joint NUMBER),
// `pos` cm in that joint's frame, keeping its own FK rotation (translation only: a bow string's nock on the drawing hand).
// blend 0 = its FK place, 1 = there, between = mixed. It holds until changed; re-bound to the owner's joint every frame,
// run in the model's world pass (moveAfter: after the owner's matrices, so no lag). false = no such joint / not RIGID
bool follow_joint(uintptr_t model, int joint_no, int owner_joint, const float* pos, float blend);

// RIGID: a rope between two moving points: the joints `first_joint` .. first_joint + joint_count - 1 (joint NUMBERS, all
// children of the model's root) laid evenly from the owner's joint `owner_joint` (`offset` cm in its frame) to `end` (game
// cm, the world), each joint's +z along the rope. sag = how far its middle hangs (cm), wave / phase = a ripple's size (cm,
// none at the ends) and turn (radians). The owner's end is read in the model's own update, so it never lags the hand.
// It holds until set again; end = nullptr: off. false = no such joints / not RIGID
bool set_rope(uintptr_t model, int first_joint, int joint_count, int owner_joint, const float* offset, const float* end,
              float sag, float wave, float phase);

bool      is_attachment(uintptr_t model);   // one of ours (a tag in the block after the model)
uintptr_t owner_of(uintptr_t model);        // 0 once let go
bool      is_skin_constraint(uintptr_t model, uintptr_t constraint);   // `constraint` is one of this SKIN attachment's own

} // namespace model_attach
