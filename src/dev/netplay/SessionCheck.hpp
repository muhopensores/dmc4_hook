#pragma once
// session_check - what every machine of an online session should have the same (Vibed\Coop\online.md "Mods and
// settings"). The code: the game exe (its sections: the 4 GB patch doesn't count), dmc4_hook.dll and each running plugin
// DLL, by content hash, never by version (players build their own DLLs, so everyone needs the same files). The lobby sends each machine's list to the host and the host's to every guest
// (lobby::Blob::Code); a difference is shown in the lobby and logged, and the stage still starts, except for the DLL
// of a plugin whose character is in the session (OnlineComponent::character_problems holds the host's Start).
#include <string>
#include <vector>

namespace session_check {

// "dll <hash>", "exe <hash>", "plugin <file> <hash>" lines, sorted; the files are hashed once (they don't change while
// the game runs)
const std::string& code_text();

// What differs between this machine's list and another's, by name ("dmc4_hook.dll", "plugin X.dll (only on player 2)").
// `them` names the other machine in the text ("player 2", "the host").
std::vector<std::string> differences(const std::string& mine, const std::string& theirs, const char* them);

} // namespace session_check
