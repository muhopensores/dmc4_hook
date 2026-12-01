#pragma once
// Attack shapes of an actor this frame, as segments (2026-12-01; taken out of WaterWakes so the grass's press map uses
// the same walk). An actor's collision manager (uCollisionMgr) holds up to 32 groups; those with mAttr bit 0 (attack,
// uCollisionMgr::setVsAttr: 1 attack, 2 damage, 4 push, 8 grab) are its live hit shapes. Each cCollision is a segment:
// a capsule (kCollPrim type 3, cylinder 2) between mMat0's and mMat1's translations, a sphere (type 0) from last frame's
// centre to this one (the game sweeps attack spheres the same way, cCollisionGroup::updateAABB). Boxes (type 1) aren't
// seen on attacks and are left out.
#include <cstdint>
#include <vector>

namespace attack_shapes {

struct Segment {
    float a[3], b[3];     // game cm
    float radius;         // cm
    float moved[3];       // cm this frame (mMat0's translation now - last frame)
    float speed;          // |moved|
    int   type;           // kCollPrim type (0 sphere, 2 cylinder, 3 capsule)
};

// the player's mCollMgr pointer (uPlayer +0x1E8C), an enemy's embedded one (+0x1600); 0 unless its report actor (+0xD8)
// is the actor
uintptr_t collision_mgr(uintptr_t actor, bool player);

// appends the manager's attack segments that moved at least min_speed (and under 2000) cm this frame; returns how many
int segments(uintptr_t mgr, float min_speed, std::vector<Segment>& out);

} // namespace attack_shapes
