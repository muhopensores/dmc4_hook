#include "ShellOwner.hpp"
#include "Devil4.hpp"
#include "MtDTI.hpp"
#include "PlayerShells.hpp"
#include <cstring>

namespace shell_owner {
namespace {

constexpr int kEnemyLine = 15, kLineCount = 32;
constexpr uintptr_t kPosition = 0x30;         // uCoord::mPos
constexpr uintptr_t kSourceActor = 0x1370;    // uShell::mpSrcActor (the first member after uActor)
constexpr uintptr_t kPlayerShellParent = 0x17B0;   // uPlShl::mpParent
constexpr size_t kLargestShell = 0x8000;      // (a class size past this isn't one)
constexpr int kDeepest = 4;                   // shells made by shells

template <typename T> T read(uintptr_t address) { return *reinterpret_cast<const T*>(address); }

const MtDTI* dti_of(uintptr_t unit) { return devil4_sdk::get_DTI(reinterpret_cast<void*>(unit)); }
bool is_a(uintptr_t unit, const char* class_name) {
    for (const MtDTI* dti = dti_of(unit); dti; dti = dti->mp_parent)
        if (dti->m_name && std::strcmp(dti->m_name, class_name) == 0) return true;
    return false;
}
const MtDTI* base_of(uintptr_t unit, const char* class_name) {
    for (const MtDTI* dti = dti_of(unit); dti; dti = dti->mp_parent)
        if (dti->m_name && std::strcmp(dti->m_name, class_name) == 0) return dti;
    return nullptr;
}
// two shells derive from uEnemy, not uShell: uEm021Shell (Echidna) and uEm022SpearShl (Credo's spear, mpEm022Parent)
bool enemy_shell(uintptr_t unit) {
    const MtDTI* dti = dti_of(unit);
    return dti && dti->m_name && std::strncmp(dti->m_name, "uEm", 3) == 0 &&
           (std::strstr(dti->m_name, "Shl") || std::strstr(dti->m_name, "Shell"));
}
// compared by address only: a stored pointer may be stale
bool on_line(uintptr_t unit, int line) { return devil4_sdk::check_exists_in_moveline(reinterpret_cast<void*>(unit), line); }
bool moving(uintptr_t unit) {
    for (int line = 0; unit && line < kLineCount; ++line)
        if (on_line(unit, line)) return true;
    return false;
}
float distance_squared(uintptr_t unit, const float* position) {
    const float* from = reinterpret_cast<const float*>(unit + kPosition);
    const float x = from[0] - position[0], y = from[1] - position[1], z = from[2] - position[2];
    return x * x + y * y + z * z;
}

// the enemy of the shell's own kind: "uEm018FireShl" -> the nearest unit on the enemy line whose class starts with "uEm018"
uintptr_t same_kind(uintptr_t shell, const float* near_position) {
    constexpr size_t kKindLength = 6;         // "uEm018"
    const MtDTI* dti = dti_of(shell);
    if (!dti || !dti->m_name || std::strncmp(dti->m_name, "uEm", 3) != 0) return 0;
    for (size_t index = 3; index < kKindLength; ++index)
        if (dti->m_name[index] < '0' || dti->m_name[index] > '9') return 0;   // uEmBombShl, uEmPushShl
    uintptr_t nearest = 0;
    float nearest_distance = 0.0f;
    for (const cUnit* unit = reinterpret_cast<const cUnit*>(devil4_sdk::get_moveline_top(kEnemyLine)); unit; unit = unit->mp_next_unit) {
        const uintptr_t enemy = reinterpret_cast<uintptr_t>(unit);
        if (enemy_shell(enemy)) continue;
        const MtDTI* enemy_dti = dti_of(enemy);
        if (!enemy_dti || !enemy_dti->m_name || std::strncmp(enemy_dti->m_name, dti->m_name, kKindLength) != 0) continue;
        const float distance = distance_squared(enemy, near_position);
        if (nearest && distance >= nearest_distance) continue;
        nearest = enemy;
        nearest_distance = distance;
    }
    return nearest;
}

uintptr_t resolve(uintptr_t attacker, const float* near_position, int depth) {
    if (!attacker || depth > kDeepest) return 0;
    const bool shell_enemy = enemy_shell(attacker) && is_a(attacker, "uEnemy");
    if (on_line(attacker, kEnemyLine) && !shell_enemy) return attacker;
    if (const uintptr_t owner = player_shells::owner_of_unit(attacker)) return resolve(owner, near_position, depth + 1);
    if (is_a(attacker, "uPlayer")) return attacker;
    const MtDTI* base = base_of(attacker, shell_enemy ? "uEnemy" : "uShell");
    if (!base) return 0;
    if (is_a(attacker, "uPlShl")) {
        const uintptr_t parent = read<uintptr_t>(attacker + kPlayerShellParent);
        return moving(parent) ? resolve(parent, near_position, depth + 1) : 0;
    }
    const uintptr_t source = shell_enemy ? 0 : read<uintptr_t>(attacker + kSourceActor);
    if (moving(source)) {
        if (const uintptr_t owner = resolve(source, near_position, depth + 1)) return owner;
    }
    // its own class's member: the first pointer in the fields after its base class to a unit on the enemy line, then to
    // another shell (its manager). A shell's target is a player, never an enemy
    const MtDTI* dti = dti_of(attacker);
    const size_t size = dti && dti->m_size <= kLargestShell ? dti->m_size & ~size_t{3} : 0;
    for (uintptr_t offset = base->m_size; offset < size; offset += 4) {
        const uintptr_t value = read<uintptr_t>(attacker + offset);
        if (value > 0x10000 && !(value & 3) && value != attacker && on_line(value, kEnemyLine) && !enemy_shell(value)) return value;
    }
    constexpr int kShellLine = 18;
    for (uintptr_t offset = base->m_size; offset < size; offset += 4) {
        const uintptr_t value = read<uintptr_t>(attacker + offset);
        if (value <= 0x10000 || (value & 3) || value == attacker || !on_line(value, kShellLine)) continue;
        if (const uintptr_t owner = resolve(value, near_position, depth + 1)) return owner;
    }
    return same_kind(attacker, near_position ? near_position : reinterpret_cast<const float*>(attacker + kPosition));
}

} // namespace

uintptr_t of(uintptr_t attacker, const float* near_pos3) { return resolve(attacker, near_pos3, 0); }

} // namespace shell_owner
