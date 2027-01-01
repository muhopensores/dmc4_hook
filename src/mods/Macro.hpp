#pragma once

#include <string>
#include <vector>

#include "../mod.hpp"
#include "../sdk/Pad.hpp"
#include "MacroHookActions.hpp"

class uPlayer_old;

constexpr uint32_t MACRO_CHARACTER_ROLE_COUNT = 2;
constexpr uint32_t MACRO_ACTION_SLOT_COUNT = 13;
constexpr uint32_t MACRO_CHARACTER_NERO = 0;
constexpr uint32_t MACRO_CHARACTER_DANTE = 1;
constexpr uint32_t MACRO_CHARACTER_INVALID = 0xFFFFFFFFu;

// MacroFrame::wait_condition (WAIT_UNTIL lines) and wait_compare.
constexpr uint32_t MACRO_WAIT_NONE = 0;
constexpr uint32_t MACRO_WAIT_ENEMY_STEP = 1;
constexpr uint32_t MACRO_WAIT_GROUNDED = 2;
constexpr uint32_t MACRO_WAIT_AIRBORNE = 3;
constexpr uint32_t MACRO_WAIT_STYLE = 4;
constexpr uint32_t MACRO_WAIT_CAN_EXCEED = 5;
constexpr uint32_t MACRO_WAIT_HITSTOP = 6;
constexpr uint32_t MACRO_WAIT_LOCKED_ON = 7;
constexpr uint32_t MACRO_WAIT_HIT_CONFIRMED = 8;
constexpr uint32_t MACRO_WAIT_ANIM_FRAME = 9;
constexpr uint32_t MACRO_WAIT_MOVEID2 = 10;
constexpr uint32_t MACRO_WAIT_MOVEID2_CHANGED = 11;
constexpr uint32_t MACRO_WAIT_FRAME_REACHED_MAX = 12;
constexpr uint32_t MACRO_WAIT_COMPARE_EQ = 1;
constexpr uint32_t MACRO_WAIT_COMPARE_NE = 2;
constexpr uint32_t MACRO_WAIT_COMPARE_GT = 3;
constexpr uint32_t MACRO_WAIT_COMPARE_GTE = 4;
constexpr uint32_t MACRO_WAIT_COMPARE_LT = 5;
constexpr uint32_t MACRO_WAIT_COMPARE_LTE = 6;

struct MacroFrame {
    macro_hook::Command hook_command{};
    uint32_t buttons = 0;
    uint32_t global_buttons = 0;
    uint32_t actions = 0;
    short left_x = 0;
    short left_y = 0;
    bool has_left_analog = false;
    short right_x = 0;
    short right_y = 0;
    bool has_right_analog = false;
    bool screen_pause = false;
    bool screen_resume = false;
    bool screen_pause_toggle = false;
    bool character_switch = false;
    bool one_hit_kill_set = false;
    bool one_hit_kill_value = false;
    bool one_hit_kill_toggle = false;
    uint32_t wait_condition = 0;
    int wait_arg = 0;
    uint32_t wait_compare = 0;
    float wait_value = 0.0f;
    uint32_t wait_value_u32 = 0;
    uint32_t wait_initial_u32 = 0;
    bool wait_initial_valid = false;
    uint32_t wait_max_ticks = 0;
    uint32_t wait_elapsed_ticks = 0;
    uint32_t source_line_index = 0xFFFFFFFFu;
};

struct MacroSourceLine {
    uint32_t line_number = 0;
    std::string text{};
};

struct MacroClip {
    std::string name{};
    std::vector<uint32_t> hotkey_binds{};
    uint32_t gamepad_hotkey_button = 0;
    std::vector<MacroFrame> frames{};
    std::vector<MacroSourceLine> source_lines{};
    uint32_t character_role = MACRO_CHARACTER_INVALID;
    bool switch_character_mode = false;
    bool uses_hook_commands = false;
    uint32_t header_line = 0;
    std::vector<std::string> directives{};   // the text after each BOSS line (BossDante's clip conditions); playback ignores them
};

class Macro : public Mod {
public:
    using PadUpdateFallback = bool(__stdcall*)(cPeripheral* peripheral);

    Macro() = default;
    std::string get_mod_name() override { return "Macro"; };

