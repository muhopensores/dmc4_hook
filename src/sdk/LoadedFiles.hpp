#pragma once
// loaded_files - the loose data files this game has read that decide what the simulation does (Vibed\Coop\online.md
// "Files and modded stages", detection only: nothing is sent or downloaded). Noted by path: the game's resources found
// under nativePC (LoadOrder's lookup, whichever copy the game then takes) and the files mods read themselves (the motion
// registry's LMTs, the MoveDef and ModelExtension lists). Online, every machine sends its list (lobby::Blob::Files) and
// looks the other's paths up on its own disk: a file one machine plays with and another lacks, or has with other
// contents, makes their games differ. Only what changes the simulation is noted (collision, schedulers, placements,
// attack and defence tables, motions, cancel scripts, chains, parameter tables, the mods' lists); models, textures,
// effects and sounds may differ.
#include <cstdint>
#include <string>
#include <vector>

namespace loaded_files {

void note(const std::string& path);   // a file in the game folder ("nativePC\\scr\\st705\\sdl\\st705.sdl"); any thread
uint32_t serial();                    // changes whenever a new path is noted

// "<size> <hash> <path>" a line, sorted: the noted files and `also` (another machine's paths) as this disk has them,
// "- <path>" for one it lacks. Hashes are kept per path, size and write time, so only new or changed files are read.
std::string text(const std::vector<std::string>& also = {});
std::vector<std::string> paths(const std::string& text);   // the paths a text names

// Another machine's text against this disk: "<path> (missing on <them>)", "<path> (missing here)", "<path> (differs)".
std::vector<std::string> differences(const std::string& theirs, const char* them);

} // namespace loaded_files
