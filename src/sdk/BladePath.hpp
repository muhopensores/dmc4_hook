// BladePath.hpp: the way an attacking shape came through a point, for blood, sparks and cuts along the blade.
#pragma once
#include <cstdint>

namespace blade_path {

bool install();
// how far the shape of `attacker_group` (a cCollisionGroup) that struck moved at point3 since the last tick, cm. 0 0 0 = not known
void through(uintptr_t attacker_group, const float* point3, float* path3);

} // namespace blade_path
