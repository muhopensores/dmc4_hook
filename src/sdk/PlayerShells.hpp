#pragma once
// player_shells - hit objects a character's code makes (Vibed/Vergil/v4_summons.md V4.2; SE uPlShlSE's role): game
// units on the shell line (0x12) owned by a player, hitting with the owner's shell data (character file <shells col=
// atk=>: SE's per-character mpShellColData / mpShellAtkData) through a .col group and an .atk entry, as SE's
// setShellCollision 0x50D620 and Dante's Judgement Cut shell (uPlDanteShl019 0x81F8A0) do. Optional: a model, a straight
// mover with a wall test, sticking to an actor's joint. Code reaches a shell by handle (index + generation), never by
// pointer: a room change, the owner going away or a rollback rewind can free it any frame.
//
// Threads: a shell's update runs in its unit's move, a job thread (every unit line is parallel): it may read the game and
// change its own shell (position, velocity, collision, model, end). spawn() may be called from any thread (the game's
// sUnit::addBottom locks); the handle table has its own lock. hit runs in the collision pass, destroy in the unit's
// destructor (both serial).
#include <cstdint>

namespace player_shells {

struct Hit {                 // a hit callback's view of what one of the shell's groups struck
    uintptr_t victim;        // the struck actor (the struck group's manager's report actor), 0 if none
    uintptr_t group;         // the struck cCollisionGroup
    uintptr_t own_group;     // the shell's group that hit
    float pos[3];            // where (the struck group's shrink hit position, game cm)
    int can_stick;           // the struck manager lets weapons stick in it (+0x34E: Lucifer's pins; SE's swords use it too)
};

struct Class {
    const char* name = "";
    uint32_t fields_size = 0;                                           // zeroed bytes per shell for the class's own state
    void (*update)(uint32_t shell, void* fields, float dt, void* user) = nullptr;   // each tick (dt = game frames)
    void (*hit)(uint32_t shell, void* fields, const Hit* hit, void* user) = nullptr;
    void (*wall)(uint32_t shell, void* fields, const float* pos3, const float* normal3, void* user) = nullptr;   // the mover hit the stage
    void (*destroy)(uint32_t shell, void* fields, void* user) = nullptr;    // last call; the handle is dead after it
    void* user = nullptr;
};

int add_class(const Class& c);                 // the class id (>= 0); -1 = too many
// A shell of class `cls` owned by player `owner` at pos3 (game cm), facing `yaw` (radians about +Y). 0 = failed (no
// such class / owner, out of slots or memory). Its collision data is the owner's character file <shells>.
uint32_t spawn(int cls, uintptr_t owner, const float* pos3, float yaw);
// ... with its own collision data instead (.col / .atk paths without extension) and any live unit as its owner: an
// enemy's projectile (its .col group's kind says whom it hits, as for the enemy's own groups)
uint32_t spawn_with(int cls, uintptr_t owner, const float* pos3, float yaw, const char* col, const char* atk);

uintptr_t unit(uint32_t shell);                // the game unit, 0 when gone
void set_speed(uint32_t shell, float rate);    // its cWorkRate multiplier (1 = normal)
void* fields(uint32_t shell);                  // the class's state, nullptr when gone
uintptr_t owner(uint32_t shell);
uintptr_t owner_of_unit(uintptr_t unit);       // by the game unit: 0 when it isn't one of these shells, nor adopted
// other hit shapes of the hook's own (attack_sphere, MoveDef's <shell>): whose they are, for owner_of_unit. Until 2026-12-31
// nobody's: in co-op their hits counted for player 1, and in PvP they passed through players
void adopt(uintptr_t unit, uintptr_t owner);
void disown(uintptr_t unit);                   // in its destructor
bool adopted(uintptr_t unit);
int class_of(uint32_t shell);                  // -1 when gone
bool get_pos(uint32_t shell, float* pos3);
void set_pos(uint32_t shell, const float* pos3);
void set_rot(uint32_t shell, const float* quat4);   // x y z w, game axes
void look_along(uint32_t shell, const float* dir3); // its +Z along dir3, +Y up (SE sMath::setOrientationZY)
void set_velocity(uint32_t shell, const float* vel3, bool wall_test);   // cm per frame; the mover runs each tick
bool set_model(uint32_t shell, const char* mod_path);   // drawn with it from now on (lit as its owner)
// its model (set_model first) plays block `block` of an .lmt (path without extension, loaded into the model's bank 0) at
// `speed` from frame 0, its frames advancing each tick; looping as the block's loop frame says. False = no model / no LMT
bool play_motion(uint32_t shell, const char* lmt_path, int block, float speed);
void show(uint32_t shell, bool visible);
// A hit group: .col group `col_group` with .atk entry `atk_entry` (the owner's <shells> files), lasting `life` frames,
// following the shell; `through` = it passes on after a hit (else it stops at the first, mNoThrough). Each call is a new
// group (a target already hit is hit again). False = no shell data / no such group.
bool set_collision(uint32_t shell, int col_group, int atk_entry, float life, bool through);
void clear_collision(uint32_t shell);          // its groups end now
// The range type (0 melee, 1 ranged, 2 grab) of an attack group's own copy of its .atk entry: from a hit callback it is
// what the struck actor's damage code reads (uActor::damagePreMessage 0x4A7F30 sends hitMessage first). False = refused.
bool set_group_range(uintptr_t attack_group, int range_type);
// Follows `actor`'s joint nearest pos3 from now on, keeping its place and turn relative to that joint (and stops moving
// by itself). False = no such actor / joints.
bool stick(uint32_t shell, uintptr_t actor, const float* pos3);
void unstick(uint32_t shell);
uintptr_t stuck_to(uint32_t shell);            // the actor, 0 if none (or gone: then it was let go)
// An effect (.efl path without extension) at the shell: following it (kept: it fades when the shell ends) or placed where
// it is now, turned as it is. `group` = the .efl GroupFlag mask (the owner's variant). Returns the uDevil4Effect, 0 = none.
uintptr_t effect(uint32_t shell, const char* efl_path, bool follow, uint32_t group);
// Goes away: its groups end, its following effects fade, and it stays (hidden, no hits, no more callbacks but destroy)
// for 30 frames so they can, then the game frees it (destroy). The handle is dead at once.
void end(uint32_t shell);
// Live shells of a class (cls -1 = any) and owner (0 = any): their handles into out (max), the count.
int list(int cls, uintptr_t owner, uint32_t* out, int max);

bool install();                                // the rollback range; true once in

} // namespace player_shells