    static bool mod_enabled;
    static bool playback_enabled;
    static bool input_active;
    static uint32_t last_buttons[4];
    static uint32_t playback_frame_index;
    static uint32_t clear_input_frames;
    static uint32_t restart_vkey;
    static uint32_t stop_vkey;
    static uint32_t capture_snapshot_vkey;
    static uint32_t load_snapshot_vkey;
    static uint32_t load_snapshot_play_vkey;
    static uint32_t snapshot_play_delay_ticks;
    static uint32_t setup_play_delay_ticks;
    static uint32_t action_button_map[MACRO_CHARACTER_ROLE_COUNT][MACRO_ACTION_SLOT_COUNT];
    static uint32_t gamepad_hotkey_buttons[7];
    static bool gamepad_hotkeys_enabled;
    static bool playback_overlay_enabled;
    static uint32_t playback_slot;
    static uint32_t selected_clip_index;
    static uint32_t loaded_clip_index;
    static uint32_t playback_character_role;
    static bool playback_switch_character_mode;
    static uint32_t playback_current_frame_index;
    static bool screen_pause_active;
    static bool screen_pause_restore_valid;
    static float screen_pause_restore_speed;
    static uint32_t screen_pause_request_count;
    static uint32_t screen_pause_fail_count;
    static char playback_path[260];
    static char loaded_playback_path[260];
    static char playback_status[256];
    static std::vector<MacroClip> playback_clips;
    static std::vector<MacroFrame> playback_frames;
    static std::vector<MacroSourceLine> playback_source_lines;
    static uintptr_t player_pad_jmp_ret;

    static bool __stdcall dispatch_player_pad_update(cPeripheral* peripheral);
    static void __stdcall on_pad_update_tick(cPeripheral* peripheral);
    static void __stdcall on_player_pad_update(cPeripheral* peripheral);
    static void set_pad_update_fallback(PadUpdateFallback fallback);

    // A Macro file's clips, for other mods (BossDante's clip library): the same parser as playback, nothing loaded into
    // playback. `path` is absolute or relative to the game folder.
    static bool parse_clip_file(const std::string& path, std::vector<MacroClip>& clips, std::string& error);
    // The pad buttons a frame holds: its own buttons and its actions through the action button map of `role`.
    static uint32_t frame_pad_buttons(const MacroFrame& frame, uint32_t role);

    std::optional<std::string> on_initialize() override;
    void on_frame(fmilliseconds& dt) override;
    void on_gui_frame(int display) override;
    void on_config_load(const utility::Config& cfg) override;
    void on_config_save(utility::Config& cfg) override;
    void on_update_input(utility::Input& input) override;
    void on_stage_start() override;
    void on_stage_end() override;
    bool on_message(HWND wnd, UINT message, WPARAM w_param, LPARAM l_param) override;

    static void prepare_for_external_transition();

private:
    std::unique_ptr<FunctionHook> player_pad_hook;

    static void write_test_input(cPeripheral* peripheral, uint32_t player_index);
    static void reset_input_state();
    static bool load_playback_file();
    static bool reload_playback_file();
    static void restart_playback();
    static void restart_playback_clip(uint32_t clip_index);
    static bool load_snapshot_then_play();
    static uint32_t load_position_snapshot_or_queue_character_switch(uint32_t play_after_load_clip_index);
    static bool load_macro_setup(bool play_after_load);
    static uint32_t begin_macro_setup_load(uint32_t play_after_load_clip_index);
    static void queue_playback_after_loaded(uint32_t clip_index, bool setup_source);
    static void clear_snapshot_play_delay();
    static void tick_playback_delay();
    static void tick_snapshot_character_switch();
    static void tick_macro_setup_load();
    static void stop_all_input();
    static void update_input_active();
    static void check_auto_reload_file();
    static std::string resolve_playback_path();
    static void handle_hotkey_actions(
        bool restart_pressed,
        bool stop_pressed,
        bool capture_snapshot_pressed,
        bool load_snapshot_pressed,
        bool load_snapshot_play_pressed,
        bool load_setup_pressed,
        bool load_setup_play_pressed);
    static void poll_raw_keyboard(bool trigger_actions);
    static void poll_gamepad_hotkeys(cPeripheral* peripheral, bool trigger_actions);
    void check_hotkeys();
};
