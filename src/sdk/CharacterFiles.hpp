#pragma once
// character_files - a character's own files in place of its base's (Vibed/Vergil/README.md V2 step 6; format
// Vibed/CustomCharacter/manifest.md, owned here).
//
// A player class (sdk/PlayerClasses) runs its base's setup (uPlayerDante::setup 0x7B3850 / uPlayerNero::setup 0x7E2C10),
// which loads the base's files by fixed paths (Vibed/RE/player_setup_resources.md A.3-A.7). The character file
// nativePC\character\<name>.xml names the character's files field by field (body, head, hair, coat, DT models, coat
// chains and their collision, cancel scripts, parameter tables, body collision, sound sets); while that class's setup
// runs, every resource request for the base's file in a field gets the character's file instead (sResource::create,
// keyed on class and path: the coat model and the coat collision share a path). A field left out keeps the base's.
// Setup's requests load synchronously (flags 1), so loose files work without an archive.
//
// Motion banks are fields too (<motion bank= body= coat=>: the banks the base's setup loads). The game's shared code
// plays motions by fixed numbers (walk 1, run 2 / 3 ...), so <remap from= to=> plays another of the character's
// motions in their place: on the class's body and coats only, at uModel::setMotionEx's block lookup, so the number the
// game asked for stays in the motion controller for the game's own checks (sdk/PlayerClasses applies them). Files
// loaded after setup (effects, shells, run-time banks) aren't redirected.
#include <cstdint>
#include <string>
#include <vector>

