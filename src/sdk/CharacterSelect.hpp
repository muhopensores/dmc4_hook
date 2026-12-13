#pragma once
// character_select - who player 1 is: the player's pick of a registered character, kept by NAME (player_types::find
// takes a name or file prefix), so it means the same character whatever order plugins load in and on every machine.
// "" = the game's own choice (Nero or Dante, as the mission or the Mission Menu says); the base characters aren't
// picks, only the characters added to the registry are (Vergil). apply() hands the pick to player_types::set_player1,
// and runs again whenever a character registers (a pick of a plugin character resolves once its plugin is in), at the
// next game frame (FRAME_END: its archive is requested then, not at start-up).
//
// Who sets it: the game's Mission Menu character prompt (sdk/CharacterPrompt), the Plugins panel, netplay's starts
// (for the session). One owner: nothing else should call player_types::set_player1.
// Saved in dmc4_hook.cfg as character_p1. DMC4_PLAYER1=<name> (test runs; DMC4_VERGIL_PLAYER1=1 means "Vergil")
// overrides it for the run without being saved.
namespace utility { class Config; }

namespace character_select {

void install();                                    // once (the Plugins mod): the env, the registry's listener
// keep = the player's own pick (saved; ends a session pick); keep = false = a pick for this run / session over it
// (netplay, the env), where "Nero" / "Dante" pin that base (a saved "Nero" / "Dante" means the game's own choice).
// "" / nullptr = the game's own choice
void set_player1(const char* name, bool keep = true);
void end_session();                                // drop the session pick: the saved one again
const char* player1();                             // the pick in force, "" = none
int player1_character();                           // the pick resolved, -1 = none or not registered (yet)
void load(const utility::Config& cfg);
void save(utility::Config& cfg);

} // namespace character_select
