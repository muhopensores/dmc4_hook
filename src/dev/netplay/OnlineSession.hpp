#pragma once
// The online session component: GekkoNet join/host state and its settings load/save.
#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>
#include "dev/netplay/NetplayRuntime.hpp"
#include "dev/netplay/Lobby.hpp"

// online state (the globals the old file kept beside the component)
extern int g_local_control;
extern bool g_menu_paused;
extern bool g_host_gone;
extern bool g_to_mission_menu;
extern bool g_rules_fixed;

int online_control();
bool online_rules_fixed();
void online_back_to_menu();

struct OnlineComponent : NetplayComponent {
    enum class LeaveKind { Stay, Menu };

    struct GekkoPlayer {
        int handle { 0 };
        uint16_t port { 0 };
        uint8_t local_delay { 2 };
        bool is_local { false };

        char address_cstr[MAX_PATH] { "127.0.0.1" };
    };

    int num_players = 2;
    uint8_t prediction_window = 12; // NOTE(deep): bumped from 8 to 12 to get roughly 200ms worth rollbackiness

    // The control number the human on this machine plays. GekkoNet player i == coop control
    // number i: actors are added in control order, so handle == control == the input block
    // index inside GekkoAdvanceEvent::inputs.
    int local_control = 0;
    bool keyboard_owner_saved = false;
    int saved_keyboard_owner = -1;

    GekkoSession* session = nullptr;
    GekkoPlayer peers[MAX_PLAYERS] = {};

    // readout for draw_ui, updated in move()
    float frames_ahead = 0.0f;
    float ahead_average = 0.0f;   // frames_ahead, averaged (the time sync)
    int wait_cooldown = 0;
    int avg_ping_ms = 0;
    // The input delay from the ping (update_auto_delay); off (dev builds' Advanced): the Local delay typed there
    bool auto_delay = true;
    bool demo_record = false;   // Advanced: record this machine's inputs online
    int auto_delay_lower_frames = 0;
    int auto_delay_frames = 0;    // presented frames of this session (its first second's ping is the sync's, skipped)
    int auto_delay_cooldown = 0;  // frames before the next raise
    int auto_delay_raise_frames = 0;
    int auto_delay_next_session = -1;   // a lower delay the ping allows, for the next session to start with (-1: none)
    uint32_t local_prev_on = 0;   // this controller's buttons at the last input taken (the presses and releases)

    // Set by the Connect button; the GekkoNet session itself only starts at the next stage
    // load (on_stage_start). A session running in the main menu saves menu states and
    // rollbacks across the stage transition, which is pure desync spam.
    bool connect_requested = false;
    // Deferred to on_frame: on_config_load runs while ModFramework is still constructing, so
    // g_framework (and the mods list get_coop_mod walks) is not usable yet. The first frame
    // is safe and precedes any stage load, so Coop::on_stage_start sees the right player_num.
    bool coop_prep_pending = false;
    bool lobby_pending = false;   // armed from the command line: the lobby opens at the first frame
    // What Connect opens: the panel's Host or Join (the host hands out the players), or Fixed (-netplay -plN: every
    // address given). The panel's choices are kept in the cfg; a command line's never are.
    lobby::Kind lobby_kind = lobby::Kind::Host;
    char join_address[64] = "127.0.0.1:7000";   // Join: the host's "ip:port"
    uint16_t host_port = 7000;                   // Host: the port the others join on
    bool armed_by_command_line = false;
    uint32_t roster_seen = 0;
    // -host -players <n> (test runs): the host starts the command line's stage for everyone once n players wait in the
    // Mission Menu
    int auto_start_players = 0;
    bool auto_started = false;
    int auto_start_character = -1;   // the menu's character from -character; -1: the start picker's
    // The code check (session_check): what differs from each guest's code (the host), or from the host's (a guest).
    // Index 0 on a guest is the host. Shown and logged; the host's Start waits only for every guest's list.
    struct CodeCheck {
        bool known = false;
        std::string seen;                 // the text compared last
        std::vector<std::string> differs;
    };
    CodeCheck code_check[lobby::kMaxPlayers];
    // The loose data files each machine's game loaded (sdk/LoadedFiles, Blob::Files): every machine sends its own and the
    // others' paths as its disk has them, and checks theirs against its disk. Detection only: shown and logged.
    struct FileCheck {
        bool known = false;
        std::vector<std::string> differs;
    };
    FileCheck file_check[lobby::kMaxPlayers];
    std::string files_sent;
    int files_refresh = 0;
    // The host's settings (session_settings): the host's text's hash (the host), the one in force here (a guest)
    uint32_t settings_hash = 0;
    std::string settings_sent;   // the host: the text sent last
    int settings_refresh = 0;    // the host: frames to the next look at its settings
    // a machine other than the host plays by the host's rules while the lobby is open; its own come back at Leave
    struct SavedRules {
        uint8_t rules = 0;        // lobby::kStart* bits
        int character[MAX_PLAYERS] = {};
    };
    SavedRules saved_rules{};
    bool rules_saved = false;
    // the host's start picker
    int start_kind = 1;        // 0 mission, 1 Bloody Palace
    int start_mission = 1;
    int start_floor = 1;
    int start_difficulty = 3;
    int start_character = 0;   // into draw_start_picker's characters / character_values
    std::string start_pick;    // player 1 as a registered character beyond the bases (a plugin's), by name; "" = above
    uint16_t start_id = 0;
    bool peer_was_connected[lobby::kMaxPlayers] = {};   // the lobby log's connect / left lines
    // The start in force (Host / Join): a session starts only on the stage that start launched (the Mission Menu took
    // it: ArcadeMode::launches_taken past launch_mark), and the run is over once the players are back in the Mission
    // Menu after it (run_started): a stage someone starts alone afterwards is single player.
    lobby::Start last_start{};
    // From a start until its run is over (back in the Mission Menu, or leaving): every player's character as the start
    // carried them, on every machine; the panels' and the hellos' changes wait for the next start. A switch made during a
    // stage transition reached each machine at another time, and one spawned the other character.
    bool run_locked = false;
    int locked_pick = -1;   // this machine's character picked in the panel during a locked run (-1: none)
    uint32_t launch_mark = 0;
    bool run_started = false;
    // a guest: when the lobby lost the host (its own 2 s timeout); gone for good kHostGoneMs later
    uint64_t host_lost_at = 0;

    void check_host_gone();

    OnlineComponent();
    void load_settings();
    void save_settings();
    GekkoPlayer& get_local_player();
    void start_session(uint8_t session_players, uint8_t session_prediction_window) override;
    void end_session() override;
    void before_move(sDevil4Main* main) override;
    void move(sDevil4Main* main) override;
    void after_move(sDevil4Main* main) override;
    void on_frame() override;
    void update_auto_delay();
    bool session_wanted() const;
    void check_start_character() const;
    void on_stage_start() override;
    void on_stage_end() override;
    void arm_from_command_line();
    void draw_ui() override;
    void check_code();
    void check_files();
    bool files_known() const;
    bool code_known() const;
    void refresh_host_settings();
    void take_host_settings();
    bool settings_ok() const;
    void draw_code_check();
    void take_roster();
    void sync_player_count();
    void draw_start_picker();
    std::vector<std::string> character_problems() const;
    bool open_lobby();
    bool start_for_everyone();
    void do_start(const lobby::Start& s);
    void test_restart();
    void leave(LeaveKind kind = LeaveKind::Stay);
    void lobby_frame();
    static void set_pvp_rules(uint8_t rules);
    GekkoSession* get_session() override;

  private:
    void prepare_coop();
};
