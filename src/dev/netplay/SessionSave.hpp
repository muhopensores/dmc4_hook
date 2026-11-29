#pragma once
// session_save - the host's save data for an online session's gameplay.
//
// Each machine used to build every player from its own save: Dante's style and equipped weapons (one machine started
// the host's Dante on style 3 and sword 6, the host on 0 and 4), Nero's, the orbs, the options the simulation reads. The
// same inputs then made different moves on each machine. The gameplay part of the host's sSave ([+0x20, +0x2D0): the
// common data, options, Dante's and Nero's) travels with the lobby (lobby::Blob::Save) and every other machine plays the
// session with it; its own comes back when it leaves. Saving never writes the host's: sSave::getData (0x49F8F0, what
// sPCSave::save serializes) runs with this machine's own block in place, the session's put back after.
#include <cstdint>
#include <string>

namespace session_save {

bool install();                         // the getData hook (once)
std::string own_text();                 // this machine's block, as hex (the host sends it)
bool apply(const std::string& text);    // a guest: the host's block, before the stage loads; false if it doesn't fit
void restore();                         // this machine's own back (leaving)
bool borrowed();                        // the host's is in place
// A session's first save (before any tick): the orb count the game keeps in sMediator (+0x114) from the save in use
// (sSave +0x20). It was copied from this machine's own save before the session took the host's, so frame 0 differed.
void sync_mediator();
// A guest's pad buttons in its own layout as the host's: the buttons each action is bound to here (this machine's save)
// become the ones the host's save binds it to, so every machine maps the same bits to the same actions and each player
// keeps their own layout. Unbound here and bound by the host: dropped; bound by neither: as they are. Unchanged while
// this machine plays with its own save. nero: the player's character's bindings (uPlayer::mPlayerID 1).
uint32_t to_host_layout(uint32_t buttons, bool nero);

} // namespace session_save
