#pragma once
// last_hit - who hit an actor last, for any actor (sdk/EnemyClasses keeps the plugins' enemies' own hits): the player or
// the enemy behind the attack (sdk/ShellOwner through projectiles, sdk/Clones to the player a clone copies), taken in
// uActor::damagePreMessage by sdk/HitSlow's hook. With two players it says whose kill it was. Presentation / rewards only:
// not a rollback range.
#include <cstdint>

namespace last_hit {

void note(uintptr_t attack_group, uintptr_t victim);   // HitSlow's hook
uintptr_t attacker_of(uintptr_t victim);               // 0 = nobody known, or his last hit is over 10 seconds old

} // namespace last_hit
