/*
 * dmc4_plugin.h: the dmc4_hook plugin API (DLL plugins for Devil May Cry 4 DX9, 32-bit).
 *
 * A plugin is a 32-bit DLL in the game folder's plugins\ folder. dmc4_hook loads every DLL there at startup
 * (before the game's window opens, in file-name order), checks its ABI, and calls its dmc4_plugin_init. From then on
 * the plugin works through the dmc4_api table it was given: callbacks on the game frame and in the hook's menu, its own
 * log, settings saved in dmc4_hook.cfg, and hooks on the game's code.
 *
 * Rules
 * - The interface is plain C: functions take and return C types only, and a plugin must not let a C++ exception leave a
 *   callback. Any compiler that makes 32-bit Windows DLLs works.
 * - dmc4_api only ever grows at the end. api->version says which functions this hook has (see DMC4_PLUGIN_API_VERSION
 *   at each one); a plugin that needs a newer function checks api->version first. A change that breaks plugins raises
 *   DMC4_PLUGIN_ABI instead, and the hook then refuses plugins built for the old one.
 * - Threads: init runs on the game's main thread before the window exists; frame callbacks run on the game thread
 *   once per game frame; panel callbacks run where the hook draws its menu. Don't touch game state from a panel
 *   callback: set a flag there and act on it in the frame callback.
 * - A plugin that crashes inside a callback (an access violation, an uncaught exception) is stopped: its callbacks
 *   are removed and the menu shows where it crashed. The DLL stays loaded (its hooks may still be in the game's code),
 *   so a crash can still leave the game in a bad state. Restart the game after fixing it.
 * - Hooks go through api->hook / api->hook_at, not a MinHook of the plugin's own: two copies of MinHook in one process
 *   don't know about each other's hooks. Install them in dmc4_plugin_init, before the game runs.
 * - Co-op: up to four players can play at once (dmc4_hook's split-screen co-op). Never assume one player: get them from
 *   api->players, and do per-player work for each of them. Most game code reads "the player" from sMediator::mpPlayer;
 *   co-op points it at player 2-4 while their units update, so the same game function acts for whoever is in there.
 *   To act for a particular player from a frame callback, wrap the work in api->players->run_as.
 *
 * A plugin exports two functions (DMC4_PLUGIN_ABI_EXPORT() writes the first):
 *     uint32_t dmc4_plugin_abi(void);   returns DMC4_PLUGIN_ABI
 *     int dmc4_plugin_init(const dmc4_api* api, dmc4_plugin* self, dmc4_plugin_info* info);   0 = loaded
 * See plugin_sdk\example\hello_plugin.cpp.
 */
#ifndef DMC4_PLUGIN_H
#define DMC4_PLUGIN_H

#include <stdint.h>

