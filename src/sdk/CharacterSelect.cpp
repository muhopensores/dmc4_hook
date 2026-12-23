#include "CharacterSelect.hpp"
#include "PlayerTypes.hpp"
#include "FrameHooks.hpp"
#include "CharacterPrompt.hpp"
#include "../utility/Config.hpp"
#include <cstdlib>
#include <cstring>
#include <string>

namespace character_select {
namespace {

std::string g_saved;      // the player's pick (saved)
std::string g_session;    // a pick for this run only (env, netplay), over the saved one; "" = none
bool g_session_set = false;
bool g_env_pick = false;   // DMC4_PLAYER1 / DMC4_VERGIL_PLAYER1 set: a test run's pick, which nothing replaces
bool g_installed = false;

const std::string& in_force() { return g_session_set ? g_session : g_saved; }

// a_base: Nero / Dante count (a session's pick: netplay's Bloody Palace pins every machine's player 1 to the host's
// base, PlayerTypes.hpp); the player's own saved pick of a base means the game's own choice
int resolve(const std::string& name, bool a_base) {
    if (name.empty()) return -1;
    const int character = player_types::find(name.c_str());
    if (!a_base && (character == player_types::kNero || character == player_types::kDante)) return -1;
    return character;
}
int resolve_in_force() { return g_session_set ? resolve(g_session, true) : resolve(g_saved, false); }

// set_player1 requests the character's archive at once, so it runs on the game thread once the game runs (FRAME_END),
// not from the config load at start-up (an archive requested that early never came in: the game's choice ran)
bool g_dirty = true;
void apply() { g_dirty = true; }
void on_frame(void*) {
    if (!g_dirty) return;
    g_dirty = false;
    player_types::set_player1(resolve_in_force());
}

void on_registered(int character) {
    if (character != player_types::kNero && character != player_types::kDante) character_prompt::install();
    apply();
}

} // namespace

void install() {
    if (g_installed) return;
    g_installed = true;
    if (const char* name = std::getenv("DMC4_PLAYER1"); name && *name) {
        g_session = name;
        g_session_set = true;
        g_env_pick = true;
    } else if (const char* vergil = std::getenv("DMC4_VERGIL_PLAYER1"); vergil && std::strcmp(vergil, "1") == 0) {
        g_session = "Vergil";
        g_session_set = true;
        g_env_pick = true;
    }
    player_types::on_added(&on_registered);
    if (frame_hooks::install()) frame_hooks::add(frame_hooks::FRAME_END, &on_frame, nullptr, "CharacterSelect");
    apply();
}

void set_player1(const char* name, bool keep) {
    // (a test run's pick stays: the drivers tap A through the mission menu's character prompt, whose decide set the
    // entry under its cursor and once started a Ryu run as Vergil, 2026-12-23)
    if (g_env_pick) return;
    const std::string pick = name ? name : "";
    if (keep) {
        g_saved = pick;
        g_session.clear();
        g_session_set = false;
    } else {
        g_session = pick;
        g_session_set = true;
    }
    apply();
}

void end_session() {
    if (!g_session_set) return;
    g_session.clear();
    g_session_set = false;
    apply();
}

const char* player1() { return in_force().c_str(); }
int player1_character() { return resolve_in_force(); }

void load(const utility::Config& cfg) {
    g_saved = cfg.get("character_p1").value_or("");
    apply();
}

void save(utility::Config& cfg) { cfg.set("character_p1", g_saved); }

} // namespace character_select
