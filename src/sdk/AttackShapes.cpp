#include "AttackShapes.hpp"
#include <cmath>

namespace attack_shapes {

uintptr_t collision_mgr(uintptr_t actor, bool player) {
    if (!actor) return 0;
    const uintptr_t mgr = player ? *reinterpret_cast<const uintptr_t*>(actor + 0x1E8C) : actor + 0x1600;
    if (!mgr || *reinterpret_cast<const uintptr_t*>(mgr + 0xD8) != actor) return 0;
    return mgr;
}

int segments(uintptr_t mgr, float min_speed, std::vector<Segment>& out) {
    if (!mgr) return 0;
    int n = 0;
    const auto* slots = reinterpret_cast<const uintptr_t*>(mgr + 0x358);   // mppCollisionGroup, 32 slots
    for (int s = 0; s < 32; ++s) {
        const uintptr_t g = slots[s];
        if (!g || (*reinterpret_cast<const uint32_t*>(g + 8) & 1) == 0) continue;   // mAttr bit 0: attack
        const int num = *reinterpret_cast<const int*>(g + 0x94);                    // mNum
        const auto* cols = *reinterpret_cast<const uintptr_t* const*>(g + 0x9C);    // mppCollision
        if (!cols || num <= 0 || num > 64) continue;
        for (int i = 0; i < num; ++i) {
            const uintptr_t c = cols[i];
            const uintptr_t prim = c ? *reinterpret_cast<const uintptr_t*>(c + 4) : 0;
            if (!prim) continue;
            const int type = *reinterpret_cast<const int*>(prim);
            if (type == 1) continue;   // boxes: none seen on attacks
            const float r = *reinterpret_cast<const float*>(prim + 0xC) * *reinterpret_cast<const float*>(c + 8);
            if (!(r > 0.0f && r < 1000.0f)) continue;
            const float* now0 = reinterpret_cast<const float*>(c + 0x70);   // mMat0's translation
            const float* old0 = reinterpret_cast<const float*>(c + 0xF0);   // mOldMat0's
            const float* a = (type == 0) ? old0 : now0;
            const float* b = (type == 0) ? now0 : reinterpret_cast<const float*>(c + 0xB0);   // mMat1's
            Segment seg{};
            for (int k = 0; k < 3; ++k) {
                seg.a[k] = a[k];
                seg.b[k] = b[k];
                seg.moved[k] = now0[k] - old0[k];
            }
            seg.speed = std::sqrt(seg.moved[0] * seg.moved[0] + seg.moved[1] * seg.moved[1] + seg.moved[2] * seg.moved[2]);
            if (!(seg.speed >= min_speed && seg.speed < 2000.0f)) continue;
            seg.radius = r;
            seg.type = type;
            out.push_back(seg);
            ++n;
        }
    }
    return n;
}

} // namespace attack_shapes