#ifdef __cplusplus
#define DMC4_EXTERN_C extern "C"
extern "C" {
#else
#define DMC4_EXTERN_C
#endif

#define DMC4_PLUGIN_ABI 1          /* breaking changes: a plugin built for another ABI isn't loaded */
#define DMC4_PLUGIN_API_VERSION 73 /* additions: functions appended to dmc4_api (and to the tables it points to) */

#define DMC4_PLUGIN_EXPORT DMC4_EXTERN_C __declspec(dllexport)
#define DMC4_PLUGIN_ABI_EXPORT() DMC4_PLUGIN_EXPORT uint32_t dmc4_plugin_abi(void) { return DMC4_PLUGIN_ABI; }

/* the hook's record of a loaded plugin; pass it back to every api function that asks for it */
typedef struct dmc4_plugin dmc4_plugin;

typedef void (*dmc4_callback)(void* user);

enum { DMC4_LOG_INFO = 0, DMC4_LOG_WARN = 1, DMC4_LOG_ERROR = 2 };

/* filled by the plugin in dmc4_plugin_init, with strings that live as long as the DLL (string literals) */
typedef struct dmc4_plugin_info {
    uint32_t size;            /* sizeof(dmc4_plugin_info) in the hook */
    const char* name;         /* shown in the menu; the file name when NULL */
    const char* version;
    const char* author;
    const char* description;
} dmc4_plugin_info;

/* ---- the game (api->game, version 2): dmc4_hook's SDK (sdk/Devil4.hpp) for plugins ----
 *
 * Pointers to the game's own objects (units, players, resources, effects) come back as void*; their layouts are in
 * dmc4_hook's sdk headers. A unit can be destroyed between two frames, so don't keep such a pointer past the frame you
 * got it in without checking it again (in_moveline). Everything here runs game code: call it from the game thread
 * (on_frame, or a hook on the game's code), not from a panel. Booleans are ints: 0 = false. Functions that take a
 * player want a uPlayer (DMC4_OBJ_LOCAL_PLAYER, or one found on unit line 13). */

enum dmc4_object {
    DMC4_OBJ_AREA = 0,           /* sArea: rooms, the game state (paused flag) */
    DMC4_OBJ_UNIT = 1,           /* sUnit: the 32 unit lines */
    DMC4_OBJ_RENDER = 2,         /* sRender */
    DMC4_OBJ_MEDIATOR = 3,       /* sMediator: mission, player, cameras */
    DMC4_OBJ_LOCAL_PLAYER = 4,   /* sMediator's player (uPlayer), NULL outside a stage. NOT "the" player in co-op: player 1
                                  * in a frame callback, but whoever's update is running inside a hook on game code. Use
                                  * api->players (version 3) to go through the players. */
    DMC4_OBJ_LOCAL_CAMERA = 5,   /* uCameraCtrl */
    DMC4_OBJ_PLAYER_CAMERA = 6,  /* cCameraPlayer */
    DMC4_OBJ_STYLISH_COUNT = 7,  /* sStylishCount: the style meter */
    DMC4_OBJ_WORK_RATE = 8       /* sWorkRate: game speed */
};

enum dmc4_body { DMC4_BODY_LOWER = 0, DMC4_BODY_UPPER = 1, DMC4_BODY_THIRD = 2 };   /* a player's motion controllers */

/* uActor::mActorStatus bits (SE's ACTOR_STATUS), api->game->actor_status */
enum dmc4_actor_status {
    DMC4_AS_GROUND = 1, DMC4_AS_AIR = 2, DMC4_AS_DOWN = 4, DMC4_AS_DAMAGE = 8, DMC4_AS_GUARD = 0x10, DMC4_AS_PARRY = 0x20,
    DMC4_AS_GRAB = 0x40, DMC4_AS_DEAD = 0x80, DMC4_AS_APPEAR = 0x100, DMC4_AS_BUSTER = 0x200, DMC4_AS_BLOCKING = 0x400
};

/* An enemy's decision (api->game->on_think): every enemy picks its next action through cThinkMgr::GetActionNo when its
 * current one ends. `action` is the AI's answer, the class's own action number (-1 = none: the class then keeps its
 * current state or uses a default); set it to change what the enemy does. `caller` tells which class and state asked
 * (the return address of the call in the game's code). Some callers start the answer without checking for -1 (Frost,
 * Assault, Blitz, ...: -1 there crashes the game); Vibed\RE\think_mgr.md lists them. */
typedef struct dmc4_think_call {
    void* enemy;          /* the deciding unit (the one holding the think manager), NULL if it wasn't found */
    void* think_mgr;      /* its cThinkMgr */
    uintptr_t caller;     /* return address of the GetActionNo call */
    int action;           /* the answer; the callback may change it */
} dmc4_think_call;
typedef void (*dmc4_think_fn)(void* user, dmc4_think_call* call);

typedef struct dmc4_game_api {
    uint32_t size;   /* sizeof(dmc4_game_api) in the hook: functions are only appended (each says its api version) */

    /* ---- version 2 ---- */

    /* the game's singletons (dmc4_object); NULL while they don't exist */
    void* (*object)(int which);

    /* state */
    int (*is_paused)(void);          /* the game is paused (aGame) */
    int (*in_gameplay)(void);        /* a player exists and the game isn't paused */
    int (*is_playing)(void);         /* the local player exists with HP above 0 */
    int (*in_bloody_palace)(void);   /* mission 50 */
    int (*is_loading)(void);         /* no room yet, or its enemies are loading */
    int (*enemy_count)(void);        /* units on the enemy line (15) */
    float (*style_rank)(void);       /* the style meter's current tier (sStylishCount) */
    int (*key_down)(uint32_t vk);    /* a key in the game's own keyboard state (Windows virtual-key code) */

    /* units: 32 lines (sUnit::mMoveLine), each a linked list of cUnit (players 13, enemies 15, shells 18, effects 20) */
    void* (*line_top)(int line);                     /* the first unit of a line, NULL when empty */
    int (*in_moveline)(void* unit, int line);        /* the unit is (still) on that line */
    void* (*dti_of)(void* object);                   /* the object's MtDTI (class info) */
    void (*center)(void* unit, float* out_xyz);      /* a uModel's centre position (vtable slot 33) */

    /* resources: sResource::create / release (a reference each). mode 1 = load now. */
    void* (*load_resource)(void* dti, const char* path, uint32_t mode);
    void (*release_resource)(void* resource);

    /* effects (.efl): returns the uDevil4Effect, NULL if it couldn't be made */
    /* by path (without .efl), following `owner` (or placed at pos / rot when stationary: pos 4 floats, rot a quaternion
     * x y z w), on unit line unit_line (0x14 for effects), group / material masks (0xFFFFFFFF = all) */
    void* (*effect)(const char* efl_path, void* owner, int unit_line, uint32_t group, uint32_t material, int stationary,
                    const float* pos, const float* rot);
    void (*effect_end)(void* effect);                /* the effect's own culling call: it fades out and goes */
    /* from the game's effect table (0x39 lists of .efl paths): placed (stay) or following a parent (const) */
    void* (*effect_stay)(int list, int index, const float* quat, const float* pos, void* owner, int register_on_owner);
    void* (*effect_const)(int list, int index, void* parent, uint32_t group, uint32_t material, int unit_line, void* owner);
    /* a player's own effect list (128 entries): register under an id, then kill (at once) or finish (let it fade) */
    void (*register_effect)(void* effect, void* player, int type, int id);
    void (*kill_effect)(void* player, int id);
    void (*finish_effect)(void* player, int id);

    /* sounds */
    void (*player_se)(void* player, int id);         /* a sound from the player's own sound bank, on the player */

    /* players */
    /* one body half (dmc4_body): motion = bank << 8 | index, attr, interpolation frames, start frame, speed */
    void (*request_motion)(void* player, int body, int motion, uint32_t attr, float interp, float start, float speed);
    /* the whole body (uPlayer::requestSetMotion_2): motion id, mode, speed, start frame, interpolation frames */
    void (*request_motion_all)(void* player, uint32_t motion, uint32_t mode, float speed, float start, float interp);
    void (*neutral_air)(void* player);               /* back to the neutral air state (falling, can act) */
    void* (*held_weapon)(void* player);              /* the weapon unit in hand, or NULL */
    uint32_t (*ground_material)(void* player);       /* the effect material mask of the ground under the player */
    /* motion banks (uModel +0xA38, 16 slots): load an .lmt into one, empty it, or read it (an rMotionList, NULL = empty) */
    int (*load_motion_bank)(void* model, const char* lmt_path, int bank);
    void (*unload_motion_bank)(void* model, int bank);
    void* (*motion_bank)(void* model, int bank);
    /* cancel scripts (.ctn): the next motion request reads bank : index of the player's rCharTbl; or run a script built
     * in memory (it must outlive the motion; call on the tick after the motion request) */
    void (*borrow_ctn)(void* player, uint32_t bank, uint32_t index);
    void (*install_ctn_script)(void* player, const void* script);

    /* ---- version 5 ---- */

    /* enemies the hook can spawn (its EnemySpawn list: 0 Scarecrow (Leg) ... 22 Dante); the English name, NULL past it */
    int (*enemy_type_count)(void);
    const char* (*enemy_type_name)(int type);
    /* spawns one enemy of that type near the local player; 1 = spawned, 0 = no player or no such type */
    int (*spawn_enemy)(int type);

    /* ---- version 7 ---- */

    /* every enemy decision through fn (game thread, inside the enemy's update; keep it short). Returns an id > 0. Several
     * callbacks run in the order they were added, each seeing the answer the one before left. */
    int (*on_think)(dmc4_plugin* self, dmc4_think_fn fn, void* user);
    void (*remove_think)(dmc4_plugin* self, int id);
    /* a unit's state bytes (cUnit +0x14: low byte = its action / mode, then the action's sub-steps), 0 for NULL */
    uint32_t (*unit_state)(void* unit);
    /* an actor's status bits (uActor::mActorStatus +0xEA8, dmc4_actor_status), 0 for NULL */
    uint32_t (*actor_status)(void* actor);

    /* ---- version 15 ---- */

    /* an effect (.efl path without extension) following joint `joint` (a joint NUMBER, -1 = the root) of `parent` (a
     * model), at ofs3 (cm, the joint's frame) turned by quat4 (x y z w; NULL = none), on line 0x14. Group / material masks
     * as effect(). The uDevil4Effect, NULL if it couldn't be made */
    void* (*effect_joint)(const char* efl_path, void* parent, int joint, const float* ofs3, const float* quat4,
                          uint32_t group, uint32_t material);

    /* ---- version 24 ---- */

    /* the u offset of a model's material `index` (the .mod's material order; uMaterial +0xB0): scrolls its textures
     * (SE's material UV animation). 1 = set */
    int (*set_material_scroll)(void* model, int index, float u);
    /* the actor a collision group belongs to (its manager's report actor): for a hit, the unit struck. NULL = none */
    void* (*group_actor)(void* group);
    /* a collision group's next hit takes entry `entry` of its own manager's .atk (cCollisionGroup's attack status for
     * the hit; sdk/HitSlow reads it after the hit). 1 = set */
    int (*group_use_entry)(void* group, int entry);

    /* ---- version 25 ---- */

    /* an actor's velocity (uActor::mVel, game cm per frame): get3 (may be NULL) gets it, then set3 (may be NULL)
     * replaces it. The actor: a unit on the enemy line (15) or a player. 1 = done, 0 = not such an actor. A pull, a
     * push (CustomProjectile's black hole sets it on its hits; DMC5 Void Slash's rift does the same) */
    int (*actor_velocity)(void* actor, const float* set3, float* get3);

    /* ---- version 30 ---- */

    /* the object is of that class or derives from it (MtObject::isKindOf by class name, e.g. "uStageSetSnatch", a
     * Grim Grip). 1 = it is */
    int (*is_kind_of)(void* object, const char* class_name);

    /* ---- version 32 ---- */

    /* holds an enemy this tick (a grab, FreeRide's hold made general): its hit-stop timer topped up to `frames` (at
     * least), so it stands frozen in its own pose with every routine skipped, its velocity zeroed, and placed at pos3
     * (game cm; NULL = where it is) turned by quat4 (x y z w; NULL = as it is). Call every tick to keep it; stopping (or
     * enemy_release) lets it go. 1 = held, 0 = not a live unit on the enemy line */
    int (*enemy_hold)(void* enemy, const float* pos3, const float* quat4, float frames);
    /* ends a hold now: the hit-stop timer to 0 (a live enemy only) */
    void (*enemy_release)(void* enemy);
    /* a model's transparency (uDevil4Model::mTransparency +0xE20; drawing skips it at <= 0, as ModelExtension's
     * <hide>): set3 isn't NULL = *set becomes it. Returns the value (after any set), -1 = not a uDevil4Model. The game
     * rarely writes it for a player's sub-models (a camera fade of a model on a move line can): write it every frame */
    float (*model_transparency)(void* model, const float* set);
    /* ---- version 50 ---- */
    /* the next unit on the same line after `unit` (cUnit::mp_next_unit), NULL at the end: with line_top, a walk over a
     * line's units (Ryu's plugin: new enemies on the enemy line) */
    void* (*line_next)(void* unit);
    /* ---- version 60 ---- */
    /* slows one enemy without a hit: it runs at `rate` (0-1 of its own speed) for `frames` game frames, as the .atk slows
     * do (sdk/HitSlow: a new slow replaces it; a hit whose entry has an ATKX record without a slow ends it, unless
     * `through_hits`). 1 = slowed, 0 = not a live unit on the enemy line */
    int (*enemy_slow)(void* enemy, float rate, float frames, int through_hits);
    /* ---- version 64 ---- */
    /* the frames left of an enemy's hit stop: what enemy_hold keeps topped up, so more than the hold's own frames means
     * something hit the held enemy since. -1 = not a live unit on the enemy line */
    float (*enemy_hit_stop)(void* enemy);
    /* ---- version 65 ---- */
    /* the mission's difficulty: 0 Human, 1 Devil Hunter, 2 Son of Sparda (Heaven or Hell, Hell and Hell too), 3 Dante Must
     * Die, 4 Legendary Dark Knight. The damage between players and enemies follows it by itself (uDamage::calcEmPlCorrect /
     * calcPlEmCorrect); an enemy class reads it for how it fights */
    int (*difficulty)(void);
    /* ---- version 71 ---- */
    /* who hit this actor last (an enemy or a player): the player or the enemy behind the attack, a clone's owner for a
     * clone's. With several players: whose kill it was. NULL = nobody known, or over 10 seconds ago. The first call starts
     * the watch, so ask once early */
    void* (*last_attacker)(void* actor);
} dmc4_game_api;

/* ---- player classes (api->players, version 10): new characters made from the game's ----
 *
 * A class is a copy of a base character's class (Nero's or Dante's): the base's constructor builds the object, in
 * memory with room for the class's own members after it (extra_size bytes, zeroed), and the object gets the class's
 * vtable: the base's, with the class's slots replaced (and extra_slots new ones after the base's 184 / 222). What
 * isn't replaced runs as the base character, so a class with no slots plays exactly as its base. The class is also a
 * character: it has a name and file prefix (MoveDef's character=), and takes its base's role (the game's player number
 * and room area byte, its save block and key bindings). Vibed/Vergil/README.md (V2).
 *
 * Slot functions are called by the game as thiscall (ecx = the player). In C write them as
 *     void* __fastcall my_slot(void* player, void* edx_unused, <the slot's arguments>)
 * __fastcall with an unused second argument has thiscall's registers and stack cleanup. players->base_slot gives the
 * base's function to call from inside. A crash inside a slot function can't be caught (the game calls it): it takes
 * the game down. Slot 0 (the deleting destructor) is the hook's unless replaced: it calls `destroy`, then the base's.
 * Slot 5 (setup) is the hook's unless replaced too: the base's setup, loading the class's own files where its
 * character file nativePC\character\<name lower case>.xml names them (body, head, hair, coat, DT models, coat chains,
 * collision, tables, sounds, motion banks) and the base's otherwise; its <remap>s play the character's own motions
 * where the game's shared code plays fixed numbers (walk, run). Format: Vibed/CustomCharacter/manifest.md in the
 * hook's notes.
 * Rollback netplay rewinds the game's heap: keep a class's per-player state in its own memory (extra_size, class_fields),
 * which lives in the player object, not in the plugin's globals or its own allocations, which a rewind doesn't touch. */
enum { DMC4_CHAR_NERO = 0, DMC4_CHAR_DANTE = 1 };

typedef struct dmc4_player_slot {
    int index;      /* vtable slot, 0-based */
    void* fn;       /* the class's function (thiscall, see above) */
} dmc4_player_slot;

typedef struct dmc4_player_class {
    uint32_t size;                   /* sizeof(dmc4_player_class) where the plugin was built */
    const char* name;                /* the character's name ("Vergil"), unique */
    const char* file;                /* its file prefix ("pl030"), unique, or NULL */
    int base;                        /* DMC4_CHAR_NERO / DMC4_CHAR_DANTE: the class it copies and the role it takes */
    const char* parent;              /* a character whose MoveDef moves it also runs (same base), NULL = none */
    uint32_t extra_size;             /* bytes of the class's own members after the base's object */
    const dmc4_player_slot* slots;   /* the replaced (and new) slots; copied */
    int slot_count;
    int extra_slots;                 /* new slots after the base's; their functions come from `slots` */
    const char* archive;             /* the player archive loaded for it (set_player1), NULL = the base's */
    /* after the object is built (fields = its extra_size bytes) / before the base's destructor runs. Game thread; a
     * crash in them stops the plugin. */
    void (*create)(void* player, void* fields, void* user);
    void (*destroy)(void* player, void* fields, void* user);
    void* user;
    uint32_t flags;                  /* (version 11) DMC4_CLASS_* */
    /* (version 12) the class's character actions: action 35 + i, two words each (the limit word setAction puts in
     * uPlayer +0x1550, and the status word), over its base's (Dante 35-57, Nero 35-39); copied. The class's slot 153
     * (moveActionLower) runs the actions it adds (players->set_action starts one). NULL = the base's. */
    const uint32_t* actions;
    int action_count;
    /* (version 16) which block plays when the game asks the player's body or coat for `motion` (bank << 8 | index):
     * the motion to play instead, or DMC4_MOTION_FILE for the character file's <remap>s. The layer keeps the number
     * asked for (shared code compares it: walk 1, run 2 / 3), as with <remap>. For motions that depend on the class's
     * state (a held weapon's walk); a change shows at the next request of that motion. Game thread, on every motion
     * set: keep it cheap. NULL = the <remap>s only. */
    uint32_t (*motion)(void* player, uint32_t motion, void* user);
    /* (version 27) a hash of the class's fields that two machines in a netplay session can compare (dmc4_hook's
     * battle snapshot: a desync shows as a mismatch): plain values only, never pointers or handles, which differ per
     * machine. Game thread, once a checked tick per player: keep it cheap. NULL = not compared */
    uint32_t (*checksum)(void* player, const void* fields, void* user);
} dmc4_player_class;

#define DMC4_MOTION_FILE 0xFFFFFFFFu   /* dmc4_player_class::motion: the character file's <remap>s decide */

/* dmc4_player_class::flags (version 11)
 * DMC4_CLASS_OWN_MOVES: the class has an attack table of its own instead of its base's (uPlayer's kAtckDefTbl rows,
 * which decide what each button press starts): none of the base's attacks, only rows its own moves add (add_move_row,
 * add_move, MoveDef files). Without any, the class has no attacks. */
#define DMC4_CLASS_OWN_MOVES 0x1u
/* DMC4_CLASS_OWN_OBJECT (version 14): the object is a plain uPlayer with the hook's own head / hair / coat / collision,
 * set up from the character file (nativePC\character\<name>.xml), not the base's object: the base is only the role
 * (player ID, bindings, save block). base_slot() then gives the hook's defaults (uPlayer's slots plus what a player
 * needs: jump, joints, sub-models); the class's fields start after the hook's block; new slots start at 185.
 * Vibed/RE/own_player_class.md. */
#define DMC4_CLASS_OWN_OBJECT 0x2u
/* DMC4_CLASS_LOCKON_NO_STANCE (version 33): with DMC4_CLASS_OWN_OBJECT, lock-on works without a lock-on stance table
 * (no long weapon, no stance motions): the target, camera and HUD as usual, but never the stance, its strafing walk
 * or the gun's aim pose (mPose.stat stays 0; updateLockOn takes the lock-on button alone); the player moves freely
 * with lock-on held (Ryu). */
#define DMC4_CLASS_LOCKON_NO_STANCE 0x4u
/* DMC4_CLASS_NO_LOCKON_ROLL (version 34): with DMC4_CLASS_OWN_OBJECT, a jump with lock-on held is a plain jump: no
 * lock-on side roll / back flip (DX9's pose jump, action 18), whatever the stick (Ryu: his slide is his roll). */
#define DMC4_CLASS_NO_LOCKON_ROLL 0x8u

/* ---- the players (api->players, version 3): which player is which, with and without co-op ---- */
struct dmc4_enemy_hit;   /* (version 47) players->incoming_hit fills one; defined with the enemies' API below */
typedef struct dmc4_players_api {
    uint32_t size;   /* sizeof(dmc4_players_api) in the hook: functions are only appended */

    /* ---- version 3 ---- */

    int (*count)(void);                    /* players in the stage: 1 without co-op, up to 4 with it, 0 outside a stage */
    void* (*get)(int index);               /* that player's uPlayer (0 = player 1 ... 3), NULL = none */
    int (*index_of)(void* unit);           /* 0-3 for a player, -1 for anything else */
    int (*has_keyboard)(void* player);     /* the keyboard's keys are this player's (co-op lets any player have them) */
    void* (*keyboard_player)(void);        /* the player who has the keyboard, NULL = nobody / not in a stage */
    /* where that player's view is on the game's screen, as fractions (left, top, right, bottom); 0 when he has none
     * there (without split screen only player 1's view shows, the whole screen) */
    int (*view_rect)(int index, float* rect4);
    void* (*current)(void);                /* sMediator's player right now: whose context game code is running in */
    /* fn(user) with `player` as the game's player (sMediator::mpPlayer, his camera, pad and lock-on values), for game
     * functions that act on "the player". Returns 1 when fn ran in his context. 0 = fn wasn't called: not a player, or
     * another player's context is active (inside a hook on a player's update: there, the running player is current()).
     * Game thread only. A crash in fn stops the plugin and still puts the context back. */
    int (*run_as)(dmc4_plugin* self, void* player, dmc4_callback fn, void* user);

    /* ---- version 10: characters and player classes (see dmc4_player_class above) ---- */

    /* the characters: the game's two (DMC4_CHAR_NERO, DMC4_CHAR_DANTE), then every registered one */
    int (*character_count)(void);
    const char* (*character_name)(int character);            /* NULL past the list */
    int (*find_character)(const char* name_or_file);         /* by name or file prefix, case-insensitive; -1 = none */
    int (*character_of)(void* player);                       /* a uPlayer's character, -1 for NULL */
    int (*character_base)(int character);                    /* DMC4_CHAR_NERO / DMC4_CHAR_DANTE, -1 past the list */
    /* a new player class (call from dmc4_plugin_init): its character number, -1 = refused (logged) */
    int (*register_class)(dmc4_plugin* self, const dmc4_player_class* cls);
    /* the base's function in slot `slot` of a registered class (to run the base's step from a replaced slot), 0 = none */
    uintptr_t (*base_slot)(int character, int slot);
    /* the class's own memory in one of its players (extra_size bytes), NULL for any other player */
    void* (*class_fields)(void* player);
    /* player 1 of the rooms built from now on: that character (its archive is loaded first, then every room makes it),
     * -1 = the game's own choice again. Game thread (on_frame), not from init. */
    void (*set_player1)(int character);

    /* ---- version 11: motions and actions, for a class's slot functions (game thread, that player's own update) ---- */

    /* play motion `motion` (bank << 8 | block) on the whole body, the coat following (uPlayer::requestSetMotion,
     * forcible): attr 0 = once (0x15 = loop, 4 / 5 = the game's battle / air forms), interp = blend frames, start =
     * the first frame, speed 1 = normal. The game plays a block the motion bank lacks as nothing (the pose holds). */
    void (*set_motion)(void* player, int motion, uint32_t attr, float interp, float start, float speed);
    /* end an action into standing / running (uPlayer::setActionFootwork, how the game's moves end): interp = blend
     * frames, set_motion = 1 also plays the footwork motion */
    void (*set_action_footwork)(void* player, float interp, int set_motion);
    /* the game's shared player code (uPlayer's own vtable, under both bases) in slot `slot`, 0 past its 181 slots or
     * where uPlayer has none: for a class that wants a slot without its base's additions (Dante's styles in 147, his
     * air hike in 142), as the game's characters derived from uPlayer do */
    uintptr_t (*player_slot)(int slot);

    /* ---- version 12: helpers for coded moves (the game's own uPlayer functions; game thread, in that player's update:
     * a class's slot functions) ---- */

    /* a row (14 words, uPlayer::kAtckDefTbl) at the front of the attack table of a class with DMC4_CLASS_OWN_MOVES (or
     * its child), its id let through checkAtck's gate; the class's slot 110 (checkAtckSub) decides what a matched row
     * starts. Returns the row's marker (1, 2, ...), 0 = no own table. From init (dmc4_plugin_init) on. */
    int (*add_move_row)(dmc4_plugin* self, int character, const uint32_t row[14]);
    /* uPlayer::setAction (slot 101): lower-body action n (0-34 the game's shared ones, 35+ the character's) */
    void (*set_action)(void* player, int action);
    /* the lock-on target (uPlayer::getLockOnTarget, slot 170): its unit, NULL = none; pos3 = its lock-on point */
    void* (*lockon_target)(void* player, float* pos3);
    /* uPlayer::getTargetAngle: the yaw from the player toward pos3 (game cm) */
    float (*target_angle)(void* player, const float* pos3);
    /* uPlayer::calcSpeedXZ: the horizontal velocity from the move speed (+0x1E1C) along yaw */
    void (*calc_speed_xz)(void* player, float yaw);
    /* uPlayer::setActionFall: fall from an air move. jump_type 8 = the game's air-move falls, interp = blend frames,
     * speed_y = the starting vertical speed, gravity per frame (1000000 = the player's default) */
    void (*set_action_fall)(void* player, int jump_type, float interp, float speed_y, float gravity);
    /* uPlayer::isLand: standing on the ground */
    int (*is_land)(void* player);
    /* uPlayer::requestSetMotionAttribute: the attribute word of motion controller `body` (0 lower) */
    void (*request_motion_attr)(void* player, int body, int attr);
    /* a row's command check, as the game's checkAtckSub does it (sub_7AC930): returns 1 when the row names a command
     * (kind +0xC, id +0x10) that isn't entered; *reserved in = the row is the buffered one, out = the game's update.
     * Dante's style rows: reject when (row_command(...) || !style pressed) && !reserved. */
    int (*row_command)(void* player, const uint32_t row[14], int* reserved);
    /* the stage collision along a line (game cm; filter 0 = ground and walls, both sides): 1 = hit, hit3 = the point */
    int (*line_cast)(const float* from3, const float* to3, uint32_t filter, float* hit3);

    /* ---- version 13: coded attacks (game thread) ---- */

    /* an attack id of a class with DMC4_CLASS_OWN_MOVES that has no row: `tick` runs every tick while it is the
     * player's attack (the class's attack dispatch, slot 156, as for MoveDef's moves); the class starts it itself with
     * set_action_atck (from a slot function: 110, 147, 153 ...). Re-adding an id replaces its tick. 1 = added, 0 = no
     * own table / the move registry is full. From init on. */
    int (*add_move)(dmc4_plugin* self, int character, uint32_t id, void (*tick)(void* player, uint32_t id));
    /* uPlayer::setActionAtck 0x7AAC80: attack `id` on the whole body (action 12, mAtckId; the game's attack counters,
     * style and the attack message). Its state function is the id's tick (add_move / a MoveDef move). */
    void (*set_action_atck)(void* player, uint32_t id);
    /* a hit of the player's: a sphere fixed at pos3 (game cm) of `radius` cm for `life` ticks, with entry `entry` of the
     * attack file `atk` (path without extension, e.g. "Collision\\pl030Shl"; loaded on first use). Each call is a new
     * hit group, so a target can be hit again by the next call. 1 = spawned, 0 = no such file / entry. */
    int (*attack_sphere)(void* player, const float* pos3, float radius, const char* atk, int entry, float life);
    /* the base's setInertiaMove (Dante 0x7BA210, Nero 0x7E8E60), as the game's air attacks call it after clearing the
     * velocity: the horizontal move speed (+0x1E1C) x 0.2 on the first air attack (count byte +0x1E7D == 1), else x 0.9,
     * set as the velocity along the jump direction (+0x16C0), clamped to the base's air speed limit; move accel 0 */
    void (*set_inertia_move)(void* player);
    /* uPlayer::moveGround (0x7AEA60): the velocity's x / z (+0xEC0 / +0xEC8, persistent) = the move speed (+0x1E1C)
     * along yaw laid on the floor plane under him (a ray down), then move speed += move accel; a speed under 0.001
     * counts as 0 (SE's cutoff). How the game's ground dashes and slides move. */
    void (*move_ground)(void* player, float yaw);
    /* uPlayer::setActionLand (0x7AA6A0): velocity and accel 0, the attack ids cleared, the landing motion (4, or 5 / 9
     * when he was moving), then action 10. How a falling action ends on the ground. */
    void (*set_action_land)(void* player);
    /* the playing motion's speed (body and coat, as MoveDef's <speed>): 1 = normal; it holds until the next motion */
    void (*set_motion_speed)(void* player, float speed);

    /* ---- version 15: motion flags, own-object weapons ---- */

    /* `count` bits from bit `bit` of the playing body motion's event table `page` (0 = the first, 1 = the second) at
     * its current frame (uActor::getNumberFromMotSeq 0x4AAE70; SE's kMotSeqParam {page, bit, count}). 0 = none set */
    uint32_t (*motion_seq)(void* player, int page, int bit, int count);
    /* an own-object character's sword (character file <weapon>): the blade on the player's joint `blade_joint` (-1 = in
     * the sheath, at its root), the sheath on joint `sheath_joint` (-1 = where it is). Joint numbers. 0 = no such models */
    int (*own_weapon)(void* player, int blade_joint, int sheath_joint);
    /* its sword's models (character file <weapon>): 0 = the blade, 1 = the sheath; NULL = none */
    void* (*own_weapon_model)(void* player, int which);

    /* ---- version 17: Devil Trigger forms, clones, the input tick (own-object characters) ---- */

    /* Devil Trigger forms (character file <dt form=>): 0 = the human models, 1 / 2 = the file's. The body, head and coat
     * take the form's models on the same objects, the motions go on from the frame they were at, the head stays the
     * face (the form's parts a face), the hair hides when the form says so, the coat takes its form's joints and
     * chains. 1 = done (or already shown); 0 = not an own object, or no such form. */
    int (*set_form)(void* player, int form);
    int (*form)(void* player);                  /* the form shown, -1 = not an own object */
    int (*has_form)(void* player, int form);
    /* the coat not drawn while set (SE Vergil's wings out) */
    void (*set_coat_hidden)(void* player, int hidden);
    /* every model's colour multiplier (body, head, hair, coat; uDevil4Model::setBaseMapFactor): rgb, 1 1 1 = as
     * authored. Kept until set again (a form change keeps it). */
    void (*set_tint)(void* player, const float* rgb);
    /* A clone: a new unit of the player's own class, playing on its own (it reads its inputs like any player; the input
     * tick below can replace them), kept off the game's main player (camera, HUD, reticle and save stay on player 1),
     * invincible, at pos3 facing yaw (game cm / radians) once its setup ran. players->index_of says -1 for it; the other
     * players functions take it. Own-object players only. NULL = refused. */
    void* (*clone_spawn)(void* player, const float* pos3, float yaw);
    void (*clone_despawn)(void* clone);         /* it goes, with the shells it owns */
    void* (*clone_owner)(void* unit);           /* the player a clone copies; NULL = not a clone */
    int (*clone_alive)(void* clone);            /* still in the game (a room change or its kill removes it) */
    /* fn(player, user) for every player and clone each tick, inside uPlayer::main right after its inputs became its
     * interface (+0x140C buttons on, +0x1410 pressed, +0x1414 released, +0x1418 last tick's on, +0x141C stick level
     * 0-2, +0x1420 stick yaw in the world, +0x1424 / +0x1428 / +0x142C digital stick on / pressed / released) and
     * before they turn into the move angle, the input commands and actions: a callback may record them or replace them. */
    int (*add_input_tick)(dmc4_plugin* self, void (*fn)(void* player, void* user), void* user);
    /* ---- version 18: character actions (dmc4_hook sdk/Bindings; Vibed/Rebinding/README.md) ----
     * The character file's <buttons><action id= label= pad= key= with=/>: a character's own buttons beside the game's,
     * bindable like them (pad = a pad button mask as sSave's mActBtn, key = a Windows key code or one character, with =
     * game actions held too: "lockon", "lockon+style", ...). Worked out every tick before the add_input_tick callbacks
     * run, from the player's own pad and the keyboard (for the player who has it); clones have none. */
    int (*action_index)(void* player, const char* id);   /* in the player's character's list, -1 = none */
    int (*action_on)(void* player, int index);            /* held this tick */
    int (*action_trg)(void* player, int index);           /* pressed this tick */
    /* ---- version 19 ----
     * The enemy the player's lock-on holds now (uPlayer mLockOn.pTarget's unit), and its lock-on point (game cm) into
     * pos3; NULL = none held. Only reads: lockon_target asks the game's getLockOnTarget, which picks a target as it goes
     * (called every tick, the player couldn't switch targets while moving). A clone holds its owner's. */
    void* (*lockon_current)(void* player, float* pos3);
    /* ---- version 20 ---- */
    /* hit points now (uPlayer's uDamage mHitPoint; 1000 = one bar segment), the maximum into *max (may be NULL) */
    float (*hit_points)(void* player, float* max);
    /* the Devil Trigger gauge now (mDevilTrg; 1000 = one orb), the maximum into *max (may be NULL) */
    float (*dt_gauge)(void* player, float* max);
    /* ---- version 22 ---- the player's sounds (uPlayer::cSECtrl: the banks of its character file's sound set) */
    /* a request id from the player's bank (0 core, 1 style / proper, 2 the third), on `owner` (NULL = the player; a shell
     * or any unit): joint >= 0 = following that joint (a joint NUMBER) of the owner, which must then be a MODEL (a
     * player, a weapon / effect model: the sound reads its uModel::getWorldMatrix); -1 = following the owner's position;
     * with pos3 (game cm) it stays at that place instead */
    void (*sound)(void* player, int bank, int id, void* owner, int joint, const float* pos3);
    void (*sound_stop)(void* player, int bank, int id);   /* stops that id of the bank, every owner (-1 = every id) */
    /* the motion sounds' rSndIf selector `work` (0-63): 0 = the DT voice layer, 1 rain, 2 Gilgamesh, 3 Concentration */
    void (*sound_work)(void* player, int work, int value);
    /* the character file's sound set (0) or its sound_dt one (1), as the game switches on DT in / out (cSECtrl::setResource) */
    void (*sound_set)(void* player, int state);
    /* the floor-material landing sound from the weapon attribute table (attr_wp; Dante's Helm Breaker landing, SE
     * requestAttrWpSe(2, floor)): a ray at the player's feet picks the row (uPlayerDante::getMtrlFlg 0x7BEB20) */
    void (*sound_floor_weapon)(void* player);
    /* ---- version 23 ---- */
    /* SE's isEnableColBit for a class with an own object: before a hit slot (LMT event table 1 bit, 0-8) of the
     * player's motion turns on, `filter(player, slot)` is asked; 0 keeps that slot off for this run of its bit (it isn't
     * asked again until the bit goes off and on). Turning off isn't asked. NULL removes the filter. 1 = set. */
    int (*hit_slot_filter)(dmc4_plugin* self, int character, int (*filter)(void* player, int slot));
    /* ---- version 24: the game's uPlayer helpers a coded move needs (dmc4_hook sdk/PlayerCalls) ---- */
    /* SE uPlayer::setAtckRenda: the mash's timers (level 1 = the melee mash, CMD_RENDA_SHORT_LV0): it runs `min_time`
     * frames at least, then while the button is mashed, up to the style rank's maximum (below B / B-A / S and up) */
    void (*renda_set)(void* player, int level, float min_time, float max_low, float max_mid, float max_high);
    /* uPlayer::checkAtckRenda: the timers run down a frame; 1 while the minimum lasts, then while the mash goes on */
    int (*renda_check)(void* player);
    /* uPlayer::requestClearMotionAttribute: clears attribute bits of the playing motion (the lower body's controller;
     * request_motion_attr sets them) */
    void (*clear_motion_attr)(void* player, uint32_t bits);
    /* uPlayer::checkStingerWall: 1 = a wall 45 cm up within 100 cm ahead */
    int (*stinger_wall)(void* player);
    /* the Stinger's ledge jump: off a ledge ahead (checkStingerJump toward the player's facing), action 9 with these
     * speeds (cm a frame; add_y = gravity) from this tick. 1 = he jumped */
    int (*stinger_jump)(void* player, float speed_xz, float speed_y, float add_y);
    /* Dante's Devil Trigger stats on a player of his role (uPlayerDante::reqMajin's writes: the body's DT damage modes,
     * air hikes and wall jumps, the defend status, the work rates x1.1) on (1) or off (0) */
    void (*devil_stats)(void* player, int devil);
    /* the damage the player's attacks deal, x scale (the body collision manager's mDamageValueCorrect; 1 = normal) */
    void (*set_damage_scale)(void* player, float scale);
    /* uPlayer::getLockOnTarget(lock, soft, 0) (slot 170): lock = 1 the lock-on's target (0 = only one already held),
     * soft = 1 also the long-range soft target. This asks the game, which picks a target as it goes (lockon_current
     * only reads): for a move's start, not every tick. The unit, NULL = none; pos3 = its lock-on point (game cm),
     * distance = how far it is from the player (cm); either may be NULL */
    void* (*lockon_pick)(void* player, int lock, int soft, float* pos3, float* distance);
    /* a character's own charge time for one of the game's input commands (0-84, uPlayer::commandTbl; 30 = the melee
     * charge release, Dante's Round Trip): its players' charge steps take `frames` to fill, other characters keep the
     * game's; 0 = the game's again. 1 = set (0: not a character, or the command has no charge step) */
    int (*set_command_hold)(dmc4_plugin* self, int character, int command, int frames);
    /* ---- version 26: perfect dodges, slow time ---- */
    /* a perfect dodge (dmc4_hook sdk/PerfectDodge): an enemy attack reached the dodge sensor a player's evasive move
     * left (uPlCmnShl000: 50 cm, 120 cm above where a jump / roll / side step / dash began), within its first 10 frames
     * (the sensor lives 20: the game's own dodge bonus keeps those). fn(player,
     * attacker, user) once per sensor, from the collision pass: attacker = the attack's actor (an enemy, or its shell).
     * The game pays its own DT and style for it. Returns an id > 0, 0 on failure */
    int (*on_perfect_dodge)(dmc4_plugin* self, void (*fn)(void* player, void* attacker, void* user), void* user);
    /* that sensor for the player now, as a jump or roll makes at its start (a coded evasive move: SE Vergil's tricks
     * make one from an LMT event). It goes when the player's action or attack changes. 1 = made */
    int (*dodge_sensor)(void* player);
    /* slow time (dmc4_hook sdk/SlowTime, a witch time; a perfect dodge is the usual reason, but any will do): a short
     * slow of everything, the player included, then the enemies and the stage stay slow while the player runs at full
     * speed, his own shells slowed, with after-images. Each phase has a hook setting (the Plugins panel). 1 = started,
     * 0 = both phases off, or more than one player in (co-op, PvP, netplay) */
    int (*slow_time)(void* player);
    /* ---- version 27: player 1's pick, rollback ----
     * (character numbers follow plugin load order: between machines or runs, name characters by character_name) */
    /* player 1's pick (dmc4_hook sdk/CharacterSelect: the game's character prompt, the Plugins panel, netplay's
     * session), a character's name; "" = the game's own choice (Nero / Dante). Plugins don't set it */
    const char* (*player1_pick)(void);
    /* plugin state that must go back with the game's frames under rollback netplay (dmc4_hook sdk/Rollback): `bytes`
     * at `data`, copied at every save, put back at every load. Plain data; state kept in a player's class fields
     * already rolls back (it's in the player object). > 0 = registered */
    int (*rollback_range)(dmc4_plugin* self, const char* name, void* data, uint32_t bytes);
    /* ---- version 28: the follow camera ---- */
    /* more for a player's follow camera to keep in view (dmc4_hook sdk/CameraFocus: a clone, a partner): fn(player,
     * points, max, user) writes up to `max` points of 4 floats (x, y, z in game cm at the body's middle, weight > 0 =
     * framed) and returns how many. While there are any, the camera backs off (its target and direction unchanged)
     * until all of them are in view; add the lock-on target to frame it. It runs inside the camera's update,
     * a simulated step: read game state only. > 0 = added */
    int (*camera_focus)(dmc4_plugin* self, int (*fn)(void* player, float* points, int max, void* user), void* user);
    /* ---- version 29: surfaces ---- */
    /* line_cast with the surface: normal3 (unit, game axes, the side the triangle faces) and surface_attr (the
     * triangle's surface attribute word, .sbc +0x14: bit 0 = the wall jump refuses it, 0x10 force wall, 0x20 force
     * floor); either may be NULL. filter as line_cast's (0 = ground and walls; 0x20000 = what the wall jump casts in),
     * both sides (a hit from behind has a normal facing away from `from3`). 1 = hit */
    int (*line_cast_surface)(const float* from3, const float* to3, uint32_t filter, float* hit3, float* normal3,
                             uint32_t* surface_attr);
    /* a motion set of a character's (dmc4_hook sdk/MotionRegistry): its body LMT and, optionally, its coat's (block j
     * plays with block j; NULL = the coat keeps its pose), game paths without .lmt, placed in the free motion banks of
     * the character's base (a registered character's name). Moves of a plugin's own code play them by motion_set_word.
     * From init on. > 0 = a handle (the same files again: the same handle) */
    int (*motion_set_add)(dmc4_plugin* self, const char* character, const char* body_lmt, const char* coat_lmt);
    /* the motion word (bank << 8 | index, for set_motion) of the set's `block` on `player`; installs the set on the
     * player's models when needed, so call it from the player's tick. -1 while it isn't on them yet (the registry
     * builds in the background: a frame or so after the first ask) or past the file's blocks */
    int (*motion_set_word)(int set, void* player, int block);
    /* one afterimage of the player now (dmc4_hook AfterImage: a glowing copy of his pose that holds, then fades; its
     * look is the user's AfterImage settings, whether its trail option is on or not). Call from the player's tick.
     * 1 = made */
    int (*afterimage)(void* player);
    /* ---- version 30 ---- */
    /* the character may lock onto Grim Grips and wake the grips on pads, as Nero does (SE's isSnatchPlayer: Nero,
     * Vergil, Lady; dmc4_hook sdk/GripLockOn). snatch_action: its action that counts as snatching a grip, as Nero's
     * snatch does (SE getSnatchActId; a pad's grip then runs its scripted jump), -1 = none. Reaching a grip is the
     * character's own move. From init on. 1 = allowed */
    int (*allow_grips)(dmc4_plugin* self, int character, int snatch_action);
    /* ---- version 31 ---- */
    /* the player pushes no one (and no one pushes him) for the next `frames` frames: actor-actor pushes skip him
     * (dmc4_hook sdk/NoPush), for moves that pass through enemies. Call every tick of the move (it runs out on its own);
     * 0 = off now */
    void (*no_push)(void* player, int frames);
    /* ---- version 33 ---- */
    /* 1 = the player's current attack has hit something (the base's hitMessage flag, cleared at each new action:
     * Dante +0x14D95, Nero +0xCD81, an own object the hook's own; MoveDef's <next hit>), 0 = not (or no player) */
    int (*attack_hit)(void* player);
    /* ---- version 34 ---- */
    /* one afterimage of the player now in a colour of its own, whatever the user's AfterImage settings: a copy with
     * glowing edges in rgb3 (0-1), at strength alpha (0-1) before it fades (the glow's reach / power and the hold / fade
     * times are the settings'). Call from the player's tick. 1 = made */
    int (*afterimage_tinted)(void* player, const float* rgb3, float alpha);
    /* ---- version 35 ---- */
    /* a model's joint (a joint NUMBER) in the world now: its uModel joint matrix (mWmat, the game's row-vector layout:
     * rows 0-2 the joint's x / y / z axes, scaled, row 3 its position in game cm) copied into out16. Any uModel (a
     * player, an enemy, an attached model); the matrix is the last one the model's update built (this frame's once
     * the model has moved, else the last frame's). 1 = copied, 0 = no such joint (out16 untouched) */
    int (*joint_world)(void* model, int joint, float* out16);
    /* ---- version 36 ---- */
    /* the player's invulnerability (uPlayer::mIsInvincible +0x150B: uPlayer::damageMessage ignores hits while it's set;
     * grabs check it too). on = 1 sets, 0 clears; the game's own code also writes it (spawns, catapults), so a move sets
     * it for its window and clears it at the window's end */
    void (*set_invincible)(void* player, int on);
    /* ---- version 37 ---- */
    /* the player's whole body turned about a world axis (axis3, game axes, any length > 0) by `degrees` (right-handed),
     * pivoting at the hips (dmc4_hook sdk/SpineAim: joint 0 after the pose, before the world matrices), drawn for the
     * next `frames` game frames: renew it every tick of the move (a hit's stop included, as frames count game frames).
     * degrees 0 or frames 0 ends it now. NG3's warp slashes lean Ryu along their dash. 1 = set */
    int (*body_tilt)(void* player, const float* axis3, float degrees, int frames);
    /* ---- version 38 ---- */
    /* the main view's follow camera holds still for the next `frames` frames while `player` is the game's player
     * (dmc4_hook sdk/CameraFocus): its target and place stay what they were the update before the hold began, then it
     * eases back to him. Renew it every tick of the move (NG3's warp slashes: its camera doesn't track Ryu through
     * them). follow (0-1): how much of the game's own camera move it keeps each update (0 = still, 0.5 = it trails him
     * by half the gap: the rising warps, where he climbs). 0 frames = off now. 1 = set */
    int (*camera_hold)(void* player, int frames, float follow);
    /* ---- version 40 ---- */
    /* a screen shake on the main view's camera as the game's presets make one (uDevilCamera::vibReq_2: kind 3, the x
     * axis, no position, so the camera's distance doesn't weaken it), `strength` strong for `frames` frames. The game's
     * presets are 150-425 strong over 5-32 frames; NeroGunslinger's light shot shake is 60 over 5. `player` = the player
     * whose move it is (for split views later; the main camera now). A camera takes at most 8 shakes at once (the game's
     * cap), so one past that is dropped. 1 = requested */
    int (*camera_shake)(void* player, int strength, int frames);
    /* the player's pad rumbles with one of the game's rumble kinds (uPlayer::setPadVibration: `kind` indexes his
     * chartbl\pl_vibration table, mPadVibParam; Nero's Blue Rose shot 0x11, its charge shots 4 / 6 / 8 by level) */
    void (*pad_vibration)(void* player, int kind);
    /* ---- version 44 ---- */
    /* the upper body pitched toward an aim (dmc4_hook sdk/SpineAim, after the pose): `degrees` up (+) or down about the
     * horizontal axis across dir3 (the aim's direction in game axes; only its horizontal part counts), a share on the
     * spine (joints 1 / 2, at most 12 / 18 deg) and the rest on both clavicles (5 / 9), so the arms swing with the aim
     * as NG3's bow does. Slews at 10 deg a frame; lasts the next `frames` game frames: renew it every tick of the aim.
     * frames 0 ends it (it eases back). 1 = set */
    int (*aim_pitch)(void* player, const float* dir3, float degrees, int frames);
    /* dmc4_hook's third-person aim (mods/ThirdPersonAim) for a move: call it every tick the move wants it; the player's
     * camera becomes the shoulder camera, turned by his right stick (and the mouse for the keyboard's player), with the
     * crosshair, whether the mod is switched on or not. Only the camera: none of the mod's gun features (gun pose, fire
     * button, charge, virtual lock-on, facing hold, spine twist): the move turns him. Returns 1 with the crosshair's
     * point (the ray's hit, game cm, else its far end) in point3 once his camera aims, 0 meanwhile / without it. Not
     * renewed for 100 ms, it lets go (the camera glides back) */
    int (*aim_view)(void* player, float* point3);
    /* ---- version 46 ---- */
    /* a sound from a sound-request file (.srq = rSoundRequest; its game path without extension) loaded by path, its
     * packages with it, then kept for the session (16 files at most): request `id`, from `owner` (a unit: following its
     * position, or at pos3 in game cm when pos3 isn't NULL). For a sound whose character isn't loaded (a small bank of
     * the plugin's own). 1 = requested, 0 = no such file / no owner */
    int (*sound_file)(const char* request_path, int id, void* owner, const float* pos3);
    /* ---- version 47 ---- */
    /* the hit coming at a player, for a class's slot 83 (procBeforeDamageCalc: uPlayer::damageMessage 0x7AD950 calls
     * it as (player, attacker_group, own_group) before any damage, past the invincibility checks; answering 1 skips the
     * whole hit: damage, the DT gain from it, the hit reaction, blood, the style rank drop; 0 lets it through, so
     * call the base's slot 83 then: Dante's holds Royalguard Release). attacker_group is that slot's first argument (a
     * cCollisionGroup); fills `out` with its attack entry (the attacker's .atk kAttackStatus as the group carries it),
     * the attacker (the group's collision manager's report actor: an enemy, a shell, another player; its position is
     * uCoord's) and, in knock_direction, the unit direction from the attacker to the player across the floor (y 0;
     * 0 0 0 when they share a spot). kind and serial are 0. Enemy grabs don't come this way (their own grab messages),
     * nor do the attacks checkPressureDamage takes. 1 = filled, 0 = no group */
    int (*incoming_hit)(void* player, void* attacker_group, struct dmc4_enemy_hit* out);
    /* ---- version 48 ---- */
    /* slow time's freeze alone (slow_time's first phase: everything, the player included, slowed for a moment, with its
     * grade), without the world phase after it: for a character whose dodge shouldn't give a witch time (Ryu's just
     * dodge, the user 2026-12-21). Follows the freeze's own setting ("Slow time: everything"). 1 = started, 0 = that
     * setting off, or more than one player in */
    int (*slow_freeze)(void* player);
    /* ---- version 49 ---- */
    /* any unit's hit points and maximum (into *max, may be NULL): a player's (hit_points), or an enemy's on the enemy
     * line (its uDamage at the kind's own offset, EnemyTracker's table: mHitPoint +0x18, mMaxHitPoint +0x1C). -1 = not
     * known (another unit, an enemy kind without an entry): for a HUD showing the lock-on target's life (Ryu's) */
    float (*unit_hit_points)(void* unit, float* max);
    /* ---- version 51 ---- */
    /* the player's defend entry in use (uPlayer +0x166C) = entry `index` of his own .dfd (rDefendStatusData; Dante's:
     * 0 d-normal, 1 no-deffend, 2 d-majin = DT): kDefendStatus mResist[3] scale the damage he takes by the attack's
     * kind (uDamage::calc 0x51BE10), mMaxInterrupt[5] / mMaxBlown[5] are the attack levels he flinches / is knocked
     * from (-1 = never). Kept until the game sets it again: DT on / off (reqDante / reqMajin: 0 / 2), a room change
     * (setAreaTransfer), setup (0). For armor states (Ryu's Flame Phoenix). 1 = set, 0 = no such entry / not a player */
    int (*defend_entry)(void* player, int index);
    /* ---- version 53 ---- */
    /* aim_view without the crosshair drawn (the shoulder camera, its right-stick turn and the crosshair's point in point3
     * as aim_view): for aims that mark their targets themselves */
    int (*aim_view_plain)(void* player, float* point3);
    /* ---- version 54 ---- */
    /* afterimage_tinted whose glow changes over the copy's life (hold + fade): shape4 = {reach at the start, reach at the
     * end, brightness at the start, brightness at the end}, eased out from the first to the second (reach 0.02-1: how
     * far the glow reaches in from the outline, 1 fills the copy; brightness 0-4, the AfterImage setting's 1 = normal).
     * Call from the player's tick. 1 = made */
    int (*afterimage_shaped)(void* player, const float* rgb3, float alpha, const float* shape4);
    /* ---- version 55 ---- */
    /* who is behind an attack: `attacker` as incoming_hit fills it. An enemy or a player = itself; a shell (a projectile,
     * or a manager, whose own position means nothing) = the actor that made it, through other shells if need be; a shell
     * that keeps no owner = the enemy of its own kind nearest `near_pos3` (NULL = nearest the shell). NULL = nobody
     * known: a trap, the stage, a shooter already gone */
    void* (*attack_owner)(void* attacker, const float* near_pos3);
    /* ---- version 56 ---- */
    /* a coded move of a character allow_grips let use Grim Grips catches one (a uStageSetSnatch, from lockon_target /
     * lockon_pick), as Nero's arm does: the grip's flash and sound, and one with a pad starts its scripted jump (its
     * camera, no stage or object hits until its landing area, invincible until he stands again). Call it as the flight to
     * the grip starts, from the player's tick; the plugin flies him there. He counts as snatching until his action or
     * attack id changes, or grip_snatch(player, NULL). 1 = caught */
    int (*grip_snatch)(void* player, void* grip);
    /* ---- version 61 ---- */
    /* a taunt that is a move of the class's own counts as the game's (its action 0x17, uPlayer::setProvoke). `part`:
     * DMC4_TAUNT_START as it starts (the Provoke mod provokes the enemies by its own settings); DMC4_TAUNT_TICK every
     * tick while it plays (the style meter's trickle); 1-8 once, when it is complete: the game's bonus of that size
     * (style 100, 150, 200, 250, 300, 400, 500, 200; Devil Trigger 1000, but 750 for size 2 and 450 for 3). As the
     * game's, only a taunt with an enemy near that isn't a repeat within 10 seconds pays. Returns 1 = it counts for style */
    int (*taunt)(void* player, int part);
    /* ---- version 63 ---- */
    /* foot IK of dmc4_hook's own for a class, in place of the game's (which reaches only 14 cm under an ankle and leaves
     * the lower foot of a wide stance in the air on stairs): the hips lower when a foot can't reach, feet tilt with the
     * floor, steps are eased. `sole` = cm of the ankle joint over the sole as he stands (Ryu 10.4, Nero 11.2, Dante
     * 13.1). The motion's foot bits (event table 1, 24 right / 25 left) say when a foot is planted, and still bring the
     * footsteps. 0 = the game's foot IK. 1 = set */
    int (*foot_ik)(dmc4_plugin* self, int character, float sole);
    /* ---- version 64 ---- */
    /* takes `points` off an enemy's hit points without a hit (no reaction, no hit stop, no style), down to `least` at
     * most: it doesn't kill (least > 0). Nothing is taken while the hook's infinite health is on for enemies. Returns the
     * hit points left, -1 = not known (unit_hit_points) or a player */
    float (*enemy_drain)(void* enemy, float points, float least);
    /* ---- version 71: several players ----
     * `unit` is another player this one can hurt now: co-op's PvP is on and he is up. Enemies are on the enemy line (15);
     * code that walks that line for targets asks this about the other players too (get(0) .. get(count() - 1)). 0 = no */
    int (*is_opponent)(void* player, void* unit);
    /* render->camera for the view of this player (a clone: its owner's): in a split screen each has his own. 0 = he has
     * none now */
    int (*view_camera)(void* player, float view[16], float proj[16]);
    /* ---- version 72: holding another player (co-op's PvP) ----
     * a coded grab on an opponent (is_opponent), as enemy_hold is for enemies. Call it every tick from the holder's side:
     * he stands at pos3 (his feet, game cm) turned to `yaw` (body_tilt turns him further), can't act, takes damage without
     * flinching, isn't pushed or stopped by the stage. It starts only when a hit of the holder's got through to him within
     * the last `within` ticks (one he dodged or guarded doesn't count), and not while he is invincible, held by someone, or
     * for 2 s after his last grab. Not called for 4 ticks: he drops. 1 = held now, 0 = refused */
    int (*hold_opponent)(void* victim, void* holder, int within, const float* pos3, float yaw);
    /* the motion he plays while held (a motion word for him: motion_set_word); the pose he had until the first */
    void (*held_motion)(void* victim, int motion, float interp, float start, float speed);
    /* ends the hold: thrown = 1 he flies along `yaw`, lands and gets up (12 frames of super armor first, so the throw's own
     * hits only hurt); 0 = back on his feet, or falling when he's in the air */
    void (*hold_release)(void* victim, int thrown, float yaw);
    /* ---- version 73: a held camera's middle ---- */
    /* after camera_hold for `player`, each time it is renewed: the held camera glides (its direction and distance kept)
     * until point3 (game cm) is in the middle of the view, closing `share` (0-1) of the gap each camera update, about two
     * a frame. 1 = taken, 0 = his camera isn't held */
    int (*camera_hold_centre)(void* player, const float* point3, float share);
} dmc4_players_api;

#define DMC4_TAUNT_START 0
#define DMC4_TAUNT_TICK (-1)

/* ---- rooms (api->rooms, version 4): new room classes, derived from the game's ----
 *
 * The game finds a room by class name: a room number n makes it create class "aRoom<n>" (three digits at least), and
 * the room loads rom\room\st<n>.arc (optional for these rooms: loose files work) and its files scr\st<stage>\... A
 * plugin registers classes while it starts (in dmc4_plugin_init; the hook makes them right before the game records its
 * area classes, and they can't be removed afterwards). A class derives from a vanilla room ("aRoom200": its files,
 * scripts and behaviour) or the bare "aRoom", or from a class registered before it, and may add:
 *   - callbacks around the room's own steps (each gets a dmc4_room_call; call api->rooms->base(call) to run the step it
 *     replaces: init must, final should);
 *   - event scripts as text (doors, enemy waves, fades: the format is in dmc4_hook's src/sdk/EventScript.hpp,
 *     Vibed/RE/event_script.md), and the file names they use by index. LEAVE_STAGE (version 67) in one ends the visit:
 *     a fade, then the Mission Menu with the stage screen open (menus->stage) on the stage he was in;
 *   - its own memory in every instance (fields_size bytes, zeroed).
 * Room numbers 900-999 are free (no vanilla class); a vanilla room's number is refused. Enter a room with enter().
 * A plugin that is stopped (a crash) leaves its rooms running as their base class. Plan: Vibed/Rooms/README.md. */
typedef struct dmc4_room_call {
    void* room;      /* the room (an aRoom, sdk/sArea.hpp) */
    void* fields;    /* this class's fields_size bytes in it */
    void* user;      /* dmc4_room_class.user */
    void* internal;  /* the hook's: pass the call to base() */
} dmc4_room_call;

typedef struct dmc4_room_class {
    uint32_t size;              /* sizeof(dmc4_room_class) where the plugin was built */
    int room;                   /* the room number (900-999) */
    const char* base;           /* the base class: "aRoom200", "aRoom", or a room class registered before; NULL = "aRoom" */
    int stage;                  /* the files' stage number, -1 = the base's */
    uint32_t fields_size;       /* bytes of the plugin's own per-room memory */
    void* user;                 /* passed back in dmc4_room_call.user */
    void (*create)(const dmc4_room_call* call);   /* after construction */
    void (*destroy)(const dmc4_room_call* call);  /* before the base destructor */
    int (*load)(const dmc4_room_call* call);      /* each frame while loading: nonzero = loaded (return base(call)) */
    void (*init)(const dmc4_room_call* call);     /* once loaded: call base(call) (builds the room), then add units */
    void (*move)(const dmc4_room_call* call);     /* every frame */
    void (*final)(const dmc4_room_call* call);    /* leaving: call base(call) (saves the player, frees the room's units) */
    const char* script;         /* event script text run once while the room loads; NULL = the base's */
    const char* after_script;   /* event script text run every frame (restarted at its end); NULL = the base's */
    const char* const* names;   /* the scripts' files by index (.pla, .sbc, scheduler names...); NULL = the base's */
    int name_count;
} dmc4_room_class;

typedef struct dmc4_rooms_api {
    uint32_t size;   /* sizeof(dmc4_rooms_api) in the hook: functions are only appended */

    /* ---- version 4 ---- */

    /* adds a room class; only in dmc4_plugin_init. 1 = added, 0 = refused (the reason goes to the plugin's log: a taken
     * room number, a bad script with its line, no such base class...). Strings and the names array are copied. */
    int (*register_class)(dmc4_plugin* self, const dmc4_room_class* desc);
    /* runs the step a callback replaces (the base class's); its result (load: nonzero = loaded) */
    int (*base)(const dmc4_room_call* call);
    void* (*current)(void);                   /* the room now (any class), NULL = none */
    int (*room_number)(void* room);           /* aRoom +0x28, -1 for NULL */
    int (*stage_number)(void* room);          /* aRoom +0x2C, -1 for NULL */
    void* (*fields)(void* room);              /* the fields of a registered class's room, NULL for other rooms */
    /* starts going to room n (a vanilla room or a registered one); 1 = started. In a room: AreaJump's jump (it waits
     * while the pause menu is open). In the Mission Menu: the menu's mission on its difficulty, starting in room n
     * (no mission-start screen). 0 elsewhere (title, loading, other screens) or for a room that doesn't exist. */
    int (*enter)(int room);
    /* checks event script text without registering anything: 1 = fine; else 0 and the error (with the line) in error */
    int (*check_script)(const char* text, char* error, uint32_t error_size);
} dmc4_rooms_api;

/* ---- rendering (api->render, version 9): the D3D9 device and points in the frame to draw at ----
 *
 * Render callbacks run on the thread that draws (not the game thread: don't touch game state there) and get the
 * IDirect3DDevice9* as `device`. They must leave the device as they found it (render targets, shaders, states,
 * textures, constants: a state block is the easy way). Resources in D3DPOOL_DEFAULT must be released in on_reset and
 * made again afterwards (lazily, in the next callback). The game may run on DXVK (Vulkan) instead of Microsoft's D3D9:
 * QueryInterface the device for DXVK's ID3D9VkInteropDevice to find out.
 *   - on_device: once, at the first frame drawn after it is added (the device exists by then).
 *   - on_reset: before the device resets (window mode / size changes).
 *   - on_opaque: the main scene's opaque passes are done, nothing transparent or 2D drawn yet; the scene's render target
 *     and depth surface are bound (dmc4_hook's own passes such as grass and ambient occlusion run here too).
 *   - on_present: the frame is complete, before dmc4_hook's menu and Present. */
typedef void (*dmc4_render_callback)(void* user, void* device);

/* a mark on the drawn floor or a wall (version 69; render->decal_add): blood, a scorch, a bullet hole. The hook draws it onto the
 * finished solid scene (its surface multiplied by the colour where the picture's alpha is whole), so it keeps the scene's
 * light and shadow and follows whatever is drawn there, steps included; characters stay clean. Game cm, frames at 60 */
typedef struct dmc4_decal {
    uint32_t size;             /* sizeof(dmc4_decal) */
    const char* texture;       /* a .tex by its game path, no extension; its alpha is the shape */
    float uv[4];               /* the part of it: u0 v0 u1 v1 */
    float pos[3], normal[3];   /* where, and out of the surface */
    float along[3];            /* the picture's top points this way (made square to the normal) */
    float half[2];             /* half its width and height */
    float depth;               /* how far it reaches before and behind the surface (25) */
    float colour[3];           /* the surface is multiplied by this (0 to 2) */
    float opacity;
    float grow, start_size;    /* frames it spreads over, from this share of its size (0 = whole at once) */
    float life, fade;          /* frames it stays, the last `fade` of them fading out */
    /* NULL = on the stage. A model (an enemy, a player): the mark lies on it alone and follows the joint of that number, with
     * pos / normal / along given in the world as it stands now. 14 a model at most; they go with it */
    void* model;
    int joint;
} dmc4_decal;

typedef struct dmc4_render_api {
    /* the IDirect3DDevice9*, NULL before the window exists */
    void* (*device)(void);
    /* render callbacks (above); each returns an id > 0, 0 on failure */
    int (*on_device)(dmc4_plugin* self, dmc4_render_callback fn, void* user);
    int (*on_reset)(dmc4_plugin* self, dmc4_render_callback fn, void* user);
    int (*on_opaque)(dmc4_plugin* self, dmc4_render_callback fn, void* user);
    int (*on_present)(dmc4_plugin* self, dmc4_render_callback fn, void* user);
    void (*remove)(dmc4_plugin* self, int id);
    /* the frame's depth texture (an IDirect3DTexture9*, A8R8G8B8: depth z = r x 0.00389099144 + g x 1.51991853e-5 +
     * a x 0.99609381 of the bytes / 255; b = the drawing model's object ID), NULL when there's none. Valid in on_opaque
     * and on_present. */
    void* (*depth_texture)(void);
    /* the view-projection the main scene was drawn with this frame (the game's gXfViewProj as uploaded: 16 floats,
     * clip = (dot(p, row0), dot(p, row1), dot(p, row2), dot(p, row3)) for p = (x, y, z, 1) in game cm). 1 = filled,
     * 0 = not known yet this frame. Use it from on_opaque or on_present: the game's camera (below) is already the
     * next frame's by then. */
    int (*view_proj)(float out[16]);
    /* the main view's camera as sCamera holds it (view and projection, D3D row-vector matrices, 16 floats each; the
     * next frame's while the drawing thread draws this one). 1 = filled. */
    int (*camera)(float view[16], float proj[16]);
    /* ---- version 69 ---- */
    /* leaves a mark (above). Game thread. > 0 = its number, 0 = no such texture. 160 at most, the oldest go first, and
     * all go with the room */
    int (*decal_add)(dmc4_plugin* self, const dmc4_decal* decal);
} dmc4_render_api;

/* ---- the hook's mods (api->mods, version 5): read their settings, hold one for a while ----
 *
 * Mods are named as in the debug server's mods list (their class names: "InfDT", "HealthSettings", ...) and a setting
 * by its dmc4_hook.cfg key ("infinite_dt", "one_hit_kill"); values are text as in the cfg ("true", "1.5"). A held
 * setting is applied at once (as when the config loads) and stays until the plugin releases it or stops; the user's
 * own value is kept: it's what the config saves, and it comes back on release. Game thread (hold / release apply the
 * mod's settings). */
typedef struct dmc4_mods_api {
    uint32_t size;   /* sizeof(dmc4_mods_api) in the hook: functions are only appended */

    /* ---- version 5 ---- */

    /* the setting's current value, NULL = no such mod / key; the string stays valid until the plugin's next get */
    const char* (*get)(dmc4_plugin* self, const char* mod, const char* key);
    /* holds the setting at alue: 1 = applied, 0 = no such mod / key (logged) */
    int (*hold)(dmc4_plugin* self, const char* mod, const char* key, const char* value);
    /* gives one setting back (the user's value comes back), or every one the plugin holds */
    void (*release)(dmc4_plugin* self, const char* mod, const char* key);
    void (*release_all)(dmc4_plugin* self);
} dmc4_mods_api;

/* ---- menus (api->menus, version 5): a row of the plugin's in the pause menu, opening a list menu ----
 *
 * The pause menu has five rows (Items, Skill List, Map, System, Return) and no room for more, so the plugin's row takes
 * the Map row's place, in one room or everywhere. Choosing it opens a list menu in the game's look (rows of
 * "label  < value >" over a dim backdrop, the game's cursor and sounds): up / down picks a row, left / right calls
 * change(-1 / +1) on a row with a value, A calls decide, B closes it (back to the pause menu). The callbacks run on the
 * game thread, while the game is paused. One pause row at a time (the last plugin to set one). */
typedef struct dmc4_list_menu {
    const char* title;
    void* user;                                                                    /* passed to every callback */
    int (*row_count)(void* user);
    /* row's text into label / value (both zero-terminated, at most size - 1 bytes); an empty value = an action row */
    void (*row_text)(void* user, int row, char* label, uint32_t label_size, char* value, uint32_t value_size);
    void (*change)(void* user, int row, int step);                                /* left / right: -1 / +1 */
    void (*decide)(void* user, int row);                                           /* A */
    /* pages (each NULL = none): the menu shows one page; the plugin switches it (from decide), and the cursor is kept
     * per page. Images are frames of the pause sheet + 1 (0 = text), drawn with the pause menu's own sprites: up to 5
     * labels and 8 values a page; a page with images uses the pause menu's row spacing (5 rows fit). */
    int (*page)(void* user);
    int (*title_image)(void* user);                                                /* the page's title frame + 1 */
    void (*row_images)(void* user, int row, int* label_image, int* value_image);
    int (*back)(void* user);                                                       /* B: nonzero = handled */
} dmc4_list_menu;

typedef struct dmc4_pause_row {
    uint32_t size;              /* sizeof(dmc4_pause_row) where the plugin was built */
    int room;                   /* only in this room (a room number, e.g. one of the plugin's 900-999); -1 = everywhere */
    const char* label;          /* drawn in place of "Map" */
    const char* description;    /* the pause menu's help line while the row is selected */
    dmc4_list_menu menu;        /* opened when the row is chosen */
    /* Images instead of text, as frames of the pause menu's sheet (id\pause\main01.anm) + 1; 0 = text. The sheet holds
     * the cut practice mode's labels (28 PRACTICE END, 19 PLAYER SETTING, 20 ENEMY SETTING, 21 PRACTICE OPTION, 40
     * NORMAL, 38 INFINITY, 39 NO DAMAGE, 30 D.T. GAUGE, 36 ON, 37 OFF ...): Vibed\RE\pause_menu.md. */
    int label_image;            /* the row's label, in the Map label's place */
    int label_image_width;      /* narrows that frame (pixels, 0 = as it is): edits the frame for every user of the sheet */
    int title_image;            /* in place of the PAUSE MENU title while the list is up */
    /* version 8 (an older hook ignores it): the list's text rows in a label font, the pause menu labels' slanted metal
     * lettering (upper case = capitals, lower case = small caps): a resource path whose .msg + .tex are loose files
     * under nativePC (e.g. "practice\\label_font"; the practice mode's tools\font\make_game_font.py makes them). Text
     * rows then take the image rows' spacing. NULL = the menus' own text font, as is the font if the files aren't there. */
    const char* font;
} dmc4_pause_row;

/* A row of the plugin's in the Mission Menu, in My History's place (its row tables hold 15 rows: one is taken over, not
 * added). Choosing it calls decide on the game thread; the menu then goes on selecting (decide can start a mission into
 * one of the plugin's rooms with api->rooms->enter). */
typedef struct dmc4_mission_row {
    uint32_t size;              /* sizeof(dmc4_mission_row) where the plugin was built */
    const char* label;          /* drawn in place of "My History" */
    const char* description;    /* the menu's description box while the row is selected */
    void* user;
    void (*decide)(void* user);
    /* the label as frames of the Mission Menu's sheet (id\pc\mm_mm01.anm) + 1, 0 = text: 38 PRACTICE (the cut practice
     * row's own label, white) and 25 (silver), for the label sprite and the selected one */
    int label_image;
    int label_image_selected;
} dmc4_mission_row;

/* ---- the stage screen (version 66) ----
 *
 * Bloody Palace in the Mission Menu opens a screen of stage pictures: Bloody Palace itself, then every stage mods add.
 * Choosing one asks for the difficulty and the character and starts the game in its room. Two ways to add a stage:
 *   a manifest, no code: nativePC\\stage_select\\<any name>.xml
 *       <stages><stage room="960" name="Snow Base" picture="stage_select\\snow_base"/></stages>
 *   from a plugin, menus->stage (e.g. for a stage only offered under some condition).
 * The room is a stock one or a class a plugin registered (api->rooms->register_class); a stage whose room doesn't exist
 * isn't shown, and a room is listed once (the manifests first). */
typedef struct dmc4_stage {
    uint32_t size;              /* sizeof(dmc4_stage) where the plugin was built */
    int room;
    const char* name;           /* under the picture, in the menus' lettering (A-Z a-z 0-9 : ; . , ? % / ( ) ' -) */
    const char* picture;        /* a texture's game path without .tex, 16:9 (e.g. 960 x 540); NULL = a plain tile */
} dmc4_stage;

typedef struct dmc4_menus_api {
    uint32_t size;   /* sizeof(dmc4_menus_api) in the hook: functions are only appended */

    /* ---- version 5 ---- */

    /* sets the plugin's pause row (strings are copied; the callbacks and user must stay valid); 1 = set */
    int (*pause_row)(dmc4_plugin* self, const dmc4_pause_row* row);
    void (*clear_pause_row)(dmc4_plugin* self);
    int (*menu_open)(void);     /* a list menu is open now */
    /* sets / clears the plugin's Mission Menu row (strings copied; decide and user must stay valid); 1 = set */
    int (*mission_row)(dmc4_plugin* self, const dmc4_mission_row* row);
    void (*clear_mission_row)(dmc4_plugin* self);

    /* ---- version 66 ---- */

    /* adds a stage to the stage screen (strings copied; the same room again replaces it), until the plugin stops or
     * clears it (room -1 = all of the plugin's); 1 = added */
    int (*stage)(dmc4_plugin* self, const dmc4_stage* stage);
    void (*clear_stage)(dmc4_plugin* self, int room);
} dmc4_menus_api;

/* ---- stage units from other rooms (api->units, version 6): props, gimmicks, breakables in any room ----
 *
 * The hook knows every unit the stock rooms' .pla / .sdl place (dmc4_hook's UnitPacks manifest: st001, st008, st105,
 * st200, st209, st300, st305, st307, st400, st401, st405, st406, st705), with the files each needs. load reads those
 * files from the game's own arcs into the file cache (only the rows the unit needs, not the room's arc); spawn then
 * makes the unit the way its room does (a one-unit .pla given to the game's uPlacement), with every value the room
 * gives it, at a position of the plugin's. A unit is found by its room ("st008") and its class or its name in the
 * room's files ("uStageSetSnatch", "StageSetBreak"), nth = which of the matches (0 = the first, in file order).
 * Units whose files are all in the always-loaded arcs need no load. Everything runs on the game thread; loads and
 * spawned units are the plugin's until it releases / despawns them or stops. The room's own exit takes spawned units
 * with it (the loaded files stay until released). */
typedef struct dmc4_units_api {
    uint32_t size;   /* sizeof(dmc4_units_api) in the hook: functions are only appended */

    /* ---- version 6 ---- */

    /* the unit's id (>= 0), -1 = no such unit */
    int (*find)(const char* room, const char* class_or_name, int nth);
    const char* (*name)(int unit);          /* its name in its room's files, NULL = no such unit */
    const char* (*class_name)(int unit);    /* "uStageSetSnatch" */
    uint32_t (*file_bytes)(int unit);       /* bytes of its files outside the always-loaded arcs (0 = needs no load) */
    /* its files into the cache: 1 = loaded (or nothing to load), 0 = failed (logged). Synchronous (reads the arcs) */
    int (*load)(dmc4_plugin* self, int unit);
    void (*release)(dmc4_plugin* self, int unit);
    /* makes it: pos (cm, game axes, NULL = where its room puts it) and yaw (radians about the up axis: replaces the y of
     * its mAngle, for classes that have one). Returns a spawn id > 0, 0 = failed (logged: files not loaded, ...).
     * The units appear a frame or two later (the uPlacement makes them on its first move). */
    int (*spawn)(dmc4_plugin* self, int unit, const float* pos, float yaw);
    /* the units a spawn made: their count (up to max into out), -1 = not made yet, 0 = nothing (or gone) */
    int (*spawned)(int spawn, void** out, int max);
    /* removes what a spawn made (each unit's own kill: it takes its lock-on targets out; the game frees it), or every
     * spawn of the plugin's */
    void (*despawn)(dmc4_plugin* self, int spawn);
    void (*despawn_all)(dmc4_plugin* self);
} dmc4_units_api;

/* ---- shells (api->shells, version 15): a character's hit objects (summoned swords, slashes, projectiles) ----
 *
 * Game units on the shell line owned by a player. They hit with the owner's character file <shells col= atk=> (its
 * .col groups and .atk entries, as SE's characters' shells do), and can carry a model, fly straight with a wall test and
 * stick to an enemy's joint. A shell is a handle (dmc4_shell, 0 = none): a room change, its owner going away or a
 * rollback rewind can free it any frame, and every function takes a dead handle quietly (NULL / 0).
 * Threads: update runs in the shell's own tick, on a job thread: read the game, change this shell (the functions below on
 * it); hit runs in the collision pass, destroy when the game frees it. spawn works from any thread. Positions are game
 * cm, game axes (Y up). */
typedef uint32_t dmc4_shell;

typedef struct dmc4_shell_hit {
    void* victim;       /* the struck actor, NULL if none */
    void* group;        /* the struck cCollisionGroup */
    void* own_group;    /* the shell's group that hit */
    float pos[3];       /* where */
    int can_stick;      /* the struck body lets weapons stick in it (Lucifer's pins; SE's swords use the same flag) */
} dmc4_shell_hit;

typedef struct dmc4_shell_class {
    uint32_t size;          /* sizeof(dmc4_shell_class) */
    const char* name;
    uint32_t fields_size;   /* the class's own bytes per shell (zeroed at spawn): shells->fields */
    /* each tick from its first; dt = game frames */
    void (*update)(dmc4_shell shell, void* fields, float dt);
    /* one of its groups hit something */
    void (*hit)(dmc4_shell shell, void* fields, const dmc4_shell_hit* hit);
    /* its velocity carried it into the stage (wall test on): it stopped at pos3; normal3 = the surface's */
    void (*wall)(dmc4_shell shell, void* fields, const float* pos3, const float* normal3);
    /* it is going away (end, its owner gone, a room change): the last call with this handle */
    void (*destroy)(dmc4_shell shell, void* fields);
} dmc4_shell_class;

typedef struct dmc4_shells_api {
    uint32_t size;   /* sizeof(dmc4_shells_api) in the hook: functions are only appended */

    /* ---- version 15 ---- */

    /* the class id (>= 0), -1 = failed. From init */
    int (*register_class)(dmc4_plugin* self, const dmc4_shell_class* cls);
    /* a shell of class `cls` owned by player `owner` at pos3, facing yaw (radians about +Y). 0 = failed */
    dmc4_shell (*spawn)(int cls, void* owner, const float* pos3, float yaw);
    void* (*fields)(dmc4_shell shell);     /* its class's state, NULL when gone */
    void* (*unit)(dmc4_shell shell);       /* the game unit (a uActor), NULL when gone */
    void* (*owner)(dmc4_shell shell);
    int (*get_pos)(dmc4_shell shell, float* pos3);
    void (*set_pos)(dmc4_shell shell, const float* pos3);
    void (*set_rot)(dmc4_shell shell, const float* quat4);    /* x y z w */
    void (*look_along)(dmc4_shell shell, const float* dir3);  /* its +Z along dir3, +Y up (SE's setOrientationZY) */
    /* cm per frame, applied every tick after update; wall_test: stops at the stage (the class's wall callback) */
    void (*set_velocity)(dmc4_shell shell, const float* vel3, int wall_test);
    /* a model drawn at the shell from now on (path without extension), lit as its owner. 1 = loaded */
    int (*set_model)(dmc4_shell shell, const char* path);
    void (*show)(dmc4_shell shell, int visible);
    /* a hit group: .col group `col_group` with .atk entry `atk_entry` of the owner's <shells> files, for `life` frames,
     * following the shell; `through` = it goes on after a hit (else it stops at its first). Every call is a new group,
     * so what one already hit is hit again. 1 = made */
    int (*set_collision)(dmc4_shell shell, int col_group, int atk_entry, float life, int through);
    void (*clear_collision)(dmc4_shell shell);   /* its groups end now */
    /* follows `actor`'s joint nearest pos3 from now on, keeping its place and turn against it (and stops moving).
     * 1 = stuck */
    int (*stick)(dmc4_shell shell, void* actor, const float* pos3);
    void (*unstick)(dmc4_shell shell);
    void* (*stuck_to)(dmc4_shell shell);   /* the actor it is stuck in, NULL if none */
    /* it goes away: its groups end, its following effects fade (it stays hidden 30 frames for them), then destroy */
    void (*end)(dmc4_shell shell);
    /* live shells of a class (-1 = any) and owner (NULL = any): their handles into out (up to max), the count */
    int (*list)(int cls, void* owner, dmc4_shell* out, int max);
    /* an effect (.efl path without extension) at the shell: following it (it fades when the shell ends) or placed where
     * the shell is, turned as it is. group = the .efl GroupFlag mask of the owner's variant. The uDevil4Effect, NULL = none */
    void* (*effect)(dmc4_shell shell, const char* efl_path, int follow, uint32_t group);
    /* ---- version 40 ---- */
    /* spawn with the shell's own hit data (.col / .atk paths without extension) instead of the owner character's
     * <shells>, and any live unit as its owner (an enemy: its projectile; the .col group's kind says whom it hits, as
     * for the enemy's own groups). The shell ends with its owner. 0 = failed */
    dmc4_shell (*spawn_with)(int cls, void* owner, const float* pos3, float yaw, const char* col_path, const char* atk_path);
    /* ---- version 52 ---- */
    /* its model (set_model first) plays block `block` of an .lmt (path without extension; loaded into the model's motion
     * bank 0) at `speed`, from frame 0, advancing each tick (looping as the block's loop frame says; the joints skin the
     * model). Call again for another block or file. 1 = playing */
    int (*play_motion)(dmc4_shell shell, const char* lmt_path, int block, float speed);
    /* ---- version 59 ---- */
    /* from the class's hit callback, before the struck actor's own damage code runs: the hit counts as `range_type`
     * (0 melee, 1 ranged, 2 grab; the .atk entry's mRangeType) for it. Some enemies answer by it: Credo (uEm022) only
     * shakes at ranged hits whatever their level, Mephisto / Faust lose cloak to ranged ones only. It stays on the group
     * that hit until set again, so set it on every hit. 1 = set */
    int (*hit_range)(const dmc4_shell_hit* hit, int range_type);
} dmc4_shells_api;

/* ---- weapons (api->weapons, version 16): a character's weapons as real game weapons ----
 *
 * uPlWeapon objects in a player's weapon controller (sdk/PlayerWeapons), made at an own-object character's setup from
 * its character file's <weapons> list (<weapon id= class= [long] [start] [pose]>, class = a name registered here). The
 * game switches them (the weapon change buttons, cWeaponCtrl::update: enable(0) on the old one, enable(1) on the new,
 * then the class's player slots 141 / 140), rows with a weapon word match the held ids, MoveDef's held weapon is one.
 * A weapon draws nothing itself: a class shows its models from its callbacks (players->own_weapon_model, ...). Ids
 * outside Dante's 0-9. Callbacks run on the game thread, in the player's update. */
typedef struct dmc4_weapon_class {
    uint32_t size;          /* sizeof(dmc4_weapon_class) */
    const char* name;       /* what the character file's class= names (also its DTI class name, MoveDef weapon_class) */
    uint32_t fields_size;   /* the class's own bytes per weapon (zeroed at creation): weapons->fields */
    void (*setup)(void* weapon, void* fields, void* player);              /* made, during the player's setup */
    void (*update)(void* weapon, void* fields, void* player);             /* each tick while enabled */
    void (*enable)(void* weapon, void* fields, void* player, int on);     /* switched to (1) / away from (0) */
    void (*destroy)(void* weapon, void* fields, void* player);            /* its player is going away */
} dmc4_weapon_class;

/* a sword blur level (version 34; the game's uEfctBlurHandler::kBaseParam, 0x8C bytes). Rebellion's first: generator 0,
 * joint_bottom 1, joint_top -1, offset -30, length 122.5, ot_offset -1, divisions 16, points 12, texture_type 1, axis 0,
 * on_top all 1, on_bottom all 0, off_top {1, 0.2, 0, 1, 0.2, 0}, off_bottom all 0 */
typedef struct dmc4_sword_blur {
    uint32_t generator;       /* the .efl record (generator) it draws */
    int32_t joint_bottom;     /* joint NUMBERS of the model */
    int32_t joint_top;        /* -1: from offset to offset + length along `axis` of joint_bottom */
    float offset, length;     /* cm */
    int32_t ot_offset;        /* draw-order offset */
    uint32_t divisions;       /* segments between two remembered points (2-30) */
    uint32_t points;          /* points remembered: the trail's length in frames */
    uint32_t texture_type;    /* 0-7 */
    uint32_t axis;            /* 0-5: +Z -Z +Y -Y +X -X of joint_bottom */
    uint8_t shrink, perge, pad[2];
    float on_top[6];          /* alpha while on, at the top: start / add / end of colour 0, then of colour 1 */
    float on_bottom[6];
    float off_top[6];         /* while fading out */
    float off_bottom[6];
} dmc4_sword_blur;

typedef struct dmc4_weapons_api {
    uint32_t size;   /* sizeof(dmc4_weapons_api) in the hook: functions are only appended */

    /* ---- version 16 ---- */

    /* the class id (>= 0), -1 = refused (no name, or a class of that name exists). From init, before players exist */
    int (*register_class)(dmc4_plugin* self, const dmc4_weapon_class* cls);
    void* (*of)(void* player, int id);          /* the player's weapon with that id, NULL = none */
    void* (*fields)(void* weapon);              /* a plugin weapon's class fields, NULL for any other weapon */
    int (*id_of)(void* weapon);                 /* its id (uPlWeapon mID), -1 = none */
    int (*short_id)(void* player);              /* the weapon controller's mShortId / mLongId / mGripId (the one held */
    int (*long_id)(void* player);               /* by the current attack); -1 = none */
    int (*grip_id)(void* player);
    /* +1 / -1 along the player's short change list (wraps); the switch happens at the weapon controller's next update.
     * 1 = changed */
    int (*change_short)(void* player, int step);
    /* a weapon's model: a .mod (path without extension) following the player's joint `joint` (a joint NUMBER, -1 = the
     * root), drawn after the player each frame (sdk/ModelAttach). A room change removes it: spawn it again when
     * model_owner says NULL. The model (a uDevil4Model), NULL = the .mod didn't load */
    void* (*attach_model)(void* player, const char* mod_path, int joint);
    void (*model_parent)(void* model, void* parent, int joint);   /* hang it on `parent` (its player or another model) */
    void* (*model_owner)(void* model);                             /* its player, NULL once it is gone */
    /* which of its parts draw (uModel::mPartsDisp[0], parts 0-31): 0 hides it */
    uint32_t (*model_parts)(void* model);
    void (*set_model_parts)(void* model, uint32_t parts);
    void (*remove_model)(void* model);
    /* ---- version 34 ---- */
    /* the game's sword blur (uPlSwordBlur: Rebellion's / Red Queen's trail, dmc4_hook sdk/SwordBlur) on a model
     * attach_model made: efl_path (without extension) drawn by 1-2 levels (one uEfctBlurHandler each). It draws while
     * the owner's motion has the second LMT event table's bit 31 on (the flag Dante's and Nero's swords read: Albam's
     * Sound table), fades out when it goes off, and goes with the model; meanwhile the owner's own Rebellion / Red
     * Queen / Caliburn blurs stay hidden. One per model. 1 = made */
    int (*sword_blur)(void* model, const char* efl_path, const struct dmc4_sword_blur* levels, int level_count);
    /* ---- version 44 ---- */
    /* attach_model with an offset in the joint's frame: pos3 cm, quat4 x y z w (NULL = none), the model's world =
     * joint . T(pos) . R as ModelExtension's rigid <attach pos= rot=> (sdk/ModelAttach). model_parent keeps it.
     * From version 57 `player` (here and in attach_model) may also be an enemy of a plugin's class (api->enemies) */
    void* (*attach_model_at)(void* player, const char* mod_path, int joint, const float* pos3, const float* quat4);
    /* ---- version 45 ---- */
    /* joint `joint` (a joint NUMBER) of a model attach_model / attach_model_at made, placed at its owner's joint
     * `owner_joint` (a joint NUMBER) offset by pos3 (cm, in that joint's frame), keeping the joint's own rotation
     * (translation only: a bow string's nock on the drawing hand). blend 0 = where its motion puts it, 1 = there. It
     * holds until set again; the owner's joint is read in the model's own update, after the owner's, so it never lags.
     * 1 = set, 0 = not an attachment / no such joint */
    int (*model_joint_follow)(void* model, int joint, int owner_joint, const float* pos3, float blend);
    /* ---- version 56 ---- */
    /* a rope: the joints first_joint .. first_joint + joint_count - 1 (joint NUMBERS, all children of the root) of a model
     * attach_model made, laid evenly from its owner's joint `owner_joint` (offset3 cm in that joint's frame, NULL = none)
     * to end3 (a world point, game cm), each joint's +z along the rope. shape3 = {how far its middle hangs in cm, a
     * ripple's size in cm (none at the ends), the ripple's turn in radians}, NULL = straight. It holds until set again
     * (call it each tick to move the end); the owner's joint is read in the model's own update, so it never lags.
     * end3 NULL = off. 1 = set, 0 = not an attachment / no such joints */
    int (*model_rope)(void* model, int first_joint, int joint_count, int owner_joint, const float* offset3, const float* end3,
                      const float* shape3);
} dmc4_weapons_api;

/* ---- the HUD (api->hud, version 20) ----
 * A character whose character file has <cockpit hide="..."><unit layout= anm= texture=/></cockpit> gets Dante's cockpit
 * with the hidden pieces off (hp dt style pandora guard weapons goldorb rank reticle) and its own sprite layouts (units 1..: a .sprmap,
 * its .anm frames and texture each, drawn with the cockpit, 1280 x 720 HUD pixels). Unit 0 is the cockpit's own layout.
 * The plugin animates the units from its tick by writing their sprites (frame, position, scale, colour, ...); the game
 * draws whatever they hold. The game shows the HUD for 120 frames after something changes (HP, DT, orbs...), then fades
 * it over 15: the tick gets that state, keep_shown restarts it. Game thread. */
typedef struct dmc4_hud_sprite {    /* a layout's sprite (the game's sprMap, 0x48 bytes) */
    void* vtable_;
    uint8_t shown;                  /* drawn when 1 */
    uint8_t pad_05;
    uint16_t frame;                 /* the .anm frame group (>= the count: not drawn) */
    uint16_t rot;                   /* 4096 = 360 degrees, about the sprite's point */
    uint16_t spin;                  /* added to spin_angle each frame */
    uint16_t spin_angle;
    uint16_t pad_0e;
    uint32_t attr;                  /* 4 = the frame's canvas centred on the point (the converted layouts use it) */
    int32_t prio;                   /* draw order (higher on top); negative = not drawn */
    uint16_t blend_src, blend_dst, blend_op;   /* D3DBLEND - 1 / D3DBLENDOP - 1: 4 5 0 alpha, 4 1 0 additive */
    uint16_t pad_1e;
    uint8_t color[4];               /* r g b a, multiplies the texture */
    uint8_t color_org[4];           /* as loaded */
    int32_t x, y;                   /* the point, in 1280 x 720 HUD pixels */
    int32_t x_org, y_org;           /* as loaded */
    int32_t scale_w, scale_h;       /* 256 = 100 %; 0 = not drawn */
    int32_t scale_w_org, scale_h_org;
} dmc4_hud_sprite;

typedef struct dmc4_hud_frame_part {   /* a part of a frame in a loaded .anm (ANM_SPRITE, 0x14 bytes): read at every draw */
    uint8_t tex_u, tex_v;           /* its rectangle on the texture: low 8 bits (bits 8-9 in tex_high) */
    uint8_t ofs_x, ofs_y;           /* its place on the frame's canvas: low 8 bits (bits 8-9 in ofs_high) */
    uint16_t ofs_high;              /* bits 0-1 = ofs_x bits 8-9, bits 2-3 = ofs_y bits 8-9 */
    uint16_t flag_;
    int16_t width, height;          /* texels */
    int16_t rot_;
    uint16_t tex_high;              /* bits 0-1 = tex_u bits 8-9, bits 2-3 = tex_v bits 8-9 */
    int16_t scale_x, scale_y;       /* 0x1000 = 1; negative mirrors */
} dmc4_hud_frame_part;

/* each frame after the cockpit's own update, in its player's context: shown = the HUD is up, alpha = its fade (0-255) */
typedef void (*dmc4_hud_tick)(void* player, void* hud, int shown, int alpha, void* user);

typedef struct dmc4_hud_api {
    uint32_t size;   /* sizeof(dmc4_hud_api) in the hook: functions are only appended */

    /* ---- version 20 ---- */

    int (*set_tick)(dmc4_plugin* self, int character, dmc4_hud_tick fn, void* user);   /* one per character; 1 = set */
    void* (*of_player)(void* player);                    /* the HUD showing that player, NULL = none */
    dmc4_hud_sprite* (*sprite)(void* hud, int unit, int index);   /* NULL past the layout */
    int (*sprite_count)(void* hud, int unit);
    /* a frame's part, to crop it (width / tex_u) or move it: shared by everything that loaded the same .anm */
    dmc4_hud_frame_part* (*frame_part)(void* hud, int unit, int frame, int part);
    int (*frame_part_count)(void* hud, int unit, int frame);
    void (*keep_shown)(void* hud);                      /* up for another 120 frames, as when something changes */

    /* ---- version 21 ---- */

    /* the gold orbs the HUD shows (0-3, the game's own count), -1 in a game mode without them (not Heaven or Hell /
     * Hell and Hell: Dante's cockpit shows none then) */
    int (*gold_orbs)(void);

    /* ---- version 71 ---- */

    /* puts a sprite of this HUD on a point of the world (game cm) as its player's view shows it: writes the sprite's x / y
     * and marks it, so that in a split screen it stays on that point (the other elements keep to the view's edges). Move x / y
     * after it as you like, e.g. a bar under the mark. 0 = behind the camera: hide it */
    int (*place_world)(void* hud, dmc4_hud_sprite* sprite, const float* point3);
} dmc4_hud_api;

/* ---- enemies (api->enemies, version 39): enemy classes on the exe's sample enemy uEmSample ----
 *
 * A class is a uEmSample object (Vibed/RE/enemy_machinery.md) with the class's fields after it. uEmSample brings a whole
 * enemy: lock-on, collision, DMC4's damage handling (hit reactions from its LMT, launches, High Time, juggles, Buster,
 * death and orbs) and its own think tables, walk / turn / attack / guard states. A class keeps that and adds:
 * - redirects: uEmSample's setup loads em000's (Scarecrow's) files; each `from` path it requests (as written there:
 *   "rom\\enemy\\em000", "model\\game\\em000\\em000", "motion\\em000\\em000", "Collision\\em000" (all four
 *   collision files), "sound\\se\\enemy\\em000\\em000" / "...em000a") loads `to` instead (paths without extension);
 * - states: the state byte (state()) runs uEmSample's states 1-17 (1 wait, 2 walk, 4 / 5 turn, 6 attack, 7 guard,
 *   10-16 damage / blown / High Time / air / grabs, 17 die); 18 and up are the class's own, run by its update;
 * - think: asked whenever a uEmSample state ends (uEmSample::checkAction): a state to go to, or 0 for uEmSample's
 *   think tables. Its own states get uEmSample's position update (velocity / acceleration) each tick, as its states do.
 * Threads: the callbacks run on the game thread in the enemy's tick. Positions are game cm, game axes (Y up). */
typedef struct dmc4_enemy_redirect {
    const char* from;   /* a path uEmSample's setup requests */
    const char* to;     /* the class's file instead */
} dmc4_enemy_redirect;

/* a point a player can enemy-step (jump cancel) off (version 40): the game's step points (uActor::isEmJump 0x4AB170: a
 * jump counts when the point is within `radius` cm of the jumper's position + 85 cm up) */
typedef struct dmc4_enemy_step_point {
    int joint;             /* a joint NUMBER of its model */
    float radius;          /* cm */
    float offset[3];       /* in the joint's frame, cm */
} dmc4_enemy_step_point;

typedef struct dmc4_enemy_class {
    uint32_t size;                           /* sizeof(dmc4_enemy_class) */
    const char* name;
    uint32_t fields_size;                    /* the class's own bytes per enemy (zeroed at spawn): enemies->fields */
    const dmc4_enemy_redirect* redirects;    /* copied */
    uint32_t redirect_count;
    void (*setup)(void* enemy, void* fields);               /* after uEmSample's setup (its files are loaded) */
    void (*update)(void* enemy, void* fields, float dt);    /* each tick, after uEmSample's state ran; dt = game frames */
    int (*think)(void* enemy, void* fields);                /* the next state, 0 = uEmSample's tables decide */
    void (*destroy)(void* enemy, void* fields);             /* the game frees it: the last call with this enemy */
    /* ---- version 40 ---- */
    /* where players enemy-step off it (copied). uEmSample has none (its setup never sets the table), so a class without
     * them can't be stepped on */
    const dmc4_enemy_step_point* step_points;
    uint32_t step_point_count;
    /* an attack is coming at it (uEmSample::attackMessage 0x72F260, vtable slot 44: sent as the attack swings, whether
     * it then hits or not). 1 = uEmSample's answer, its guard (state 7, unless its action status has a 0x58 bit), 0 =
     * ignore it. NULL = 0. Not a hit: see last_hit */
    int (*attacked)(void* enemy, void* fields);
} dmc4_enemy_class;

/* the hit that last landed on an enemy (version 40, enemies->last_hit): its attack entry (the attacker's .atk
 * kAttackStatus, as the game applied it), the attacker, and which contact message the game sent for it (uDamage::calc
 * 0x51BE10 sends one a hit) */
typedef struct dmc4_enemy_hit {
    char name[16];             /* the entry's mAsName ("RED-AirStre_00") */
    float damage;
    int attack_level, attack_level_interrupt, attack_level_blown;
    int damage_type, damage_type_interrupt, damage_type_blown;   /* damage_type_blown: DMC4's knock-away kind (Nero's /
                               * Dante's .atk: 2 none, 3 knocked straight back (Stinger), 4 launched (High Time), 5 slammed
                               * (Aerial Rave's finisher, Helm Breaker), 8 thrown floating (Calibur)) */
    int blown_angle_type;      /* the knock direction's rule (uActor::calcDamageVec) */
    void* attacker;            /* the unit that hit it (a player), NULL = not known */
    int kind;                  /* 0 a hit under the enemy's interrupt / blown thresholds (uEmSample does nothing), 1
                                * interrupt (uEmSample: damage state 10, in the air 13), 2 blown (uEmSample acts only on
                                * knock kinds 4 launch / 5 slam: Streak, Calibur, Shuffle change nothing there); (version 41) 3 = Nero's
                                * Snatch reached it (uEmSample starts its pulled state when it may), 4 = his Buster's
                                * grab reached it (uEmSample doesn't take it: the class may start its own answer);
                                * neither does damage */
    uint32_t serial;           /* counts this enemy's hits: a new value = a new hit */
    float knock_direction[3];  /* the way the game would knock it (uActor::mDamageVec, calcDamageVec 0x4A9BD0, by
                                * blown_angle_type: 0 from the attacker's position to it, 1 the attacker's facing), unit
                                * length, game axes */
} dmc4_enemy_hit;

typedef struct dmc4_enemies_api {
    uint32_t size;   /* sizeof(dmc4_enemies_api) in the hook: functions are only appended */

    /* ---- version 39 ---- */

    /* the class id (>= 0), -1 = failed. From init */
    int (*register_class)(dmc4_plugin* self, const dmc4_enemy_class* cls);
    /* a new enemy of class `cls` standing at pos3 (facing the player), on the enemy line. NULL = failed */
    void* (*spawn)(int cls, const float* pos3);
    int (*class_of)(void* enemy);         /* its class id, -1 for any other unit */
    void* (*fields)(void* enemy);         /* its class's bytes, NULL for any other unit */
    int (*state)(void* enemy, int* phase);          /* the state byte (and its phase byte), -1 for any other unit */
    void (*request_state)(void* enemy, int state);  /* to `state` from the next frame, phase 0 */
    void (*set_phase)(void* enemy, int phase);      /* the phase byte, now */
    /* plays a motion of its LMT on its body (block number), blending over `interp` frames from `start`. 1 = played */
    int (*play)(void* enemy, int motion, float interp, float start, float speed);
    int (*motion_end)(void* enemy);       /* its motion has played to the end (1) */
    float (*yaw)(void* enemy);            /* its facing, radians about +Y (0 = +Z) */
    void (*set_yaw)(void* enemy, float yaw);   /* turns it there now (upright) */
    /* ---- version 40 ---- */
    /* its velocity (uActor::mVel +0xEC0) and acceleration (+0x1F90), game cm a frame / a frame per frame: what
     * uEm019_00::updatePos moves it by (pos += vel dt + acc dt^2 / 2, vel += acc dt) in uEmSample's states and in the
     * class's own. The damage states write the velocity themselves every frame (uEmSample::damage: a push-back keyed on
     * its reaction motion's frame); in the class's own states it stays what it was set to (or what the last damage
     * state left: clear it on entering one). Out pointers / in pointers: 3 floats */
    void (*velocity)(void* enemy, float* out3);
    void (*set_velocity)(void* enemy, const float* vel3);
    void (*set_acceleration)(void* enemy, const float* acc3);
    /* the hit that last landed on it. Compare its serial each update to see a new hit. 1 = filled, 0 = no hit yet
     * (out zeroed) */
    int (*last_hit)(void* enemy, dmc4_enemy_hit* out);
    /* uEmSample's action status (+0xEA8), which its own states write (footwork 1, damage 9, damage in the air 10, guard
     * 17) and the game reads: bit 0x2 = in the air (an interrupt then goes to the air damage state), bit 0x10 =
     * guarding (uDamage::calc asks its guard message). A class's own states keep the last value unless they set it */
    int (*action_status)(void* enemy);
    void (*set_action_status)(void* enemy, int status);
    /* the frame its body motion is on (the motion `play` started), game frames */
    float (*motion_frame)(void* enemy);
    /* (no floor flag: uEmSample::moveEx's +0x172C stayed 0 on the test instance while one stood on the floor, so a class
     * tells the floor itself, e.g. players->line_cast down from its feet) */
    /* ---- version 41: the room's route graph (the game's own enemy pathing; rRouteNode files, nearly every room has
     * scr\st<room>\data\st<room>-ground-00) ---- */
    /* loads a route file for this enemy (path without extension; NULL = the room's ground route). After it the game
     * keeps a path from the enemy to the player, asked again whenever it is used up or lost. 1 = loaded, 0 = no such
     * file (a room without route data: head straight for the player). Call it once, from the class's setup */
    int (*set_route)(void* enemy, const char* path);
    /* the point to head for now: the centre of the next node on its path to the player. Call it every frame the enemy
     * is closing in (it also advances along the path: a node within 150 cm counts as reached). 0 = nothing to follow
     * (no route file, the path isn't found yet, or it is used up: the player is in reach), out3 untouched */
    int (*path_goal)(void* enemy, float* out3);
    /* ---- version 42 ---- */
    /* its stage ground check (uCollisionMgr::mCheckGroundEnable in uEmSample::moveEx): 0 = off, 1 = on, -1 = leave it;
     * returns what it was (-1 = not a class enemy). Turn it off while a player holds the enemy and places it each tick:
     * the check measures from its collision shapes, which turn with it, and an enemy held upside down was stopped about
     * 4 m over the floor on the way down (Nero's Izuna Drop on the claw ninja). Turn it back on when it is let go */
    int (*ground_check)(void* enemy, int on);
    /* ---- version 43 ---- */
    /* its stage wall check (uCollisionMgr::mCheckWallEnable), as ground_check: 0 = off, 1 = on, -1 = leave it; returns
     * what it was (-1 = not a class enemy). The check keeps a class enemy about 1.2 m off a wall (the claw ninja:
     * 124 cm), so a class that puts its enemy against a wall itself (a wall slam) turns it off meanwhile, and back on
     * after: off, nothing stops it going through walls */
    int (*wall_check)(void* enemy, int on);
    /* ---- version 57 ---- */
    /* whether it may go over a ledge (uCollisionMgr::mFall). The stage's ledge walls (.sbc special 0x10000000) stop a unit while
     * this is off, and the game's own enemies turn it on when they are blown away and off when they land. An enemy
     * class starts with it off and nothing else sets it: turn it on while yours is knocked into the air or jumps, off
     * once it is on the floor. on = 0 / 1, -1 = only read; returns what it was, -1 = not one of yours */
    int (*over_ledges)(void* enemy, int on);
    /* ---- version 58: enemy sets ----
     * A class registered in the plugin's init is also a class of the game's own: "u" + its name ("uTacticalNinja"). Any
     * .pla can create it as it creates uEm000, in a room's enemy set (scr\st<N>\data\emset<N>.pla, started by the event
     * script's ENEMY_SET) too; its mEnemyCreateData gives mPos, mRotY (degrees) and mAimPlayer. mAppearType: 0.
     * create_param = that data's mParam[index] (0-2), the class's own to define; 0 for one spawned by spawn() */
    uint32_t (*create_param)(void* enemy, int index);
    /* ---- version 62 ---- */
    /* its life: hit points and maximum both become `points` (over 0), so call it from the class's setup (a class starts
     * with 1000). 1 = set, 0 = not one of yours or already dead. players->unit_hit_points reads them */
    int (*set_hit_points)(void* enemy, float points);
    /* ---- version 65: attack turns ----
     * DMC4's enemies ask before they attack: an enemy set has as many turns as its uGroupData's mAttackNum (at most 10; stock
     * sets mostly 1 on Human, 2 above), shared by every enemy of the set, the game's own classes too. The Slot Limit and Provoke
     * mods act on them as on the game's own.
     * attack_turn takes one for `frames` game frames (uEmSample 180, Scarecrows 120): 1 = granted (it attacks), 0 = none free.
     * frames 0 only asks whether one is free. -1 = it belongs to no set (spawned by code), or the set got no list (eight at
     * most): the class decides itself. A set with mAttackNum 0 never has a free one. A turn ends by itself after its frames; attack_turn_end gives back one it holds now (none: nothing).
     * End the old one before taking another */
    int (*attack_turn)(void* enemy, float frames);
    void (*attack_turn_end)(void* enemy);
    /* ---- version 68: finding the way ----
     * the way over the room's floor from an enemy (any unit) to target3 (game cm; a player in the air: the floor under him).
     * The hook finds the floor itself from the stage collision while the room runs, so it works in every room and needs no
     * files (path_goal above only follows the room's .rut, where there is one). Ask every frame the enemy is under way: it
     * also notices an enemy that gets nowhere, and finds it another way.
     * abilities: DMC4_WAY_CAN_LEAP = it can leap 10 m up, any way down, and a few metres across; with DMC4_WAY_FAR_LEAP also
     * up to 28 m across where nothing else leads on, from roof to roof (hooks older than that flag ignore it).
     * Returns DMC4_WAY_DIRECT = open floor all the way, go as you like; DMC4_WAY_WALK = head for out3 now (a corner on the
     * way); DMC4_WAY_LEAP = leap to out3 from here (the stage's ledge walls: over_ledges); DMC4_WAY_NONE = nothing leads
     * there; DMC4_WAY_UNKNOWN = not known (yet), the floor takes a second or two to find */
    int (*way_to)(void* enemy, const float* target3, uint32_t abilities, float* out3);
    /* the body the stage stops (walls, ledges, ceilings) of a class enemy: a capsule from its feet to `height` cm, `radius`
     * cm thick. Without it a uEmSample is 3 m wide and 4 m tall for the stage. Call it from setup. 0 = refused (radius
     * under 10, height under twice the radius, not a class enemy) */
    int (*stage_body)(void* enemy, float radius, float height);
    /* ---- version 69 ----
     * where the hit of last_hit landed (game cm, world), how the attacking shape came to that point: its movement there in
     * the last tick, cm (a blade's path through the wound; 0 0 0 = a shape that only just appeared), and the joint number
     * struck (-1 = none). Any out pointer may be NULL. 1 = filled, 0 = no hit yet / not a class enemy */
    int (*last_hit_point)(void* enemy, float* point3, float* swing3, int* joint);
    /* what comes out of it when it is hit: 1 = a Scarecrow's straw, as every class enemy (uEmSample) starts, 0 = nothing, for
     * one that bleeds an effect of its own. The flash and the line of the cut stay. Call it from setup. 0 = not a class enemy */
    int (*body_spray)(void* enemy, int on);
    /* ---- version 70 ---- */
    /* kills one of the plugins' enemies outright (one that fell off the stage): no hit, no points, whatever the infinite
     * health switch says; its dying state (17) starts. 1 = done, 0 = not one of yours or already dead */
    int (*kill)(void* enemy);
} dmc4_enemies_api;

#define DMC4_WAY_CAN_LEAP 1u
#define DMC4_WAY_FAR_LEAP 0x40u
#define DMC4_WAY_NONE (-1)
#define DMC4_WAY_UNKNOWN 0
#define DMC4_WAY_DIRECT 1
#define DMC4_WAY_WALK 2
#define DMC4_WAY_LEAP 3

typedef struct dmc4_api {
    uint32_t abi;             /* DMC4_PLUGIN_ABI of the hook */
    uint32_t version;         /* DMC4_PLUGIN_API_VERSION of the hook: the functions up to that version are present */
    uint32_t size;            /* sizeof(dmc4_api) in the hook */

    /* ---- version 1 ---- */

    /* one line in the plugin's log (the menu keeps the last 100) and in dmc4_hook_log.txt */
    void (*log)(dmc4_plugin* self, int level, const char* text);

    /* fn(user) on the game thread once per game frame, after every unit has ticked and the frame's hits are
     * resolved (sDevil4Main::move, after sCollisionGame::checkAttackMain). Returns an id > 0, 0 on failure. */
    int (*on_frame)(dmc4_plugin* self, dmc4_callback fn, void* user);

    /* fn(user) while the hook's menu draws the plugin's section (open in the Plugins list); ImGui calls are allowed:
     * start with ImGui::SetCurrentContext((ImGuiContext*)api->imgui_context()). Returns an id > 0, 0 on failure. */
    int (*on_panel)(dmc4_plugin* self, dmc4_callback fn, void* user);

    /* removes an on_frame / on_panel callback by its id (also from inside that callback) */
    void (*remove_callback)(dmc4_plugin* self, int id);

    /* game frames counted by the frame hook since the game started */
    uint64_t (*frame_count)(void);

    /* the plugin's settings, kept in dmc4_hook.cfg as "plugin.<dll name without .dll>.<key>" and saved with the
     * hook's config. config_get returns NULL for a key that isn't set; the string stays valid until the plugin's next
     * config_get. */
    const char* (*config_get)(dmc4_plugin* self, const char* key);
    void (*config_set)(dmc4_plugin* self, const char* key, const char* value);

    /* ImGui: the hook's context (an ImGuiContext*, NULL until the menu exists) and its allocators, for
     * ImGui::SetAllocatorFunctions. The plugin must be built with the same ImGui version (imgui_version) and
     * IMGUI_DISABLE_OBSOLETE_FUNCTIONS. */
    void* (*imgui_context)(void);
    void (*imgui_allocators)(void** alloc_fn, void** free_fn, void** user_data);
    const char* imgui_version;

    /* hooks on the game's code (the hook's own MinHook, so they can't collide with dmc4_hook's or another plugin's).
     * hook: a whole function; *original receives the address to call the original. hook_at: a jump at `address` to
     * detour, overwriting `size` bytes (whole instructions, at least 5); the detour runs those instructions itself
     * and jumps back to *resume = address + size. Both return 1 on success, 0 if the address can't be hooked (one
     * of them is already hooked, for example). Call them from dmc4_plugin_init. */
    int (*hook)(dmc4_plugin* self, uintptr_t address, void* detour, uintptr_t* original);
    int (*hook_at)(dmc4_plugin* self, uintptr_t address, void* detour, uint32_t size, uintptr_t* resume);

    /* ---- version 2 ---- */

    /* the game: singletons, state, units, resources, effects, sounds, motions (dmc4_game_api above) */
    const dmc4_game_api* game;

    /* ---- version 3 ---- */

    /* the players: count, each one, who has the keyboard, running code in a player's context (dmc4_players_api above);
     * from version 10 also the characters and new player classes */
    const dmc4_players_api* players;

    /* ---- version 4 ---- */

    /* room classes derived from the game's: new rooms with their own code, scripts and memory (dmc4_rooms_api above) */
    const dmc4_rooms_api* rooms;

    /* ---- version 5 ---- */

    /* the hook's mods: their settings, held for a while (dmc4_mods_api above) */
    const dmc4_mods_api* mods;

    /* byte patches on the game's code or data, undone when the plugin stops (and by unpatch). expect (size bytes, or
     * NULL) must match what's there now, else nothing is written. Returns an id > 0, 0 on failure (logged). Game thread
     * or init. Don't patch over another mod's patch or hook. */
    int (*patch)(dmc4_plugin* self, uintptr_t address, const void* bytes, uint32_t size, const void* expect);
    void (*unpatch)(dmc4_plugin* self, int id);

    /* a row in the pause menu opening a list menu (dmc4_menus_api above) */
    const dmc4_menus_api* menus;

    /* ---- version 6 ---- */

    /* stage units from any room's files: load and spawn them anywhere (dmc4_units_api above) */
    const dmc4_units_api* units;

    /* ---- version 9 ---- */

    /* rendering: the D3D9 device, callbacks in the frame, its depth and matrices (dmc4_render_api above) */
    const dmc4_render_api* render;

    /* ---- version 15 ---- */

    /* a character's hit objects: shells with the owner's .col / .atk, models, flight, sticking (dmc4_shells_api above) */
    const dmc4_shells_api* shells;

    /* ---- version 16 ---- */

    /* a character's weapons as real game weapons: classes, ids, switching (dmc4_weapons_api above) */
    const dmc4_weapons_api* weapons;

    /* ---- version 20 ---- */

    /* a character's own HUD on Dante's cockpit, from its character file's <cockpit> (dmc4_hud_api above) */
    const dmc4_hud_api* hud;

    /* ---- version 39 ---- */

    /* enemy classes on uEmSample: own files, states, decisions (dmc4_enemies_api above) */
    const dmc4_enemies_api* enemies;
} dmc4_api;

#ifdef __cplusplus
}
#endif

#endif /* DMC4_PLUGIN_H */