namespace character_files {

struct Redirect {
    std::string cls;    // resource class ("rModel")
    std::string from;   // the base's path, as setup requests it
    std::string to;     // the character's path
    std::string field;  // "model.body", for the log
};

struct Remap {
    uint16_t from;   // the motion number the game plays (bank << 8 | block)
    uint16_t to;     // the character's motion played instead
};

// <weapon model= sheath= hand_joint= sheath_joint=>: an own-object character's sword (sdk/OwnObject attaches them): the
// sheath on joint sheath_joint, the blade in the sheath (at its root) or on hand_joint, as the class sets it. Joint numbers.
struct Weapon {
    std::string model;
    std::string sheath;
    int hand_joint = -1;
    int sheath_joint = -1;
    uint32_t blade_hide = 0;   // blade_hide=: parts (uModel::mPartsDisp[0] bits) hidden on the blade (SE Yamato: 0x4)
};

// <shells col= atk=>: the collision shapes and attack data its shells hit with (sdk/PlayerShells; SE's per-character
// mpShellColData / mpShellAtkData, e.g. Collision\pl030Shl)
struct Shells {
    std::string col;
    std::string atk;
};

// <weapons><weapon id= class= [long="true"] [start="true"] [pose="true"]/>...</weapons>: an own-object character's
// weapons as real game weapons (sdk/PlayerWeapons): a plugin weapon class each, in file order on the short / long change
// lists; `start` = the one held at setup (else the first); `pose` (a long weapon) = mIsPose, the lock-on stance. Ids
// outside Dante's 0-9 (SE Vergil: 10 Yamato, 11 Beowulf, 12 Force Edge, 13 the summoned-sword dummy).
struct WeaponDef {
    int id = -1;
    std::string cls;
    bool long_weapon = false;
    bool start = false;
    bool pose = false;
};

// <dt form= body= head= coat= [coat_joints=] [hide="hair"] [face_parts=] [collision=]><chain path=/>...</dt>: an
// own-object character's Devil Trigger forms (sdk/OwnObject set_form; SE Vergil: 1 = pl032 with Yamato / Force Edge,
// 2 = pl033 with Beowulf). The body / head / coat models replace the human ones on the same objects; coat_joints = the
// body joints the coat's joints 0, 1 ... follow (default the human coat's 2 3 5 6 200 9 10 204); face_parts = parts per
// face on the head (the human head has 5); hide="hair" hides the hair in that form; the chains (at most 6) and their
// collision replace the coat's, or keep the human coat's when there are none.
struct DevilForm {
    int form = 0;                      // 1 and up
    std::string body, head, coat, collision;
    std::string clone_body, clone_head, clone_coat;   // a clone's models in this form (clone_body= ...), "" = the same
    std::vector<std::string> chains;
    std::vector<int> coat_joints;      // empty = the human coat's
    int face_parts = 0;                // 0 = the human head's (5)
    bool hide_hair = false;
};

// <clone body= head= hair= coat= weapon= sheath=>: the models a clone of the character (sdk/Clones) loads instead of its
// own (SE Vergil's rim-glow afterimage set, uPlayerVergilVision: pl030_v ..., wp042_v / _v_01); "" = the same.
struct CloneModels {
    std::string body, head, hair, coat, weapon, sheath;
};

struct Files {
    std::string path;                  // the file read, empty = none
    std::vector<Redirect> redirects;
    std::vector<Remap> remaps;
    Weapon weapon;
    Shells shells;
    std::vector<WeaponDef> weapons;
    std::vector<DevilForm> devil;
    CloneModels clone;
    // <buttons unused="8 9 10 11">: the binding slots (pad and keyboard index, sdk/Bindings) the character has no use
    // for, cleared in the defaults it takes from its base's set (SE Vergil: the style switches)
    std::vector<int> buttons_unused;
    // <buttons><slot index= label=/>: a stock row of the key-config pages renamed for the character (the same slot numbers
    // as unused=), drawn as text instead of the game's label art (Ryu: Melee = "Light Attack", Devil Trigger = "Guard")
    struct SlotLabel {
        int slot = -1;
        std::string label;
    };
    std::vector<SlotLabel> button_labels;
    // <buttons><action id= label= pad= key= with=/>: the character's own actions, bindable like the game's (sdk/Bindings
    // R2): pad = a pad button mask (sSave mActBtn's bits), key = a Windows key code or one character ("1"), with = the
    // game actions that must be held too (melee gun jump taunt lockon target dt change_melee change_gun style grab,
    // joined by +), so a chord follows those actions' own bindings; bind="false" = fixed on its defaults and left off the
    // key-config pages (Ryu's bow aim view on R3, shared with change target); pad_else / key_else = what to default to
    // instead, in order, when the character's own set already has pad / key on another action ("0x800 0x400", "E Q")
    struct ButtonAction {
        std::string id, label, with;
        uint32_t pad = 0, key = 0;
        std::vector<uint32_t> pad_else, key_else;
        bool bindable = true;
    };
    std::vector<ButtonAction> button_actions;
    // <cockpit hide="hp dt style pandora guard weapons goldorb"><unit layout= anm= texture=/>...</cockpit>: the character's
    // own HUD on Dante's cockpit (sdk/Cockpits): the listed pieces of Dante's cockpit don't run, and its units (a sprite
    // layout .sprmap, its frames .anm and its texture each, game paths) are drawn with the cockpit, driven by its plugin
    struct CockpitUnit {
        std::string layout, anm, texture;
    };
    struct Cockpit {
        bool present = false;
        std::vector<std::string> hide;
        std::vector<CockpitUnit> units;
    };
    Cockpit cockpit;
    // <attack file= entry= blown_y_rate=>: SE's launch-speed rate of its .atk entries (sdk/BlownRate)
    struct AttackRate {
        std::string file;   // game path without extension
        int entry = 0;
        float rate = 1.0f;
    };
    std::vector<AttackRate> attack_rates;
    // <menu portrait=>: the game's character prompt (sdk/CharacterPrompt) shows this full-screen texture (a game path,
    // as the Mission Menu's id\mm\mm_d01_NOMIP_BM) for the character; "" = its base's
    std::string menu_portrait;
};

// Reads nativePC\character\<name>.xml for a character on `base` (player_types::kNero / kDante). No file = no redirects
// (true). A file that can't be used logs why and gives no redirects (false). Only reads: `apply` puts it in force.
bool load(const char* name, int base, Files& out);

// Puts what a loaded file sets outside the class in force, when a player of the class is built: its attack rates
// (those of `previous`, the room before's, go back to the game's own first) and, for netplay's comparison, the files
// it names (sdk/LoadedFiles).
void apply(const Files& files, const Files& previous);

// The path of a field for a character with an own object (sdk/OwnObject loads them itself): the character file's,
// else its base's (Dante's when `dante`); "" = none. Fields as the redirects name them: "model.body", "sound.mtn",
// "sound_dt.attr", "params.jump", "collision.atk", "chartbl.path", "coat_chains.collision", "coat_chains.chain[2]",
// "motion[3].body", "motion[3].coat".
std::string path_of(const Files& f, const std::string& field, bool dante);

// Between begin and end (one setup on the game thread), requests of a redirect's `from` load its `to`.
void begin(const Files* files);
void end();

// The sResource::create hook; true when it's in.
bool install();

} // namespace character_files
