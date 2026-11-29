#pragma once
// session_settings - the host's mod settings for an online session (Vibed\Coop\online.md "Settings").
//
// Every machine of a rollback session simulates every player, so every setting the simulation reads has to be the same
// on all of them. The host's travel with the lobby (lobby::Blob::Settings): each mod's on_config_save, one section per
// mod, without the mods and keys each player keeps their own (what only changes what that player sees or hears, or this
// machine's window, devices, tools and network: kOwnMods / kOwnKeys in the .cpp). A guest plays by them: each mod whose
// values differ takes the host's through its own on_config_load, as the debug server's `mods` tool sets them. Its own
// values come back when it leaves (restore), and Save Config writes its own values of them (keep_own), so the host's never
// reach its .cfg. Key and button settings are the host's too: a mod that reads a button from the input record has to read
// the same one on every machine. Settings change between runs only: during a run played together the host's settings are
// fixed on every machine (the GUI draws those mods disabled), except the variables mods register with sdk/HostRules.
#include <cstdint>
#include <string>
#include <vector>

class Mod;
namespace utility { class Config; }

namespace session_settings {

std::string host_text();   // the host: its settings for the session, as text ("" before the mods are set up)

struct Report {
    std::vector<std::string> changed;   // the mods that took the host's values
    std::vector<std::string> refused;   // "mod: key" whose value the mod didn't take (it kept another)
};
// A guest: play by the host's text (this machine's own values kept the first time). false: the text didn't parse.
bool apply(const std::string& text, Report& report);
void restore();                          // a guest leaving: its own values back
bool borrowed();                         // a guest plays by the host's settings
void keep_own(utility::Config& cfg);     // Save Config: a guest's own values in place of the host's
std::vector<std::string> differences(const std::string& before, const std::string& after);   // "mod: key" that differ

// The lobby, every frame: open, this machine hosts, a run played together (or a session) is going.
void set_state(bool lobby_open, bool host, bool run);
bool own_mod(const std::string& name);   // every player keeps their own settings of this mod
bool fixed(Mod* mod);                    // the GUI: the mod's settings can't change now
void draw_notice();                      // the trainer window's top: why controls are greyed

bool enabled();                          // test switch DMC4_NO_HOST_SETTINGS turns it off
void apply_test_switch();                // test switch DMC4_TEST_OWN_SETTING=<key>=<value>[;...]: this machine's own differ

} // namespace session_settings
