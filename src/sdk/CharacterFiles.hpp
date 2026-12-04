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
// Motion banks aren't fields yet: the base's state code plays them by bank and index (they follow with the
// character's moves, V3). Files loaded after setup (effects, shells) aren't redirected.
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

struct Files {
    std::string path;                  // the file read, empty = none
    std::vector<Redirect> redirects;
};

// Reads nativePC\character\<name>.xml for a character on `base` (player_types::kNero / kDante). No file = no redirects
// (true). A file that can't be used logs why and gives no redirects (false).
bool load(const char* name, int base, Files& out);

// Between begin and end (one setup on the game thread), requests of a redirect's `from` load its `to`.
void begin(const Files* files);
void end();

// The sResource::create hook; true when it's in.
bool install();

} // namespace character_files
