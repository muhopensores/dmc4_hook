#include "Macro.hpp"
#include "MacroCamera.hpp"
#include "MacroRequirements.hpp"
#include "MacroResources.hpp"
#include "MacroTraining.hpp"
#include "Quicksilver.hpp"
#include "TauntSelect.hpp"
#include "sdk/FrameHooks.hpp"
#include "sdk/Players.hpp"
#include "AreaJump.hpp"
#include "CharSwitcher.hpp"
#include "EnemySpawn.hpp"
#include "../sdk/EnemyStep.hpp"
#include "EnemyTracker.hpp"
#include "HealthSettings.hpp"
#include "WorkRate.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>

#include "../sdk/Devil4.hpp"
#include "../sdk/aGame.hpp"
#include "../sdk/sArea.hpp"
#include "../sdk/sMediator.hpp"
#include "../sdk/sRender.hpp"
#include "../sdk/sWorkRate.hpp"
#include "../sdk/uDamage.hpp"
#include "../sdk/uEnemy.hpp"
#include "../sdk/uPlayer.hpp"
#include "../utility/MessageDisplay.hpp"
#include "../utility/String.hpp"
#include "../utility/Timer.hpp"

namespace {
constexpr uint32_t MAX_PLAYBACK_FRAMES = 600000;
constexpr uint32_t INVALID_MACRO_SOURCE_LINE_INDEX = 0xFFFFFFFFu;
constexpr uint32_t INVALID_PLAYBACK_FRAME_INDEX = 0xFFFFFFFFu;
constexpr short ANALOG_MIN = -127;
constexpr short ANALOG_MAX = 127;
constexpr short ANALOG_WALK = 80;
constexpr uintptr_t S_DEVIL4_PAD_PTR = 0x00e559c4;
constexpr uintptr_t S_KEYBOARD_PTR = 0x00e559c0;
constexpr uintptr_t S_SAVE_PTR = 0x00e558c8;
constexpr uintptr_t UPDATE_ANALOG_INFO_CALL = 0x007b0250;
constexpr uint32_t MAX_ENEMY_CHAIN_SCAN = 128;
constexpr uint32_t PAD_BUTTON_L1 = 0x0100;
constexpr uint32_t PAD_BUTTON_R1 = 0x0200;
constexpr uint32_t PAD_BUTTON_L2 = 0x0400;
constexpr uint32_t PAD_BUTTON_R2 = 0x0800;
constexpr uint32_t PAD_BUTTON_SELECT = 0x0001;
constexpr uint32_t PAD_BUTTON_L3 = 0x0002;
constexpr uint32_t PAD_BUTTON_R3 = 0x0004;
constexpr uint32_t PAD_BUTTON_START = 0x0008;
constexpr uint32_t PAD_BUTTON_DPAD_UP = 0x0010;
constexpr uint32_t PAD_BUTTON_DPAD_RIGHT = 0x0020;
constexpr uint32_t PAD_BUTTON_DPAD_DOWN = 0x0040;
constexpr uint32_t PAD_BUTTON_DPAD_LEFT = 0x0080;
constexpr uint32_t PAD_BUTTON_Y = 0x1000;
constexpr uint32_t PAD_BUTTON_B = 0x2000;
constexpr uint32_t PAD_BUTTON_A = 0x4000;
constexpr uint32_t PAD_BUTTON_X = 0x8000;
constexpr uint32_t PAD_BUTTON_GLOBAL_ROUTE_MASK = PAD_BUTTON_L3 | PAD_BUTTON_R3;
enum MacroActionIndex : uint32_t {
    MACRO_ACTION_MELEE = 0,
    MACRO_ACTION_GUN,
    MACRO_ACTION_EXCEED,
    MACRO_ACTION_JUMP,
    MACRO_ACTION_BRINGER,
    MACRO_ACTION_STYLE_ACTION,
    MACRO_ACTION_DEVIL_TRIGGER,
    MACRO_ACTION_LOCK_ON,
    MACRO_ACTION_CHANGE_GUN,
    MACRO_ACTION_CHANGE_SWORD,
    MACRO_ACTION_TAUNT,
    MACRO_ACTION_CHANGE_TARGET,
    MACRO_ACTION_RESET_CAMERA,
    MACRO_ACTION_COUNT,
};
static_assert(MACRO_ACTION_COUNT == MACRO_ACTION_SLOT_COUNT);
constexpr uint32_t MACRO_ACTION_BIT(uint32_t action_index) {
    return 1u << action_index;
}
constexpr uint32_t DEFAULT_NERO_ACTION_BUTTON_MAP[MACRO_ACTION_COUNT] = {
    PAD_BUTTON_Y,
    PAD_BUTTON_X,
    PAD_BUTTON_L2,
    PAD_BUTTON_A,
    PAD_BUTTON_B,
    0,
    PAD_BUTTON_L1,
    PAD_BUTTON_R1,
    0,
    0,
    PAD_BUTTON_SELECT,
    PAD_BUTTON_L3,
    PAD_BUTTON_R3,
};
constexpr uint32_t DEFAULT_DANTE_ACTION_BUTTON_MAP[MACRO_ACTION_COUNT] = {
    PAD_BUTTON_Y,
    PAD_BUTTON_X,
    0,
    PAD_BUTTON_A,
    0,
    PAD_BUTTON_B,
    PAD_BUTTON_L1,
    PAD_BUTTON_R1,
    PAD_BUTTON_L2,
    PAD_BUTTON_R2,
    PAD_BUTTON_SELECT,
    PAD_BUTTON_L3,
    PAD_BUTTON_R3,
};
constexpr int DANTE_STYLE_RG = 3;
constexpr size_t PAD_PRESS_L1 = 8;
constexpr size_t PAD_PRESS_L2 = 9;
constexpr size_t PAD_PRESS_R1 = 10;
constexpr size_t PAD_PRESS_R2 = 11;
constexpr size_t PAD_PRESS_SELECT = 12;
constexpr size_t PAD_PRESS_L3 = 13;
constexpr size_t PAD_PRESS_R3 = 14;
constexpr uint32_t DEFAULT_RESTART_VKEY = VK_F10;
constexpr uint32_t DEFAULT_STOP_VKEY = VK_F11;
constexpr uint32_t DEFAULT_CAPTURE_SNAPSHOT_VKEY = VK_F7;
constexpr uint32_t DEFAULT_LOAD_SNAPSHOT_VKEY = VK_F8;
constexpr uint32_t DEFAULT_LOAD_SNAPSHOT_PLAY_VKEY = VK_F6;
constexpr uint32_t GAMEPAD_HOTKEY_ACTION_PLAY = 1 << 0;
constexpr uint32_t GAMEPAD_HOTKEY_ACTION_STOP = 1 << 1;
constexpr uint32_t GAMEPAD_HOTKEY_ACTION_CAPTURE_SNAPSHOT = 1 << 2;
constexpr uint32_t GAMEPAD_HOTKEY_ACTION_LOAD_SNAPSHOT = 1 << 3;
constexpr uint32_t GAMEPAD_HOTKEY_ACTION_LOAD_SNAPSHOT_PLAY = 1 << 4;
constexpr uint32_t GAMEPAD_HOTKEY_ACTION_LOAD_SETUP = 1 << 5;
constexpr uint32_t GAMEPAD_HOTKEY_ACTION_LOAD_SETUP_PLAY = 1 << 6;
constexpr uint32_t GAMEPAD_HOTKEY_COUNT = 7;
constexpr uint32_t PLAYBACK_SLOT_MAIN = 0;
constexpr uint32_t PLAYBACK_SLOT_CUSTOM = UINT32_MAX;
constexpr uint32_t INVALID_CLIP_INDEX = UINT32_MAX;
constexpr uint32_t DEFAULT_SNAPSHOT_PLAY_DELAY_TICKS = 30;
constexpr uint32_t DEFAULT_WAIT_UNTIL_TIMEOUT_TICKS = 120;
constexpr uint32_t MAX_SNAPSHOT_PLAY_DELAY_TICKS = 6000;
constexpr uint32_t SNAPSHOT_CHARACTER_SWITCH_TIMEOUT_TICKS = 120;
constexpr uint32_t SETUP_CHARACTER_SWITCH_TIMEOUT_TICKS = 240;
constexpr uint32_t SETUP_ROOM_LOAD_TIMEOUT_TICKS = 600;
constexpr uint32_t SETUP_ROOM_SETTLE_TICKS = 120;
constexpr uint32_t SETUP_ENEMY_SPAWN_TIMEOUT_TICKS = 240;
constexpr uint32_t SETUP_ENEMY_SETTLE_TICKS = 15;
constexpr uint32_t SNAPSHOT_LOAD_FAILED = 0;
constexpr uint32_t SNAPSHOT_LOAD_LOADED = 1;
constexpr uint32_t SNAPSHOT_LOAD_QUEUED = 2;
constexpr const char* DEFAULT_PLAYBACK_FILE = "macro.txt";
constexpr const char* CUSTOM_PLAYBACK_LABEL = "Custom";
constexpr uint32_t DEFAULT_GAMEPAD_HOTKEY_BUTTONS[GAMEPAD_HOTKEY_COUNT] = {
    PAD_BUTTON_A,
    PAD_BUTTON_B,
    PAD_BUTTON_X,
    PAD_BUTTON_Y,
    PAD_BUTTON_R1,
    PAD_BUTTON_L1,
    PAD_BUTTON_R2,
};
bool screen_pause_restore_hotkey_paused = false;

struct ParsedMacroInput {
    uint32_t buttons = 0;
    uint32_t global_buttons = 0;
    uint32_t actions = 0;
    bool move_up = false;
    bool move_down = false;
    bool move_left = false;
    bool move_right = false;
    bool walk_up = false;
    bool walk_down = false;
    bool walk_left = false;
    bool walk_right = false;
    bool camera_up = false;
    bool camera_down = false;
    bool camera_left = false;
    bool camera_right = false;
    bool screen_pause = false;
    bool screen_resume = false;
    bool screen_pause_toggle = false;
};

struct HeldMacroInput {
    uint32_t buttons = 0;
    uint32_t global_buttons = 0;
    uint32_t actions = 0;
    bool move_up = false;
    bool move_down = false;
    bool move_left = false;
    bool move_right = false;
    bool walk_up = false;
    bool walk_down = false;
    bool walk_left = false;
    bool walk_right = false;
    bool camera_up = false;
    bool camera_down = false;
    bool camera_left = false;
    bool camera_right = false;
    bool screen_pause = false;
    bool screen_resume = false;
    bool screen_pause_toggle = false;
};

struct BattleEnemySnapshot {
    uintptr_t ptr = 0;
    int id = -1;
    bool is_active = false;
    bool in_battle = false;
    int team = 0;
    Vector3f position{};
    Vector3f velocity{};
    Vector3f rotation{};
    bool dt = false;
    float dt_timer = 0.0f;
    float berial_fire = 0.0f;
    float berial_fire_timer = 0.0f;
    float gladius_timer = 0.0f;
    bool gladius_buried = false;
    float faust_cloak = 0.0f;
    float faust_cloak_timer = 0.0f;
    float blitz_electric = 0.0f;
    float blitz_electric_timer = 0.0f;
    float blitz_electric_suicide_timer = 0.0f;
    float angelo_shield = 0.0f;
    float credo_shield = 0.0f;
    float credo_shield_timer = 0.0f;
    float sanctus_shield_m11 = 0.0f;
    float sanctus_shield_timer_m11 = 0.0f;
    float sanctus_shield_m20 = 0.0f;
    float sanctus_shield_timer_m20 = 0.0f;
    bool damage_valid = false;
    float hp = 0.0f;
    float hp_max = 0.0f;
    float hp_taken = 0.0f;
    float prev_damage_resist = 0.0f;
    int stun[5]{};
    int displacement[5]{};
    bool is_dead = false;
    float stun_reset_timer = 0.0f;
};

struct PlayerResourceSnapshot {
    bool valid = false;
    uintptr_t actor_ptr = 0;
    uint32_t role = MACRO_CHARACTER_INVALID;
    bool was_active = false;
    int current_style = 0;
    float hp = 0.0f;
    float hp_max = 0.0f;
    float hp_taken = 0.0f;
    float prev_damage_resist = 0.0f;
    float dt = 0.0f;
    float max_dt = 0.0f;
    bool dt_active = false;
    uint8_t exceed_level = 0;
    float exceed_timer = 0.0f;
    bool guard_req1 = false;
    bool guard_req2 = false;
    float guard_timer = 0.0f;
    float revenge_gauge = 0.0f;
    float disaster_gauge = 0.0f;
    int dreadnaught = 0;
};

struct PositionSnapshot {
    bool valid = false;
    bool camera_valid = false;
    bool player_camera_valid = false;
    uintptr_t player_ptr = 0;
    uintptr_t camera_ptr = 0;
    uintptr_t player_camera_ptr = 0;
    uint32_t player_character_role = MACRO_CHARACTER_INVALID;
    uint32_t mission_id = 0;
    uint32_t room_id = 0;
    uint32_t mediator_enemy_count0 = 0;
    uint32_t mediator_enemy_count1 = 0;
    uint32_t mediator_enemy_count2 = 0;
    uint32_t enemy_chain_count = 0;
    uint32_t active_enemy_count = 0;
    int locked_enemy_index = -1;
    bool player_locked_on = false;
    Vector3f player_position{};
    Vector3f player_velocity{};
    float player_rotation2 = 0.0f;
    float player_rotation3 = 0.0f;
    float player_facing_direction = 0.0f;
    float player_ground_inertia_x = 0.0f;
    float player_inertia_y = 0.0f;
    float player_ground_inertia_z = 0.0f;
    int player_current_style = 0;
    float player_hp = 0.0f;
    float player_hp_max = 0.0f;
    float player_hp_taken = 0.0f;
    float player_prev_damage_resist = 0.0f;
    float player_dt = 0.0f;
    float player_max_dt = 0.0f;
    bool player_dt_active = false;
    uint8_t player_exceed_level = 0;
    float player_exceed_timer = 0.0f;
    bool player_guard_req1 = false;
    bool player_guard_req2 = false;
    float player_guard_timer = 0.0f;
    float player_revenge_gauge = 0.0f;
    float player_disaster_gauge = 0.0f;
    int player_dreadnaught = 0;
    PlayerResourceSnapshot player_resources[MACRO_CHARACTER_ROLE_COUNT]{};
    float camera_near_clip = 0.0f;
    float camera_fov = 0.0f;
    Vector3f camera_position{};
    Vector3f camera_up{};
    Vector3f camera_lookat{};
    Vector3f player_camera_position{};
    Vector3f player_camera_lookat{};
    float player_camera_near_clip = 0.0f;
    float player_camera_angle = 0.0f;
    float player_camera_distance = 0.0f;
    float player_camera_distance_lockon = 0.0f;
    float player_camera_fov = 0.0f;
    float player_camera_fov_battle = 0.0f;
    std::vector<BattleEnemySnapshot> enemies{};
};

struct MacroSetupEnemy {
    macro_hook::Amount hp{};
    uint32_t label_index = 0;
    int enemy_id = -1;
    bool position_valid = false;
    Vector3f position{};
    bool facing_valid = false;
    float facing_radians = 0.0f;
};

struct RequiredMod {
    macro_hook::Requirement item{};
    uint32_t line = 0;
};

struct MacroScenarioSetup {
    std::vector<RequiredMod> requirements{};
    macro_hook::Resources resources{};
    bool valid = false;
    uint32_t header_line = 0;
    uint32_t character_role = MACRO_CHARACTER_INVALID;
    bool mission_valid = false;
    uint32_t mission_id = 0;
    bool room_valid = false;
    uint32_t room_id = 0;
    bool bp_floor_valid = false;
    uint32_t bp_floor = 0;
    bool player_position_valid = false;
    Vector3f player_position{};
    bool player_facing_valid = false;
    float player_facing_radians = 0.0f;
    bool camera_valid = false;
    Vector3f camera_position{};
    Vector3f camera_target{};
    bool camera_up_valid = false;
    Vector3f camera_up{};
    bool camera_fov_valid = false;
    float camera_fov = 0.0f;
    std::vector<MacroSetupEnemy> enemies{};
};

enum class MacroSetupLoadPhase : uint32_t {
    IDLE = 0,
    WAIT_CHARACTER,
    WAIT_ROOM,
    SETTLE_ROOM,
    PREPARE_ENEMIES,
    WAIT_ENEMY_SPAWN,
    SETTLE_ENEMY,
};

struct MacroSetupLoadRuntime {
    MacroSetupLoadPhase phase = MacroSetupLoadPhase::IDLE;
    uint32_t timeout_ticks = 0;
    uint32_t settle_ticks = 0;
    uint32_t play_after_load_clip_index = INVALID_CLIP_INDEX;
    int waiting_enemy_id = -1;
    uint32_t waiting_enemy_count = 0;
};

struct EnemyHitSample {
    bool valid = false;
    uintptr_t ptr = 0;
    bool damage_valid = false;
    float hp = 0.0f;
    float hp_taken = 0.0f;
    int stun = 0;
    int displacement = 0;
};

bool raw_key_down[256] = {};
uint32_t capture_hotkey_target = 0;
Macro* macro_instance = nullptr;
std::chrono::steady_clock::time_point playback_timer_started_at{};
double playback_elapsed_seconds = 0.0;
bool playback_timer_active = false;
bool playback_timer_pending_start = false;
std::vector<std::string> playback_file_choices{};
EnemyHitSample last_hit_confirmed_enemy{};
bool has_last_hit_confirmed_enemy = false;
PositionSnapshot position_snapshot{};
MacroScenarioSetup macro_setup{};
bool copy_setup_resources = false;

struct ExceedRefresh {
    uPlayer_old* player;
    int32_t stock;
};
std::atomic<ExceedRefresh> pending_exceed_refresh{};

// The pad tick queues at most one action. The frame callback runs the work
// and acknowledges it before the next line can emit input.
struct HookPlayback {
    macro_hook::Command pending{};
    const char* error{};
    unsigned waited{};
    bool switch_requested{};

    bool has_pending_action() const { return pending.kind != macro_hook::Kind::None; }
};
HookPlayback hook_playback{};

void cancel_pending_hook_action() {
    if (!hook_playback.has_pending_action()) return;
    if (hook_playback.pending.kind == macro_hook::Kind::CameraReset) macro_hook::cancel_camera_reset();
    if (hook_playback.switch_requested) CharSwitcher::clear_macro_switch_request();
    hook_playback = {};
}

bool single_player_actions_allowed() {
    return !frame_hooks::ticks_driven() && !CharSwitcher::blocked && player_info::count() == 1;
}

bool setup_has_resources() {
    return macro_setup.resources.any() || std::any_of(macro_setup.enemies.begin(), macro_setup.enemies.end(),
        [](const MacroSetupEnemy& enemy) { return enemy.hp.set; });
}

MacroSetupLoadRuntime macro_setup_load{};
uint32_t playback_delay_pending_ticks = 0;
uint32_t playback_delay_pending_clip_index = INVALID_CLIP_INDEX;
bool playback_delay_pending_uses_setup = false;
uint32_t snapshot_switch_pending_ticks = 0;
uint32_t snapshot_switch_pending_clip_index = INVALID_CLIP_INDEX;
bool pending_player_resource_restore[MACRO_CHARACTER_ROLE_COUNT]{};
bool restore_resources_snapshot = false;
bool macro_suspended_for_transition = false;
bool macro_cached_runtime_ready = false;
cPeripheral* last_player_peripheral = nullptr;
uint32_t last_player_index = 0;
uint32_t last_global_routed_buttons[4] = {};
bool last_global_right_analog[4] = {};
uint32_t last_player_owned_buttons[4] = {};
std::string known_macro_file_time_path{};
uint64_t known_macro_file_write_time = 0;
uint64_t known_macro_file_size = 0;
uint32_t gamepad_hotkey_chord_state = 0;
uint32_t gamepad_hotkey_raw_buttons = 0;
uint32_t capture_gamepad_hotkey_target = 0;
static Macro::PadUpdateFallback player_pad_update_fallback = nullptr;

naked void player_pad_update_detour() {
    _asm {
            pushad
            push [esp+0x20+0x4]
            call Macro::dispatch_player_pad_update
            test al,al
            jz originalcode
            popad
            ret 4
        originalcode:
            popad
            push ebp
            mov ebp,esp
            and esp,-0x08
            jmp [Macro::player_pad_jmp_ret]
    }
}

void update_config_hotkey_vkeys(const std::vector<std::unique_ptr<utility::Hotkey>>& hotkeys);
std::string trim_copy(const std::string& value);
bool is_absolute_path(const std::string& path);
std::string get_game_directory();
void refresh_playback_file_choices();
bool parse_integer(const std::string& token, uint32_t& value);
bool parse_hotkey_binds(const std::string& expression, std::vector<uint32_t>& binds);
uint32_t sanitize_macro_button(uint32_t button, uint32_t fallback);
std::string clip_display_label(const MacroClip& clip, uint32_t clip_index);
void clear_playback_timer();
void set_playback_status(const std::string& message);
std::string macro_setup_load_label();
bool is_boss_enemy_id(int enemy_id);
uDamage_Old* get_enemy_damage_block(uEnemy_Old* enemy);
sArea* get_s_area_safe();
sMediator* get_s_mediator_safe();
uPlayer_old* get_local_player_safe();
uCameraCtrl* get_local_camera_safe();
sWorkRate* get_work_rate_safe();
sDevil4Pad* get_global_pad_safe();
void clear_pending_player_resource_restore();
void tick_pending_player_resource_restore();
void clear_player_input_snapshot(uPlayer_old* player);
bool set_screen_pause(bool paused);
uint32_t playback_action_resolution_role();
const char* character_role_label(uint32_t role);

uint64_t file_time_to_u64(const FILETIME& file_time) {
    ULARGE_INTEGER value{};
    value.LowPart = file_time.dwLowDateTime;
    value.HighPart = file_time.dwHighDateTime;
    return value.QuadPart;
}

bool get_file_fingerprint(const std::string& path, uint64_t& write_time, uint64_t& file_size) {
    write_time = 0;
    file_size = 0;
    if (path.empty()) {
        return false;
    }

    WIN32_FILE_ATTRIBUTE_DATA data{};
    const auto wide_path = utility::widen(path);
    if (!GetFileAttributesExW(wide_path.c_str(), GetFileExInfoStandard, &data)) {
        return false;
    }

    write_time = file_time_to_u64(data.ftLastWriteTime);
    file_size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    return write_time != 0;
}

void remember_macro_file_write_time(const std::string& path) {
    uint64_t write_time = 0;
    uint64_t file_size = 0;
    if (!get_file_fingerprint(path, write_time, file_size)) {
        known_macro_file_time_path.clear();
        known_macro_file_write_time = 0;
        known_macro_file_size = 0;
        return;
    }

    known_macro_file_time_path = path;
    known_macro_file_write_time = write_time;
    known_macro_file_size = file_size;
}

bool is_game_paused_safe() {
    auto* area = get_s_area_safe();
    if (!area || !area->aGamePtr) {
        return true;
    }

    return area->aGamePtr->m_paused;
}

bool is_game_window_foreground() {
    auto* window = g_framework ? g_framework->get_window_handle() : nullptr;
    return !window || GetForegroundWindow() == window;
}

bool macro_gameplay_ready() {
    auto* area = get_s_area_safe();
    if (!area || !area->aGamePtr || !area->aRoomPtr || area->aGamePtr->init_jump != 0) {
        return false;
    }

    auto* mediator = get_s_mediator_safe();
    auto* player = get_local_player_safe();
    auto* camera = get_local_camera_safe();
    if (!mediator || !player || !camera || mediator->player_ptr != player || mediator->camera1 != camera) {
        return false;
    }

    return true;
}

bool macro_runtime_ready() {
    return macro_gameplay_ready() && !is_game_paused_safe();
}

sArea* get_s_area_safe() {
    return devil4_sdk::get_sArea();
}

sMediator* get_s_mediator_safe() {
    return devil4_sdk::get_sMediator();
}

uPlayer_old* get_local_player_safe() {
    auto* mediator = get_s_mediator_safe();
    if (!mediator || !mediator->pad_0) {
        return nullptr;
    }

    return mediator->player_ptr;
}

uCameraCtrl* get_local_camera_safe() {
    auto* mediator = get_s_mediator_safe();
    if (!mediator || !mediator->pad_0) {
        return nullptr;
    }

    return mediator->camera1;
}

sWorkRate* get_work_rate_safe() {
    return devil4_sdk::get_work_rate();
}

sKeyboard* get_keyboard_safe() {
    return *reinterpret_cast<sKeyboard**>(S_KEYBOARD_PTR);
}

sDevil4Pad* get_global_pad_safe() {
    return *reinterpret_cast<sDevil4Pad**>(S_DEVIL4_PAD_PTR);
}

bool read_saved_key_binding(uintptr_t offset, uint32_t& key) {
    key = 0;

    key = *reinterpret_cast<uint32_t*>(S_SAVE_PTR + offset);
    if (key >= 256) {
        key = 0;
        return false;
    }
    return true;
}

bool keyboard_input_down(sKeyboard* keyboard, uint32_t key, uint8_t fallback_mask) {
    if (!keyboard) {
        return false;
    }

    bool key_down = false;
    if (key < 256) {
        key_down = ((keyboard->mState.on[key >> 5] >> (key & 0x1f)) & 1) != 0;
    }

    const bool fallback_down = (reinterpret_cast<uint8_t*>(&keyboard->mState.on[3])[0] & fallback_mask) != 0;
    return key_down || fallback_down;
}

int gamepad_button_index(uint32_t button) {
    if (button == 0 || (button & (button - 1)) != 0) {
        return -1;
    }

    for (int index = 0; index < 32; ++index) {
        if ((button & (1u << index)) != 0) {
            return index;
        }
    }
    return -1;
}

bool gamepad_hotkey_prefix_active(uint32_t buttons, const std::chrono::steady_clock::time_point& now) {
    (void)now;
    return (buttons & PAD_BUTTON_SELECT) != 0;
}

uint32_t configured_gamepad_hotkey_button_mask() {
    uint32_t buttons = 0;
    for (uint32_t index = 0; index < GAMEPAD_HOTKEY_COUNT; ++index) {
        buttons |= Macro::gamepad_hotkey_buttons[index];
    }
    return buttons;
}

uint32_t clip_gamepad_hotkey_button_mask() {
    uint32_t buttons = 0;
    for (const auto& clip : Macro::playback_clips) {
        buttons |= clip.gamepad_hotkey_button;
    }
    return buttons;
}

uint32_t gamepad_hotkey_actions_from_rolling_chord(
    uint32_t buttons,
    uint32_t pressed_buttons,
    const std::chrono::steady_clock::time_point& now) {
    if (!gamepad_hotkey_prefix_active(buttons, now)) {
        return 0;
    }

    uint32_t action_buttons = pressed_buttons & ~PAD_BUTTON_SELECT;

    uint32_t actions = 0;
    if ((action_buttons & Macro::gamepad_hotkey_buttons[0]) != 0) {
        actions |= GAMEPAD_HOTKEY_ACTION_PLAY;
    }
    if ((action_buttons & Macro::gamepad_hotkey_buttons[1]) != 0) {
        actions |= GAMEPAD_HOTKEY_ACTION_STOP;
    }
    if ((action_buttons & Macro::gamepad_hotkey_buttons[2]) != 0) {
        actions |= GAMEPAD_HOTKEY_ACTION_CAPTURE_SNAPSHOT;
    }
    if ((action_buttons & Macro::gamepad_hotkey_buttons[3]) != 0) {
        actions |= GAMEPAD_HOTKEY_ACTION_LOAD_SNAPSHOT;
    }
    if ((action_buttons & Macro::gamepad_hotkey_buttons[4]) != 0) {
        actions |= GAMEPAD_HOTKEY_ACTION_LOAD_SNAPSHOT_PLAY;
    }
    if ((action_buttons & Macro::gamepad_hotkey_buttons[5]) != 0) {
        actions |= GAMEPAD_HOTKEY_ACTION_LOAD_SETUP;
    }
    if ((action_buttons & Macro::gamepad_hotkey_buttons[6]) != 0) {
        actions |= GAMEPAD_HOTKEY_ACTION_LOAD_SETUP_PLAY;
    }
    return actions;
}

uint32_t gamepad_hotkey_buttons_from_rolling_chord(
    uint32_t buttons,
    uint32_t pressed_buttons,
    const std::chrono::steady_clock::time_point& now) {
    if (!gamepad_hotkey_prefix_active(buttons, now)) {
        return 0;
    }

    return pressed_buttons & ~PAD_BUTTON_SELECT;
}

uint32_t gamepad_hotkey_buttons_from_actions(uint32_t actions) {
    uint32_t buttons = 0;
    if ((actions & GAMEPAD_HOTKEY_ACTION_PLAY) != 0) {
        buttons |= Macro::gamepad_hotkey_buttons[0];
    }
    if ((actions & GAMEPAD_HOTKEY_ACTION_STOP) != 0) {
        buttons |= Macro::gamepad_hotkey_buttons[1];
    }
    if ((actions & GAMEPAD_HOTKEY_ACTION_CAPTURE_SNAPSHOT) != 0) {
        buttons |= Macro::gamepad_hotkey_buttons[2];
    }
    if ((actions & GAMEPAD_HOTKEY_ACTION_LOAD_SNAPSHOT) != 0) {
        buttons |= Macro::gamepad_hotkey_buttons[3];
    }
    if ((actions & GAMEPAD_HOTKEY_ACTION_LOAD_SNAPSHOT_PLAY) != 0) {
        buttons |= Macro::gamepad_hotkey_buttons[4];
    }
    if ((actions & GAMEPAD_HOTKEY_ACTION_LOAD_SETUP) != 0) {
        buttons |= Macro::gamepad_hotkey_buttons[5];
    }
    if ((actions & GAMEPAD_HOTKEY_ACTION_LOAD_SETUP_PLAY) != 0) {
        buttons |= Macro::gamepad_hotkey_buttons[6];
    }
    return buttons;
}

uint32_t sanitize_gamepad_hotkey_button(uint32_t button, uint32_t fallback) {
    switch (button) {
    case PAD_BUTTON_L1:
    case PAD_BUTTON_R1:
    case PAD_BUTTON_L2:
    case PAD_BUTTON_R2:
    case PAD_BUTTON_L3:
    case PAD_BUTTON_R3:
    case PAD_BUTTON_START:
    case PAD_BUTTON_DPAD_UP:
    case PAD_BUTTON_DPAD_RIGHT:
    case PAD_BUTTON_DPAD_DOWN:
    case PAD_BUTTON_DPAD_LEFT:
    case PAD_BUTTON_Y:
    case PAD_BUTTON_B:
    case PAD_BUTTON_A:
    case PAD_BUTTON_X:
        return button;
    default:
        return fallback;
    }
}

const char* gamepad_hotkey_button_label(uint32_t button) {
    switch (button) {
    case PAD_BUTTON_L1:
        return "LB / L1";
    case PAD_BUTTON_R1:
        return "RB / R1";
    case PAD_BUTTON_L2:
        return "LT / L2";
    case PAD_BUTTON_R2:
        return "RT / R2";
    case PAD_BUTTON_L3:
        return "LS / L3";
    case PAD_BUTTON_R3:
        return "RS / R3";
    case PAD_BUTTON_START:
        return "START / OPTIONS";
    case PAD_BUTTON_DPAD_UP:
        return "D-Pad Up";
    case PAD_BUTTON_DPAD_RIGHT:
        return "D-Pad Right";
    case PAD_BUTTON_DPAD_DOWN:
        return "D-Pad Down";
    case PAD_BUTTON_DPAD_LEFT:
        return "D-Pad Left";
    case PAD_BUTTON_Y:
        return "Y / TRIANGLE";
    case PAD_BUTTON_B:
        return "B / CIRCLE";
    case PAD_BUTTON_A:
        return "A / CROSS";
    case PAD_BUTTON_X:
        return "X / SQUARE";
    default:
        return "Unknown";
    }
}

uint32_t first_valid_gamepad_hotkey_button(uint32_t buttons) {
    buttons &= ~PAD_BUTTON_SELECT;
    for (int index = 0; index < 32; ++index) {
        const uint32_t button = 1u << index;
        if ((buttons & button) != 0 && sanitize_gamepad_hotkey_button(button, 0) != 0) {
            return button;
        }
    }
    return 0;
}

bool read_gamepad_buttons_safe(uint32_t& buttons) {
    buttons = 0;
    auto* pad = get_global_pad_safe();
    if (!pad) {
        return false;
    }

    buttons = pad->mPadInfo[0].mBtn.on;
    return true;
}

bool read_peripheral_player_index_safe(cPeripheral* peripheral, uint32_t& player_index) {
    player_index = 0;
    if (!peripheral) {
        return false;
    }

    player_index = *(uint8_t*)((uintptr_t)peripheral + 0x95);
    return true;
}

void clear_press_values_for_buttons(kPressInfo& press, uint32_t buttons) {
    if ((buttons & PAD_BUTTON_L1) != 0) {
        press.L1 = 0.0f;
    }
    if ((buttons & PAD_BUTTON_L2) != 0) {
        press.L2 = 0.0f;
    }
    if ((buttons & PAD_BUTTON_R1) != 0) {
        press.R1 = 0.0f;
    }
    if ((buttons & PAD_BUTTON_R2) != 0) {
        press.R2 = 0.0f;
    }
    if ((buttons & PAD_BUTTON_SELECT) != 0) {
        press.Select = 0.0f;
    }
    if ((buttons & PAD_BUTTON_L3) != 0) {
        press.L3 = 0.0f;
    }
    if ((buttons & PAD_BUTTON_R3) != 0) {
        press.R3 = 0.0f;
    }
}

void clear_peripheral_buttons(cPeripheral* peripheral, uint32_t buttons) {
    if (!peripheral || buttons == 0) {
        return;
    }

    peripheral->mPadBtnOn &= ~buttons;
    peripheral->mPadBtnTrg &= ~buttons;
    peripheral->mPadBtnRel &= ~buttons;
    clear_press_values_for_buttons(*reinterpret_cast<kPressInfo*>(&peripheral->mPadBtnPress), buttons);
}

void consume_gamepad_hotkey_buttons(cPeripheral* peripheral, uint32_t buttons) {
    if (buttons == 0) {
        return;
    }

    auto* pad = get_global_pad_safe();
    if (pad) {
        auto& pad_info = pad->mPadInfo[0];
        pad_info.mBtn.on &= ~buttons;
        pad_info.mBtn.trg &= ~buttons;
        pad_info.mBtn.rel &= ~buttons;
        pad_info.mBtn.rep &= ~buttons;
        clear_press_values_for_buttons(pad_info.mPress, buttons);

        auto& pad_data = pad->mPad[0].field10_0x15c;
        pad_data.On &= ~buttons;
        pad_data.Trg &= ~buttons;
        pad_data.Rel &= ~buttons;
        pad_data.Chg &= ~buttons;
        pad_data.Rep &= ~buttons;
    }

    clear_peripheral_buttons(peripheral, buttons);
}

enum class InputCleanup { Reset, PreserveManual };

bool clear_peripheral_output(cPeripheral* peripheral, uint32_t player_index, InputCleanup cleanup, uint32_t held_buttons) {
    if (!peripheral) {
        return false;
    }

    __try {
        const uint32_t release_buttons = player_index < 4 ? last_player_owned_buttons[player_index] : 0;
        if (cleanup == InputCleanup::PreserveManual) {
            const uint32_t released = release_buttons & ~held_buttons;
            if (released != 0) {
                peripheral->mPadBtnRel |= peripheral->mPadBtnOn & released;
                peripheral->mPadBtnOn &= ~released;
                peripheral->mPadBtnTrg &= ~released;
                clear_press_values_for_buttons(*reinterpret_cast<kPressInfo*>(&peripheral->mPadBtnPress), released);
            }
            return true;
        }
        peripheral->mPadBtnOn = 0;
        peripheral->mPadBtnTrg = 0;
        peripheral->mPadBtnRel = release_buttons;
        std::memset(&peripheral->mPadBtnPress, 0, sizeof(float) * 15);
        peripheral->mAnlgL = {};
        peripheral->mAnlgR = {};
        peripheral->mHoldAnlgL = {};
        peripheral->mIsHold = false;
        return true;
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

void set_global_pad_press(kPressInfo& press, uint32_t buttons) {
    if ((buttons & PAD_BUTTON_L1) != 0) {
        press.L1 = std::max(press.L1, 1.0f);
    }
    if ((buttons & PAD_BUTTON_L2) != 0) {
        press.L2 = std::max(press.L2, 1.0f);
    }
    if ((buttons & PAD_BUTTON_R1) != 0) {
        press.R1 = std::max(press.R1, 1.0f);
    }
    if ((buttons & PAD_BUTTON_R2) != 0) {
        press.R2 = std::max(press.R2, 1.0f);
    }
    if ((buttons & PAD_BUTTON_SELECT) != 0) {
        press.Select = std::max(press.Select, 1.0f);
    }
    if ((buttons & PAD_BUTTON_L3) != 0) {
        press.L3 = std::max(press.L3, 1.0f);
    }
    if ((buttons & PAD_BUTTON_R3) != 0) {
        press.R3 = std::max(press.R3, 1.0f);
    }
}

void clear_global_macro_route(uint32_t player_index, InputCleanup cleanup = InputCleanup::Reset, uint32_t held_buttons = 0) {
    if (player_index >= 4) {
        player_index = 0;
    }

    const uint32_t release_buttons = last_global_routed_buttons[player_index] & ~held_buttons;
    const bool release_right_analog = last_global_right_analog[player_index];
    auto* pad = get_global_pad_safe();
    if (pad && (release_buttons != 0 || release_right_analog)) {
        auto& pad_info = pad->mPadInfo[0];
        pad_info.mBtn.rel |= cleanup == InputCleanup::PreserveManual ? (release_buttons & pad_info.mBtn.on) : release_buttons;
        pad_info.mBtn.on &= ~release_buttons;
        pad_info.mBtn.trg &= ~release_buttons;
        clear_press_values_for_buttons(pad_info.mPress, release_buttons);
        if (release_right_analog && cleanup == InputCleanup::Reset) {
            pad_info.mAnlg[1].x = 0.0f;
            pad_info.mAnlg[1].y = 0.0f;
        }
    }

    last_global_routed_buttons[player_index] = 0;
    last_global_right_analog[player_index] = false;
}

void clear_last_peripheral_output(InputCleanup cleanup = InputCleanup::Reset) {
    uint32_t held_buttons = 0;
    if (cleanup == InputCleanup::PreserveManual) {
        auto* pad = get_global_pad_safe();
        if (pad) {
            uint32_t routed = 0;
            for (const auto buttons : last_global_routed_buttons) {
                routed |= buttons;
            }
            // Routed bits may be ours in mPadInfo; the underlying pad sample is not playback output.
            held_buttons = pad->mPad[0].field10_0x15c.On | (pad->mPadInfo[0].mBtn.on & ~routed);
        } else {
            // No live sample: let native polling rebuild inputs rather than guessing at releases.
            held_buttons = UINT32_MAX;
        }
    }
    clear_peripheral_output(last_player_peripheral, last_player_index, cleanup, held_buttons);
    for (uint32_t player_index = 0; player_index < 4; ++player_index) {
        clear_global_macro_route(player_index, cleanup, held_buttons);
    }
    std::fill_n(Macro::last_buttons, 4, 0);
    std::fill_n(last_player_owned_buttons, 4, 0);
    last_player_peripheral = nullptr;
    last_player_index = 0;
}

bool macro_setup_load_pending() {
    return macro_setup_load.phase != MacroSetupLoadPhase::IDLE;
}

bool macro_setup_transition_expected() {
    return macro_setup_load.phase == MacroSetupLoadPhase::WAIT_CHARACTER ||
        macro_setup_load.phase == MacroSetupLoadPhase::WAIT_ROOM ||
        macro_setup_load.phase == MacroSetupLoadPhase::SETTLE_ROOM;
}

void clear_macro_setup_load_state() {
    macro_setup_load = {};
}

bool snapshot_work_pending() {
    return playback_delay_pending_clip_index != INVALID_CLIP_INDEX ||
        snapshot_switch_pending_ticks > 0 ||
        macro_setup_load_pending();
}

bool pad_detour_work_pending() {
    return Macro::mod_enabled &&
        (Macro::input_active ||
            snapshot_work_pending() ||
            Macro::screen_pause_active ||
            Macro::gamepad_hotkeys_enabled ||
            capture_gamepad_hotkey_target != 0);
}

bool has_pending_macro_output() {
    if (hook_playback.has_pending_action() || Macro::playback_enabled || Macro::clear_input_frames > 0 ||
        snapshot_work_pending() || Macro::screen_pause_active) {
        return true;
    }

    for (uint32_t player_index = 0; player_index < 4; ++player_index) {
        if (last_player_owned_buttons[player_index] != 0 || last_global_routed_buttons[player_index] != 0 || last_global_right_analog[player_index]) {
            return true;
        }
    }

    return false;
}

bool playback_start_busy() {
    return Macro::playback_enabled || snapshot_work_pending();
}

bool is_nero_player_safe(uPlayer_old* player) {
    return player && player->controllerID == 1;
}

uint32_t character_role_from_player_safe(uPlayer_old* player) {
    if (!player) {
        return MACRO_CHARACTER_INVALID;
    }

    if (player->controllerID == 1) {
        return MACRO_CHARACTER_NERO;
    }
    if (player->controllerID == 0) {
        return MACRO_CHARACTER_DANTE;
    }

    return MACRO_CHARACTER_INVALID;
}

void suspend_macro_runtime_for_transition(InputCleanup cleanup) {
    macro_cached_runtime_ready = false;
    pending_exceed_refresh.store({});
    const bool should_clear_on_resume = cleanup == InputCleanup::Reset && has_pending_macro_output();
    const bool preserve_setup_load = macro_setup_transition_expected();
    cancel_pending_hook_action();
    if (Macro::screen_pause_active) {
        set_screen_pause(false);
    }
    clear_last_peripheral_output(cleanup);
    Macro::playback_enabled = false;
    Macro::playback_current_frame_index = INVALID_PLAYBACK_FRAME_INDEX;
    Macro::clear_input_frames = should_clear_on_resume ? 4 : 0;
    Macro::input_active = Macro::clear_input_frames > 0;
    playback_delay_pending_ticks = 0;
    playback_delay_pending_clip_index = INVALID_CLIP_INDEX;
    playback_delay_pending_uses_setup = false;
    snapshot_switch_pending_ticks = 0;
    snapshot_switch_pending_clip_index = INVALID_CLIP_INDEX;
    clear_pending_player_resource_restore();
    if (!preserve_setup_load) {
        clear_macro_setup_load_state();
        CharSwitcher::clear_macro_switch_request();
    }
    clear_playback_timer();

    if (!macro_suspended_for_transition && !preserve_setup_load) {
        macro_suspended_for_transition = true;
        set_playback_status("Macro paused while gameplay is unavailable.");
    }
    else if (preserve_setup_load) {
        macro_suspended_for_transition = true;
    }
}

void suspend_macro_runtime_for_transition_once() {
    if (macro_suspended_for_transition || !has_pending_macro_output()) {
        return;
    }

    auto* area = get_s_area_safe();
    const bool menu_paused = area && area->aGamePtr && area->aGamePtr->m_paused;
    suspend_macro_runtime_for_transition(menu_paused ? InputCleanup::PreserveManual : InputCleanup::Reset);
}

void ensure_keyboard_hotkeys(std::vector<std::unique_ptr<utility::Hotkey>>& hotkeys) {
    if (hotkeys.empty()) {
        utility::create_keyboard_hotkey(hotkeys, { DEFAULT_RESTART_VKEY }, __("Play Macro File"), "keyboard_macro_restart_key");
    }
    if (hotkeys.size() == 1) {
        utility::create_keyboard_hotkey(hotkeys, { DEFAULT_STOP_VKEY }, __("Stop Macro / Clear Input"), "keyboard_macro_stop_clear_key");
    }
    if (hotkeys.size() == 2) {
        utility::create_keyboard_hotkey(hotkeys, { DEFAULT_CAPTURE_SNAPSHOT_VKEY }, __("Capture Snapshot"), "keyboard_macro_capture_snapshot_key");
    }
    if (hotkeys.size() == 3) {
        utility::create_keyboard_hotkey(hotkeys, { DEFAULT_LOAD_SNAPSHOT_VKEY }, __("Load Snapshot"), "keyboard_macro_load_snapshot_key");
    }
    if (hotkeys.size() == 4) {
        utility::create_keyboard_hotkey(
            hotkeys,
            { DEFAULT_LOAD_SNAPSHOT_PLAY_VKEY },
            __("Load Snapshot + Play Macro"),
            "keyboard_macro_load_snapshot_play_key");
    }
    if (hotkeys.size() == 5) {
        utility::create_keyboard_hotkey(hotkeys, {}, __("Load Setup"), "macro_load_setup_key");
    }
    if (hotkeys.size() == 6) {
        utility::create_keyboard_hotkey(hotkeys, {}, __("Load Setup + Play Macro"), "macro_load_setup_play_key");
    }
}

void ensure_keyboard_hotkey_binds(std::vector<std::unique_ptr<utility::Hotkey>>& hotkeys) {
    if (hotkeys.size() < 7) {
        return;
    }

    for (auto& hotkey : hotkeys) {
        if (hotkey && !hotkey->m_setting && hotkey->m_binds.empty()) {
            hotkey->m_binds = hotkey->m_default_keys;
        }
    }

    update_config_hotkey_vkeys(hotkeys);
}

const char* get_playback_slot_label(uint32_t slot) {
    refresh_playback_file_choices();

    if (slot == PLAYBACK_SLOT_CUSTOM) {
        return CUSTOM_PLAYBACK_LABEL;
    }

    if (slot < playback_file_choices.size()) {
        return playback_file_choices[slot].c_str();
    }

    return DEFAULT_PLAYBACK_FILE;
}

std::string get_selected_playback_path_text() {
    refresh_playback_file_choices();

    if (Macro::playback_slot != PLAYBACK_SLOT_CUSTOM && Macro::playback_slot < playback_file_choices.size()) {
        return playback_file_choices[Macro::playback_slot];
    }

    return trim_copy(Macro::playback_path);
}

std::string lowercase_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return (char)std::tolower(c);
    });
    return value;
}

std::string path_filename_lower(std::string path) {
    path = trim_copy(path);
    const auto slash = path.find_last_of("\\/");
    if (slash != std::string::npos) {
        path = path.substr(slash + 1);
    }
    return lowercase_copy(path);
}

std::string path_directory_lower(std::string path) {
    path = trim_copy(path);
    const auto slash = path.find_last_of("\\/");
    if (slash == std::string::npos) {
        return {};
    }
    return lowercase_copy(path.substr(0, slash));
}

bool is_macro_text_filename(const std::string& filename) {
    const auto lowered = lowercase_copy(filename);
    constexpr const char* suffix = ".txt";

    if (lowered.size() < strlen(suffix) || lowered.compare(lowered.size() - strlen(suffix), strlen(suffix), suffix) != 0) {
        return false;
    }

    // Keep keyboard_macro*.txt as a legacy file name so older tester setups still appear in the Macro file picker.
    return lowered.rfind("macro", 0) == 0 || lowered.rfind("keyboard_macro", 0) == 0;
}

void refresh_playback_file_choices() {
    std::string previous_selection{};
    if (Macro::playback_slot != PLAYBACK_SLOT_CUSTOM && Macro::playback_slot < playback_file_choices.size()) {
        previous_selection = playback_file_choices[Macro::playback_slot];
    }

    std::vector<std::string> discovered{};
    const auto game_directory = get_game_directory();
    if (!game_directory.empty()) {
        auto discover_pattern = [&](const char* pattern_name) {
            const auto pattern = game_directory + "\\" + pattern_name;
            WIN32_FIND_DATAA find_data{};
            HANDLE handle = FindFirstFileA(pattern.c_str(), &find_data);
            if (handle != INVALID_HANDLE_VALUE) {
                do {
                    if ((find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
                        is_macro_text_filename(find_data.cFileName)) {
                        discovered.emplace_back(find_data.cFileName);
                    }
                } while (FindNextFileA(handle, &find_data));
                FindClose(handle);
            }
        };

        discover_pattern("macro*.txt");
        discover_pattern("keyboard_macro*.txt");
    }

    if (discovered.empty()) {
        discovered.emplace_back(DEFAULT_PLAYBACK_FILE);
    }

    std::sort(discovered.begin(), discovered.end(), [](const std::string& left, const std::string& right) {
        const auto left_lower = lowercase_copy(left);
        const auto right_lower = lowercase_copy(right);
        const bool left_legacy = left_lower.rfind("keyboard_macro", 0) == 0;
        const bool right_legacy = right_lower.rfind("keyboard_macro", 0) == 0;
        if (left_legacy != right_legacy) {
            return !left_legacy;
        }
        return left_lower < right_lower;
    });
    discovered.erase(std::unique(discovered.begin(), discovered.end(), [](const std::string& left, const std::string& right) {
        return lowercase_copy(left) == lowercase_copy(right);
    }), discovered.end());

    playback_file_choices = std::move(discovered);

    if (Macro::playback_slot == PLAYBACK_SLOT_CUSTOM) {
        return;
    }

    if (!previous_selection.empty()) {
        const auto previous_lower = lowercase_copy(previous_selection);
        for (uint32_t index = 0; index < playback_file_choices.size(); ++index) {
            if (lowercase_copy(playback_file_choices[index]) == previous_lower) {
                Macro::playback_slot = index;
                return;
            }
        }
    }

    if (Macro::playback_slot >= playback_file_choices.size()) {
        Macro::playback_slot = PLAYBACK_SLOT_MAIN;
    }
}

void queue_playback_timer_start() {
    playback_elapsed_seconds = 0.0;
    playback_timer_started_at = {};
    playback_timer_active = false;
    playback_timer_pending_start = true;
}

void begin_playback_timer_if_pending() {
    if (!playback_timer_pending_start) {
        return;
    }

    playback_timer_started_at = std::chrono::steady_clock::now();
    playback_timer_active = true;
    playback_timer_pending_start = false;
}

void finalize_playback_timer() {
    if (playback_timer_pending_start) {
        playback_timer_pending_start = false;
        return;
    }

    if (!playback_timer_active) {
        return;
    }

    playback_elapsed_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - playback_timer_started_at).count();
    playback_timer_active = false;
}

void clear_playback_timer() {
    playback_elapsed_seconds = 0.0;
    playback_timer_started_at = {};
    playback_timer_active = false;
    playback_timer_pending_start = false;
}

double get_playback_elapsed_seconds() {
    if (!playback_timer_active) {
        return playback_elapsed_seconds;
    }

    return playback_elapsed_seconds + std::chrono::duration<double>(std::chrono::steady_clock::now() - playback_timer_started_at).count();
}

std::string format_playback_time(double seconds) {
    if (seconds < 0.0) {
        seconds = 0.0;
    }

    const auto total_milliseconds = (uint64_t)std::llround(seconds * 1000.0);
    const auto milliseconds = total_milliseconds % 1000;
    const auto total_seconds = total_milliseconds / 1000;
    const auto secs = total_seconds % 60;
    const auto total_minutes = total_seconds / 60;
    const auto minutes = total_minutes % 60;
    const auto hours = total_minutes / 60;

    char buffer[32]{};
    if (hours > 0) {
        std::snprintf(buffer, sizeof(buffer), "%llu:%02llu:%02llu.%03llu",
            (unsigned long long)hours,
            (unsigned long long)minutes,
            (unsigned long long)secs,
            (unsigned long long)milliseconds);
    }
    else {
        std::snprintf(buffer, sizeof(buffer), "%02llu:%02llu.%03llu",
            (unsigned long long)minutes,
            (unsigned long long)secs,
            (unsigned long long)milliseconds);
    }

    return buffer;
}

std::string truncate_overlay_text(const std::string& text, size_t max_length) {
    if (text.size() <= max_length) {
        return text;
    }

    if (max_length <= 3) {
        return text.substr(0, max_length);
    }

    return text.substr(0, max_length - 3) + "...";
}

ImVec2 get_render_screen_size_safe() {
    auto* render = devil4_sdk::get_sRender();
    if (!render) {
        return {};
    }

    return ImVec2(render->screenRes.x, render->screenRes.y);
}

const MacroFrame* get_current_playback_frame() {
    if (Macro::playback_current_frame_index == INVALID_PLAYBACK_FRAME_INDEX ||
        Macro::playback_current_frame_index >= Macro::playback_frames.size()) {
        return nullptr;
    }

    return &Macro::playback_frames[Macro::playback_current_frame_index];
}

const MacroSourceLine* get_current_playback_source_line() {
    const auto* frame = get_current_playback_frame();
    if (!frame || frame->source_line_index == INVALID_MACRO_SOURCE_LINE_INDEX ||
        frame->source_line_index >= Macro::playback_source_lines.size()) {
        return nullptr;
    }

    return &Macro::playback_source_lines[frame->source_line_index];
}

const MacroSourceLine* get_source_line_for_frame(const MacroFrame& frame) {
    if (frame.source_line_index == INVALID_MACRO_SOURCE_LINE_INDEX ||
        frame.source_line_index >= Macro::playback_source_lines.size()) {
        return nullptr;
    }

    return &Macro::playback_source_lines[frame.source_line_index];
}

const MacroSourceLine* get_next_playback_source_line() {
    uint32_t start_frame_index = Macro::playback_frame_index;
    uint32_t current_source_line_index = INVALID_MACRO_SOURCE_LINE_INDEX;

    if (Macro::playback_current_frame_index != INVALID_PLAYBACK_FRAME_INDEX &&
        Macro::playback_current_frame_index < Macro::playback_frames.size()) {
        start_frame_index = Macro::playback_current_frame_index + 1;
        current_source_line_index = Macro::playback_frames[Macro::playback_current_frame_index].source_line_index;
    }

    for (uint32_t frame_index = start_frame_index; frame_index < Macro::playback_frames.size(); ++frame_index) {
        const auto& frame = Macro::playback_frames[frame_index];
        if (frame.source_line_index == INVALID_MACRO_SOURCE_LINE_INDEX ||
            frame.source_line_index == current_source_line_index) {
            continue;
        }

        return get_source_line_for_frame(frame);
    }

    return nullptr;
}

std::string format_overlay_source_line(const char* prefix, const MacroSourceLine* source_line) {
    if (!source_line) {
        return std::string(prefix) + "end";
    }

    char line_prefix[40]{};
    std::snprintf(line_prefix, sizeof(line_prefix), "%sL%u  ", prefix, source_line->line_number);
    return std::string(line_prefix) + source_line->text;
}

const char* overlay_button_name(uint32_t button) {
    switch (button) {
    case PAD_BUTTON_SELECT:
        return "BACK/SELECT";
    case PAD_BUTTON_L3:
        return "L3";
    case PAD_BUTTON_R3:
        return "R3";
    case PAD_BUTTON_START:
        return "START";
    case PAD_BUTTON_DPAD_UP:
        return "DPAD_UP";
    case PAD_BUTTON_DPAD_RIGHT:
        return "DPAD_RIGHT";
    case PAD_BUTTON_DPAD_DOWN:
        return "DPAD_DOWN";
    case PAD_BUTTON_DPAD_LEFT:
        return "DPAD_LEFT";
    case PAD_BUTTON_L1:
        return "L1/LB";
    case PAD_BUTTON_R1:
        return "R1/RB";
    case PAD_BUTTON_L2:
        return "L2/LT";
    case PAD_BUTTON_R2:
        return "R2/RT";
    case PAD_BUTTON_Y:
        return "Y/TRIANGLE";
    case PAD_BUTTON_B:
        return "B/CIRCLE";
    case PAD_BUTTON_A:
        return "A/CROSS";
    case PAD_BUTTON_X:
        return "X/SQUARE";
    default:
        return nullptr;
    }
}

const char* overlay_action_name(uint32_t action_index) {
    switch (action_index) {
    case MACRO_ACTION_MELEE:
        return "MELEE";
    case MACRO_ACTION_GUN:
        return "GUN";
    case MACRO_ACTION_EXCEED:
        return "EXCEED";
    case MACRO_ACTION_JUMP:
        return "JUMP";
    case MACRO_ACTION_BRINGER:
        return "BRINGER";
    case MACRO_ACTION_STYLE_ACTION:
        return "STYLE_ACTION";
    case MACRO_ACTION_DEVIL_TRIGGER:
        return "DEVIL_TRIGGER";
    case MACRO_ACTION_LOCK_ON:
        return "LOCK_ON";
    case MACRO_ACTION_CHANGE_GUN:
        return "CHANGE_GUN";
    case MACRO_ACTION_CHANGE_SWORD:
        return "CHANGE_SWORD";
    case MACRO_ACTION_TAUNT:
        return "TAUNT";
    case MACRO_ACTION_CHANGE_TARGET:
        return "CHANGE_TARGET";
    case MACRO_ACTION_RESET_CAMERA:
        return "RESET_CAMERA";
    default:
        return nullptr;
    }
}

void append_overlay_part(std::vector<std::string>& parts, const char* label) {
    if (label && *label) {
        parts.emplace_back(label);
    }
}

void append_overlay_analog_parts(std::vector<std::string>& parts, const MacroFrame& frame) {
    if (frame.has_left_analog) {
        const bool walking_x = std::abs((int)frame.left_x) > 0 && std::abs((int)frame.left_x) < 100;
        const bool walking_y = std::abs((int)frame.left_y) > 0 && std::abs((int)frame.left_y) < 100;

        if (frame.left_y > 0) {
            append_overlay_part(parts, walking_y ? "WALK_FORWARD" : "MOVE_FORWARD");
        }
        else if (frame.left_y < 0) {
            append_overlay_part(parts, walking_y ? "WALK_BACK" : "MOVE_BACK");
        }

        if (frame.left_x > 0) {
            append_overlay_part(parts, walking_x ? "WALK_RIGHT" : "MOVE_RIGHT");
        }
        else if (frame.left_x < 0) {
            append_overlay_part(parts, walking_x ? "WALK_LEFT" : "MOVE_LEFT");
        }
    }

    if (frame.has_right_analog) {
        if (frame.right_y > 0) {
            append_overlay_part(parts, "CAMERA_UP");
        }
        else if (frame.right_y < 0) {
            append_overlay_part(parts, "CAMERA_DOWN");
        }

        if (frame.right_x > 0) {
            append_overlay_part(parts, "CAMERA_RIGHT");
        }
        else if (frame.right_x < 0) {
            append_overlay_part(parts, "CAMERA_LEFT");
        }
    }
}

std::string join_overlay_parts(const std::vector<std::string>& parts) {
    if (parts.empty()) {
        return "none";
    }

    std::string result{};
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) {
            result += " + ";
        }
        result += parts[i];
    }
    return result;
}

std::string format_overlay_active_input(const MacroFrame* frame) {
    if (!frame) {
        return "Held: none";
    }

    std::vector<std::string> parts{};

    for (uint32_t action_index = 0; action_index < MACRO_ACTION_COUNT; ++action_index) {
        if ((frame->actions & MACRO_ACTION_BIT(action_index)) != 0) {
            append_overlay_part(parts, overlay_action_name(action_index));
        }
    }

    constexpr uint32_t button_order[] = {
        PAD_BUTTON_L1,
        PAD_BUTTON_R1,
        PAD_BUTTON_L2,
        PAD_BUTTON_R2,
        PAD_BUTTON_Y,
        PAD_BUTTON_B,
        PAD_BUTTON_A,
        PAD_BUTTON_X,
        PAD_BUTTON_DPAD_UP,
        PAD_BUTTON_DPAD_RIGHT,
        PAD_BUTTON_DPAD_DOWN,
        PAD_BUTTON_DPAD_LEFT,
        PAD_BUTTON_SELECT,
        PAD_BUTTON_START,
        PAD_BUTTON_L3,
        PAD_BUTTON_R3,
    };

    for (const auto button : button_order) {
        if ((frame->buttons & button) != 0) {
            append_overlay_part(parts, overlay_button_name(button));
        }
    }

    append_overlay_analog_parts(parts, *frame);

    if (frame->screen_pause) {
        append_overlay_part(parts, "SCREEN_FREEZE");
    }
    if (frame->screen_resume) {
        append_overlay_part(parts, "SCREEN_RESUME");
    }
    if (frame->screen_pause_toggle) {
        append_overlay_part(parts, "SCREEN_TOGGLE");
    }
    if (frame->character_switch) {
        append_overlay_part(parts, "CHARACTER_SWITCH");
    }
    if (frame->one_hit_kill_toggle) {
        append_overlay_part(parts, "ONE_HIT_KILL_TOGGLE");
    }
    else if (frame->one_hit_kill_set) {
        append_overlay_part(parts, frame->one_hit_kill_value ? "ONE_HIT_KILL_ON" : "ONE_HIT_KILL_OFF");
    }

    return std::string("Held: ") + join_overlay_parts(parts);
}

struct MacroOverlayPalette {
    ImVec4 accent{};
    ImVec4 highlight{};
    ImVec4 body{};
    ImVec4 next{};
    ImVec4 held{};
    ImVec4 progress{};
};

MacroOverlayPalette overlay_palette_for_role(uint32_t role, bool playback_queued) {
    if (role == MACRO_CHARACTER_DANTE) {
        return {
            ImVec4(1.0f, 0.22f, 0.16f, 0.98f),
            ImVec4(1.0f, 0.74f, 0.36f, 0.98f),
            ImVec4(1.0f, 0.97f, 0.94f, 0.96f),
            ImVec4(1.0f, 0.70f, 0.62f, 0.90f),
            ImVec4(1.0f, 0.84f, 0.52f, 0.96f),
            ImVec4(0.98f, 0.82f, 0.70f, 0.90f),
        };
    }

    if (role == MACRO_CHARACTER_NERO) {
        return {
            ImVec4(0.20f, 0.68f, 1.0f, 0.98f),
            ImVec4(0.72f, 0.95f, 1.0f, 0.98f),
            ImVec4(0.94f, 0.98f, 1.0f, 0.96f),
            ImVec4(0.64f, 0.84f, 1.0f, 0.90f),
            ImVec4(0.78f, 0.96f, 1.0f, 0.96f),
            ImVec4(0.78f, 0.90f, 1.0f, 0.90f),
        };
    }

    return {
        ImVec4(0.55f, 0.75f, 1.0f, 0.96f),
        ImVec4(0.95f, 0.96f, 1.0f, 0.98f),
        ImVec4(1.0f, 1.0f, 1.0f, 0.94f),
        ImVec4(0.82f, 0.88f, 0.95f, 0.86f),
        ImVec4(0.92f, 0.94f, 1.0f, 0.92f),
        ImVec4(0.82f, 0.88f, 0.95f, 0.86f),
    };
}

void draw_overlay_text(const std::string& text, const ImVec4& color) {
    const ImVec2 pos = ImGui::GetCursorPos();
    ImGui::SetCursorPos(ImVec2(pos.x + 3.0f, pos.y + 3.0f));
    ImGui::TextColored(ImVec4(0.0f, 0.0f, 0.0f, color.w * 0.75f), "%s", text.c_str());
    ImGui::SetCursorPos(pos);
    ImGui::TextColored(color, "%s", text.c_str());
}

void draw_overlay_progress_bar(float progress, const ImVec4& color, const ImVec4& highlight) {
    progress = std::clamp(progress, 0.0f, 1.0f);

    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const ImVec2 size(width, 11.0f);
    auto* draw_list = ImGui::GetWindowDrawList();

    const ImVec2 end(pos.x + size.x, pos.y + size.y);
    const float fill_width = size.x * progress;
    const ImVec2 fill_end(pos.x + fill_width, pos.y + size.y);

    draw_list->AddRectFilled(pos, end, ImColor(0, 0, 0, 150), 5.0f);
    draw_list->AddRect(pos, end, ImColor(255, 255, 255, 65), 5.0f);
    if (fill_width > 0.0f) {
        draw_list->AddRectFilled(pos, fill_end, ImColor(color), 5.0f);
        draw_list->AddRectFilled(
            ImVec2(pos.x, pos.y + 1.0f),
            ImVec2(fill_end.x, pos.y + 4.0f),
            ImColor(highlight),
            5.0f);
        draw_list->AddRectFilled(
            ImVec2(std::max(pos.x, fill_end.x - 3.0f), pos.y),
            fill_end,
            ImColor(255, 255, 255, 110),
            5.0f);
    }
    ImGui::Dummy(size);
}

void draw_macro_playback_overlay() {
    if (!Macro::mod_enabled || !Macro::playback_overlay_enabled) {
        return;
    }

    const bool playback_queued = playback_delay_pending_clip_index != INVALID_CLIP_INDEX ||
        snapshot_switch_pending_clip_index != INVALID_CLIP_INDEX ||
        (macro_setup_load_pending() && macro_setup_load.play_after_load_clip_index != INVALID_CLIP_INDEX);
    if (!Macro::playback_enabled && !playback_queued) {
        return;
    }

    const ImVec2 screen_size = get_render_screen_size_safe();
    if (screen_size.x <= 0.0f || screen_size.y <= 0.0f) {
        return;
    }

    const uint32_t total_ticks = (uint32_t)Macro::playback_frames.size();
    uint32_t current_tick = 0;
    if (Macro::playback_current_frame_index != INVALID_PLAYBACK_FRAME_INDEX &&
        Macro::playback_current_frame_index < Macro::playback_frames.size()) {
        current_tick = Macro::playback_current_frame_index + 1;
    }
    else {
        current_tick = std::min(Macro::playback_frame_index, total_ticks);
    }

    const float progress = total_ticks > 0 ? (float)current_tick / (float)total_ticks : 0.0f;
    const auto palette = overlay_palette_for_role(playback_action_resolution_role(), playback_queued);

    std::string clip_label = "Macro clip";
    if (Macro::loaded_clip_index < Macro::playback_clips.size()) {
        clip_label = clip_display_label(Macro::playback_clips[Macro::loaded_clip_index], Macro::loaded_clip_index);
    }

    const auto* current_frame = get_current_playback_frame();
    std::string header_label{};
    {
        char buffer[48]{};
        std::snprintf(buffer, sizeof(buffer), "   %.0f%%", progress * 100.0f);
        header_label = std::string("Macro: ") + clip_label + buffer;
    }

    std::string now_label{};
    std::string next_label{};
    if (macro_setup_load_pending()) {
        now_label = std::string("Now:  ") + macro_setup_load_label();
        next_label = macro_setup_load.play_after_load_clip_index == INVALID_CLIP_INDEX
            ? "Next: finish loading Setup"
            : "Next: play selected macro";
    }
    else if (snapshot_switch_pending_ticks > 0) {
        char buffer[128]{};
        std::snprintf(
            buffer,
            sizeof(buffer),
            "Snapshot switch: waiting for %s",
            character_role_label(position_snapshot.player_character_role));
        now_label = std::string("Now:  ") + buffer;
        next_label = snapshot_switch_pending_clip_index == INVALID_CLIP_INDEX ? "Next: load Snapshot" : "Next: load Snapshot, then play macro";
    }
    else if (playback_queued) {
        char buffer[128]{};
        std::snprintf(
            buffer,
            sizeof(buffer),
            "%s delay: %u ticks",
            playback_delay_pending_uses_setup ? "Setup" : "Snapshot",
            playback_delay_pending_ticks);
        now_label = std::string("Now:  ") + buffer;
        next_label = "Next: first macro line";
    }
    else if (const auto* source_line = get_current_playback_source_line()) {
        now_label = format_overlay_source_line("Now:  ", source_line);
        next_label = format_overlay_source_line("Next: ", get_next_playback_source_line());
    }
    else {
        now_label = "Now: waiting for first playback tick";
        next_label = format_overlay_source_line("Next: ", get_next_playback_source_line());
    }
    now_label = truncate_overlay_text(now_label, 120);
    next_label = truncate_overlay_text(next_label, 120);

    const auto held_label = truncate_overlay_text(format_overlay_active_input(current_frame), 120);

    std::string progress_label{};
    {
        char buffer[128]{};
        const auto playback_time = format_playback_time(get_playback_elapsed_seconds());
        std::snprintf(buffer, sizeof(buffer), "Progress: tick %u / %u   %s", current_tick, total_ticks, playback_time.c_str());
        progress_label = buffer;
    }

    if (current_frame) {
        if (current_frame->wait_condition != MACRO_WAIT_NONE && current_frame->wait_max_ticks != 0) {
            char wait_buffer[64]{};
            std::snprintf(wait_buffer, sizeof(wait_buffer), "   wait %u / %u", current_frame->wait_elapsed_ticks, current_frame->wait_max_ticks);
            progress_label += wait_buffer;
        }
    }

    ImGui::SetNextWindowPos(ImVec2(screen_size.x * 0.5f, screen_size.y * 0.76f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(screen_size.x * 0.72f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.0f);

    constexpr ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoInputs |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_AlwaysAutoResize;

    ImGui::Begin("MacroPlaybackOverlay", nullptr, flags);
    ImGui::UpdateCurrentFontSize(1.18f * ImGui::GetStyle().FontSizeBase);
    draw_overlay_text(truncate_overlay_text(header_label, 108), palette.accent);
    draw_overlay_progress_bar(progress, palette.accent, palette.highlight);
    draw_overlay_text(now_label, palette.body);
    draw_overlay_text(next_label, palette.next);
    draw_overlay_text(held_label, palette.held);
    draw_overlay_text(progress_label, palette.progress);
    ImGui::UpdateCurrentFontSize(0.0f);
    ImGui::End();
}

std::string format_vec3_short(const Vector3f& value) {
    char buffer[96]{};
    std::snprintf(buffer, sizeof(buffer), "%.1f / %.1f / %.1f", value.x, value.y, value.z);
    return buffer;
}

float distance_between(const Vector3f& a, const Vector3f& b) {
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    const float dz = a.z - b.z;
    return std::sqrt((dx * dx) + (dy * dy) + (dz * dz));
}

bool infer_playback_slot_from_path(const std::string& saved_path, uint32_t& slot_out) {
    refresh_playback_file_choices();

    const auto trimmed_path = trim_copy(saved_path);
    if (trimmed_path.empty()) {
        slot_out = PLAYBACK_SLOT_MAIN;
        return true;
    }

    auto find_slot_by_filename = [&](const std::string& filename) {
        const auto filename_lower = lowercase_copy(filename);
        for (uint32_t slot = 0; slot < playback_file_choices.size(); ++slot) {
            if (lowercase_copy(playback_file_choices[slot]) == filename_lower) {
                slot_out = slot;
                return true;
            }
        }

        return false;
    };

    if (!is_absolute_path(trimmed_path)) {
        const auto filename = path_filename_lower(trimmed_path);
        if (find_slot_by_filename(filename)) {
            return true;
        }
        if (filename == lowercase_copy(DEFAULT_PLAYBACK_FILE) && !playback_file_choices.empty()) {
            slot_out = PLAYBACK_SLOT_MAIN;
            return true;
        }
        return false;
    }

    const auto game_directory = lowercase_copy(get_game_directory());
    if (game_directory.empty() || path_directory_lower(trimmed_path) != game_directory) {
        return false;
    }

    const auto filename = path_filename_lower(trimmed_path);
    if (!is_macro_text_filename(filename)) {
        return false;
    }

    return find_slot_by_filename(filename);
}

std::string trim_copy(const std::string& value) {
    const auto first = std::find_if_not(value.begin(), value.end(), [](unsigned char c) {
        return std::isspace(c) != 0;
    });

    const auto last = std::find_if_not(value.rbegin(), value.rend(), [](unsigned char c) {
        return std::isspace(c) != 0;
    }).base();

    if (first >= last) {
        return {};
    }

    return std::string(first, last);
}

std::string normalize_button_token(std::string token) {
    token = trim_copy(token);
    std::transform(token.begin(), token.end(), token.begin(), [](unsigned char c) {
        return (char)std::toupper(c);
    });

    for (auto& c : token) {
        if (c == '-' || c == ' ') {
            c = '_';
        }
    }

    return token;
}

bool is_modifier_vkey(uint32_t vkey) {
    return vkey == VK_SHIFT || vkey == VK_CONTROL || vkey == VK_MENU ||
        vkey == VK_LSHIFT || vkey == VK_RSHIFT ||
        vkey == VK_LCONTROL || vkey == VK_RCONTROL ||
        vkey == VK_LMENU || vkey == VK_RMENU;
}

bool parse_hotkey_token(const std::string& token, uint32_t& vkey) {
    const auto normalized = normalize_button_token(token);
    if (normalized.empty()) {
        return false;
    }

    if (normalized.size() == 1) {
        const auto c = normalized[0];
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) {
            vkey = (uint32_t)c;
            return true;
        }
    }

    if (normalized[0] == 'F' && normalized.size() <= 3) {
        uint32_t function_index = 0;
        if (parse_integer(normalized.substr(1), function_index) && function_index >= 1 && function_index <= 24) {
            vkey = VK_F1 + function_index - 1;
            return true;
        }
    }

    if (normalized.rfind("NUMPAD", 0) == 0 && normalized.size() == 7) {
        const auto c = normalized[6];
        if (c >= '0' && c <= '9') {
            vkey = VK_NUMPAD0 + (c - '0');
            return true;
        }
    }

    static const std::pair<const char*, uint32_t> hotkey_tokens[] = {
        {"CTRL", VK_CONTROL},
        {"CONTROL", VK_CONTROL},
        {"LCTRL", VK_LCONTROL},
        {"LCONTROL", VK_LCONTROL},
        {"RCTRL", VK_RCONTROL},
        {"RCONTROL", VK_RCONTROL},
        {"SHIFT", VK_SHIFT},
        {"LSHIFT", VK_LSHIFT},
        {"RSHIFT", VK_RSHIFT},
        {"ALT", VK_MENU},
        {"LALT", VK_LMENU},
        {"RALT", VK_RMENU},
        {"SPACE", VK_SPACE},
        {"TAB", VK_TAB},
        {"ENTER", VK_RETURN},
        {"RETURN", VK_RETURN},
        {"ESC", VK_ESCAPE},
        {"ESCAPE", VK_ESCAPE},
        {"BACKSPACE", VK_BACK},
        {"INSERT", VK_INSERT},
        {"DELETE", VK_DELETE},
        {"HOME", VK_HOME},
        {"END", VK_END},
        {"PAGEUP", VK_PRIOR},
        {"PGUP", VK_PRIOR},
        {"PAGEDOWN", VK_NEXT},
        {"PGDOWN", VK_NEXT},
        {"UP", VK_UP},
        {"DOWN", VK_DOWN},
        {"LEFT", VK_LEFT},
        {"RIGHT", VK_RIGHT},
        {"PAUSE", VK_PAUSE},
    };

    for (const auto& entry : hotkey_tokens) {
        if (normalized == entry.first) {
            vkey = entry.second;
            return true;
        }
    }

    return false;
}

bool parse_hotkey_binds(const std::string& expression, std::vector<uint32_t>& binds) {
    binds.clear();

    const auto trimmed_expression = trim_copy(expression);
    if (trimmed_expression.empty()) {
        return true;
    }

    std::vector<uint32_t> modifiers{};
    std::vector<uint32_t> triggers{};
    std::istringstream stream{ trimmed_expression };
    std::string token{};
    while (std::getline(stream, token, '+')) {
        token = trim_copy(token);
        if (token.empty()) {
            return false;
        }

        uint32_t vkey = 0;
        if (!parse_hotkey_token(token, vkey)) {
            return false;
        }

        auto push_unique = [](std::vector<uint32_t>& target, uint32_t value) {
            if (std::find(target.begin(), target.end(), value) == target.end()) {
                target.push_back(value);
            }
        };

        if (is_modifier_vkey(vkey)) {
            push_unique(modifiers, vkey);
        }
        else {
            push_unique(triggers, vkey);
        }
    }

    if (triggers.empty()) {
        return false;
    }

    binds = modifiers;
    binds.insert(binds.end(), triggers.begin(), triggers.end());
    return true;
}

bool parse_integer(const std::string& token, uint32_t& value) {
    if (token.empty()) {
        return false;
    }

    char* end = nullptr;
    const auto parsed = std::strtoul(token.c_str(), &end, 0);
    if (end == token.c_str() || *end != '\0') {
        return false;
    }

    value = (uint32_t)parsed;
    return true;
}

bool parse_float(const std::string& token, float& value) {
    if (token.empty()) {
        return false;
    }

    char* end = nullptr;
    const auto parsed = std::strtof(token.c_str(), &end);
    if (end == token.c_str() || *end != '\0') {
        return false;
    }

    value = parsed;
    return true;
}

bool parse_button_name(const std::string& token, uint32_t& button) {
    const auto normalized = normalize_button_token(token);

    if (normalized.empty() || normalized == "NONE" || normalized == "0") {
        button = 0;
        return true;
    }

    if (normalized.rfind("0X", 0) == 0) {
        return parse_integer(normalized, button);
    }

    static const std::pair<const char*, uint32_t> buttons[] = {
        {"SELECT", PAD_BUTTON_SELECT},
        {"SELECT_BUTTON", PAD_BUTTON_SELECT},
        {"BACK", PAD_BUTTON_SELECT},
        {"BACK_BUTTON", PAD_BUTTON_SELECT},
        {"VIEW", PAD_BUTTON_SELECT},
        {"SHARE", PAD_BUTTON_SELECT},
        {"SHARE_BUTTON", PAD_BUTTON_SELECT},

        {"LS", PAD_BUTTON_L3},
        {"L3", PAD_BUTTON_L3},
        {"LEFT_STICK_CLICK", PAD_BUTTON_L3},
        {"LEFTSTICK_CLICK", PAD_BUTTON_L3},

        {"RS", PAD_BUTTON_R3},
        {"R3", PAD_BUTTON_R3},
        {"RIGHT_STICK_CLICK", PAD_BUTTON_R3},
        {"RIGHTSTICK_CLICK", PAD_BUTTON_R3},

        {"START", PAD_BUTTON_START},
        {"START_BUTTON", PAD_BUTTON_START},
        {"PAUSE", PAD_BUTTON_START},
        {"PAUSE_MENU", PAD_BUTTON_START},
        {"PAVSE", PAD_BUTTON_START},
        {"PAVSE_MENU", PAD_BUTTON_START},
        {"MENU", PAD_BUTTON_START},
        {"START_MENU", PAD_BUTTON_START},
        {"OPTIONS", PAD_BUTTON_START},
        {"OPTIONS_BUTTON", PAD_BUTTON_START},
        {"ESC", PAD_BUTTON_START},
        {"ESCAPE", PAD_BUTTON_START},

        {"DPAD_UP", PAD_BUTTON_DPAD_UP},
        {"D_PAD_UP", PAD_BUTTON_DPAD_UP},
        {"UP", PAD_BUTTON_DPAD_UP},
        {"CHANGE_STYLE_TS", PAD_BUTTON_DPAD_UP},
        {"CHANGE_STYLE_TRICKSTER", PAD_BUTTON_DPAD_UP},
        {"DPAD_RIGHT", PAD_BUTTON_DPAD_RIGHT},
        {"D_PAD_RIGHT", PAD_BUTTON_DPAD_RIGHT},
        {"RIGHT", PAD_BUTTON_DPAD_RIGHT},
        {"CHANGE_STYLE_SM", PAD_BUTTON_DPAD_RIGHT},
        {"CHANGE_STYLE_SWORDMASTER", PAD_BUTTON_DPAD_RIGHT},
        {"CHANGE_STYLE_SWORD_MASTER", PAD_BUTTON_DPAD_RIGHT},
        {"DPAD_DOWN", PAD_BUTTON_DPAD_DOWN},
        {"D_PAD_DOWN", PAD_BUTTON_DPAD_DOWN},
        {"DOWN", PAD_BUTTON_DPAD_DOWN},
        {"CHANGE_STYLE_RG", PAD_BUTTON_DPAD_DOWN},
        {"CHANGE_STYLE_ROYALGUARD", PAD_BUTTON_DPAD_DOWN},
        {"CHANGE_STYLE_ROYAL_GUARD", PAD_BUTTON_DPAD_DOWN},
        {"DPAD_LEFT", PAD_BUTTON_DPAD_LEFT},
        {"D_PAD_LEFT", PAD_BUTTON_DPAD_LEFT},
        {"LEFT", PAD_BUTTON_DPAD_LEFT},
        {"CHANGE_STYLE_GS", PAD_BUTTON_DPAD_LEFT},
        {"CHANGE_STYLE_GUNSLINGER", PAD_BUTTON_DPAD_LEFT},
        {"CHANGE_STYLE_GUN_SLINGER", PAD_BUTTON_DPAD_LEFT},

        {"L1", PAD_BUTTON_L1},
        {"LB", PAD_BUTTON_L1},
        {"LEFT_BUMPER", PAD_BUTTON_L1},
        {"R1", PAD_BUTTON_R1},
        {"RB", PAD_BUTTON_R1},
        {"RIGHT_BUMPER", PAD_BUTTON_R1},
        {"L2", PAD_BUTTON_L2},
        {"LT", PAD_BUTTON_L2},
        {"LEFT_TRIGGER", PAD_BUTTON_L2},
        {"R2", PAD_BUTTON_R2},
        {"RT", PAD_BUTTON_R2},
        {"RIGHT_TRIGGER", PAD_BUTTON_R2},

        {"Y", PAD_BUTTON_Y},
        {"Y_BUTTON", PAD_BUTTON_Y},
        {"TRIANGLE", PAD_BUTTON_Y},
        {"TRI", PAD_BUTTON_Y},
        {"B", PAD_BUTTON_B},
        {"B_BUTTON", PAD_BUTTON_B},
        {"CIRCLE", PAD_BUTTON_B},
        {"O", PAD_BUTTON_B},
        {"A", PAD_BUTTON_A},
        {"A_BUTTON", PAD_BUTTON_A},
        {"CROSS", PAD_BUTTON_A},
        {"X", PAD_BUTTON_X},
        {"X_BUTTON", PAD_BUTTON_X},
        {"SQUARE", PAD_BUTTON_X},
        {"SQ", PAD_BUTTON_X},
    };

    for (const auto& entry : buttons) {
        if (normalized == entry.first) {
            button = entry.second;
            return true;
        }
    }

    return false;
}

bool parse_gamepad_hotkey_button_expression(const std::string& expression, uint32_t& button) {
    button = 0;
    const auto trimmed_expression = trim_copy(expression);
    if (trimmed_expression.empty()) {
        return true;
    }

    std::istringstream stream{ trimmed_expression };
    std::string token{};
    while (std::getline(stream, token, '/')) {
        token = trim_copy(token);
        if (token.empty()) {
            return false;
        }

        uint32_t parsed_button = 0;
        if (!parse_button_name(token, parsed_button) || sanitize_gamepad_hotkey_button(parsed_button, 0) == 0) {
            return false;
        }

        if (button == 0) {
            button = parsed_button;
        }
        else if (button != parsed_button) {
            return false;
        }
    }

    return button != 0;
}

bool parse_action_name(const std::string& token, uint32_t& action_index) {
    const auto normalized = normalize_button_token(token);

    static const std::pair<const char*, uint32_t> actions[] = {
        {"MELEE", MACRO_ACTION_MELEE},
        {"MELEE_ATTACK", MACRO_ACTION_MELEE},
        {"SWORD_ATTACK", MACRO_ACTION_MELEE},
        {"ATTACK", MACRO_ACTION_MELEE},
        {"GUN", MACRO_ACTION_GUN},
        {"GUN_ATTACK", MACRO_ACTION_GUN},
        {"SHOOT", MACRO_ACTION_GUN},
        {"FIRE", MACRO_ACTION_GUN},
        {"EXCEED", MACRO_ACTION_EXCEED},
        {"NERO_EXCEED", MACRO_ACTION_EXCEED},
        {"EXCEED_INPUT", MACRO_ACTION_EXCEED},
        {"JUMP", MACRO_ACTION_JUMP},
        {"BRINGER", MACRO_ACTION_BRINGER},
        {"DEVIL_BRINGER", MACRO_ACTION_BRINGER},
        {"STYLE_ACTION", MACRO_ACTION_STYLE_ACTION},
        {"STYLE_BUTTON", MACRO_ACTION_STYLE_ACTION},
        {"DEVIL_TRIGGER", MACRO_ACTION_DEVIL_TRIGGER},
        {"DT", MACRO_ACTION_DEVIL_TRIGGER},
        {"LOCK_ON", MACRO_ACTION_LOCK_ON},
        {"LOCKON", MACRO_ACTION_LOCK_ON},
        {"LOCK", MACRO_ACTION_LOCK_ON},
        {"TARGET_LOCK", MACRO_ACTION_LOCK_ON},
        {"CHANGE_GUN", MACRO_ACTION_CHANGE_GUN},
        {"GUN_CHANGE", MACRO_ACTION_CHANGE_GUN},
        {"DANTE_CHANGE_GUN", MACRO_ACTION_CHANGE_GUN},
        {"CHANGE_SWORD", MACRO_ACTION_CHANGE_SWORD},
        {"SWORD_CHANGE", MACRO_ACTION_CHANGE_SWORD},
        {"DANTE_CHANGE_SWORD", MACRO_ACTION_CHANGE_SWORD},
        {"TAUNT", MACRO_ACTION_TAUNT},
        {"CHANGE_TARGET", MACRO_ACTION_CHANGE_TARGET},
        {"TARGET_CHANGE", MACRO_ACTION_CHANGE_TARGET},
        {"CYCLE_TARGET", MACRO_ACTION_CHANGE_TARGET},
        {"NEXT_TARGET", MACRO_ACTION_CHANGE_TARGET},
        {"RESET_CAMERA", MACRO_ACTION_RESET_CAMERA},
        {"CAMERA_RESET", MACRO_ACTION_RESET_CAMERA},
        {"CENTER_CAMERA", MACRO_ACTION_RESET_CAMERA},
    };

    for (const auto& entry : actions) {
        if (normalized == entry.first) {
            action_index = entry.second;
            return true;
        }
    }

    return false;
}

bool is_l2_button_token(const std::string& normalized) {
    return normalized == "L2" || normalized == "LT" || normalized == "LEFT_TRIGGER";
}

struct MacroButtonChoice {
    const char* label;
    uint32_t button;
};

const MacroButtonChoice* macro_button_choices(size_t& count) {
    static const MacroButtonChoice choices[] = {
        {"Y / TRIANGLE", PAD_BUTTON_Y},
        {"X / SQUARE", PAD_BUTTON_X},
        {"A / CROSS", PAD_BUTTON_A},
        {"B / CIRCLE", PAD_BUTTON_B},
        {"LB / L1", PAD_BUTTON_L1},
        {"RB / R1", PAD_BUTTON_R1},
        {"LT / L2", PAD_BUTTON_L2},
        {"RT / R2", PAD_BUTTON_R2},
        {"LS / L3", PAD_BUTTON_L3},
        {"RS / R3", PAD_BUTTON_R3},
        {"START / OPTIONS", PAD_BUTTON_START},
        {"BACK / SHARE", PAD_BUTTON_SELECT},
        {"D-Pad Up", PAD_BUTTON_DPAD_UP},
        {"D-Pad Right", PAD_BUTTON_DPAD_RIGHT},
        {"D-Pad Down", PAD_BUTTON_DPAD_DOWN},
        {"D-Pad Left", PAD_BUTTON_DPAD_LEFT},
    };
    count = sizeof(choices) / sizeof(choices[0]);
    return choices;
}

const char* macro_button_label(uint32_t button) {
    size_t count = 0;
    const auto* choices = macro_button_choices(count);
    for (size_t i = 0; i < count; ++i) {
        if (choices[i].button == button) {
            return choices[i].label;
        }
    }
    return "Unknown";
}

uint32_t sanitize_macro_button(uint32_t button, uint32_t fallback) {
    size_t count = 0;
    const auto* choices = macro_button_choices(count);
    for (size_t i = 0; i < count; ++i) {
        if (choices[i].button == button) {
            return button;
        }
    }
    return fallback;
}

struct MacroActionChoice {
    const char* nero_config_key;
    const char* dante_config_key;
    const char* label;
    uint32_t default_nero_button;
    uint32_t default_dante_button;
};

const MacroActionChoice* macro_action_choices(size_t& count) {
    static const MacroActionChoice choices[MACRO_ACTION_COUNT] = {
        {"keyboard_macro_nero_action_melee", "keyboard_macro_dante_action_melee", "MELEE", PAD_BUTTON_Y, PAD_BUTTON_Y},
        {"keyboard_macro_nero_action_gun", "keyboard_macro_dante_action_gun", "GUN", PAD_BUTTON_X, PAD_BUTTON_X},
        {"keyboard_macro_nero_action_exceed", nullptr, "EXCEED", PAD_BUTTON_L2, 0},
        {"keyboard_macro_nero_action_jump", "keyboard_macro_dante_action_jump", "JUMP", PAD_BUTTON_A, PAD_BUTTON_A},
        {"keyboard_macro_nero_action_bringer", nullptr, "BRINGER", PAD_BUTTON_B, 0},
        {nullptr, "keyboard_macro_dante_action_style_action", "STYLE_ACTION", 0, PAD_BUTTON_B},
        {"keyboard_macro_nero_action_devil_trigger", "keyboard_macro_dante_action_devil_trigger", "DEVIL_TRIGGER", PAD_BUTTON_L1, PAD_BUTTON_L1},
        {"keyboard_macro_nero_action_lock_on", "keyboard_macro_dante_action_lock_on", "LOCK_ON", PAD_BUTTON_R1, PAD_BUTTON_R1},
        {nullptr, "keyboard_macro_dante_action_change_gun", "CHANGE_GUN", 0, PAD_BUTTON_L2},
        {nullptr, "keyboard_macro_dante_action_change_sword", "CHANGE_SWORD", 0, PAD_BUTTON_R2},
        {"keyboard_macro_nero_action_taunt", "keyboard_macro_dante_action_taunt", "TAUNT", PAD_BUTTON_SELECT, PAD_BUTTON_SELECT},
        {"keyboard_macro_nero_action_change_target", "keyboard_macro_dante_action_change_target", "CHANGE_TARGET", PAD_BUTTON_L3, PAD_BUTTON_L3},
        {"keyboard_macro_nero_action_reset_camera", "keyboard_macro_dante_action_reset_camera", "RESET_CAMERA", PAD_BUTTON_R3, PAD_BUTTON_R3},
    };
    count = sizeof(choices) / sizeof(choices[0]);
    return choices;
}

const char* character_role_label(uint32_t role) {
    switch (role) {
    case MACRO_CHARACTER_NERO:
        return "Nero";
    case MACRO_CHARACTER_DANTE:
        return "Dante";
    default:
        return "Unknown";
    }
}

bool parse_character_role(const std::string& expression, uint32_t& role) {
    const auto normalized = normalize_button_token(expression);
    if (normalized == "NERO" || normalized == "N") {
        role = MACRO_CHARACTER_NERO;
        return true;
    }
    if (normalized == "DANTE" || normalized == "D") {
        role = MACRO_CHARACTER_DANTE;
        return true;
    }
    return false;
}

bool parse_switch_character_mode(const std::string& expression) {
    const auto normalized = normalize_button_token(expression);
    return normalized == "SWITCH" || normalized == "SWITCH_CHARACTER" ||
        normalized == "CHARACTER_SWITCH" || normalized == "CURRENT_CHARACTER";
}

constexpr float SETUP_PI = 3.14159265358979323846f;

float setup_degrees_to_radians(float degrees) {
    return degrees * SETUP_PI / 180.0f;
}

float setup_radians_to_degrees(float radians) {
    return radians * 180.0f / SETUP_PI;
}

bool parse_enemy_id_name(const std::string& expression, int& enemy_id) {
    uint32_t numeric_id = 0;
    if (parse_integer(expression, numeric_id)) {
        enemy_id = (int)numeric_id;
        return true;
    }

    const auto normalized = normalize_button_token(expression);
    static const std::pair<const char*, int> enemies[] = {
        {"SCARECROW_LEG", SCARECROW_LEG},
        {"LEG_SCARECROW", SCARECROW_LEG},
        {"LEG", SCARECROW_LEG},
        {"SCARECROW_ARM", SCARECROW_ARM},
        {"ARM_SCARECROW", SCARECROW_ARM},
        {"ARM", SCARECROW_ARM},
        {"MEGA_SCARECROW", SCARECROW_MEGA},
        {"SCARECROW_MEGA", SCARECROW_MEGA},
        {"MEGA", SCARECROW_MEGA},
        {"BIANCO_ANGELO", ANGELO_BIANCO},
        {"ANGELO_BIANCO", ANGELO_BIANCO},
        {"BIANCO", ANGELO_BIANCO},
        {"ALTO_ANGELO", ANGELO_ALTO},
        {"ANGELO_ALTO", ANGELO_ALTO},
        {"ALTO", ANGELO_ALTO},
        {"MEPHISTO", MEPHISTO},
        {"FAUST", FAUST},
        {"FROST", FROST},
        {"ASSAULT", ASSAULT},
        {"BLITZ", BLITZ},
        {"CHIMERA", CHIMERA},
        {"CHIMERA_SEED", CHIMERA},
        {"SEED", CHIMERA},
        {"CUTLASS", CUTLASS},
        {"GLADIUS", GLADIUS},
        {"BASILISK", BASILISK},
        {"BERIAL", BERIAL},
        {"BAEL", BAEL},
        {"ECHIDNA", ECHIDNA},
        {"CREDO", CREDO},
        {"ANGELO_CREDO", CREDO},
        {"AGNUS", AGNUS},
        {"ANGELO_AGNUS", AGNUS},
        {"SAVIOR", SAVIOR},
        {"SANCTUS", SANCTUS_M11},
        {"SANCTUS_M11", SANCTUS_M11},
        {"SANCTUS_M20", SANCTUS_M20},
        {"SANCTUS2", SANCTUS_M20},
        {"KYRIE", KYRIE},
    };

    for (const auto& entry : enemies) {
        if (normalized == entry.first) {
            enemy_id = entry.second;
            return true;
        }
    }
    return false;
}

const char* enemy_id_setup_label(int enemy_id) {
    switch (enemy_id) {
    case SCARECROW_LEG:
        return "Scarecrow_Leg";
    case SCARECROW_ARM:
        return "Scarecrow_Arm";
    case SCARECROW_MEGA:
        return "Mega_Scarecrow";
    case ANGELO_BIANCO:
        return "Bianco_Angelo";
    case ANGELO_ALTO:
        return "Alto_Angelo";
    case MEPHISTO:
        return "Mephisto";
    case FAUST:
        return "Faust";
    case FROST:
        return "Frost";
    case ASSAULT:
        return "Assault";
    case BLITZ:
        return "Blitz";
    case CHIMERA:
        return "Chimera";
    case CUTLASS:
        return "Cutlass";
    case GLADIUS:
        return "Gladius";
    case BASILISK:
        return "Basilisk";
    case BERIAL:
        return "Berial";
    case BAEL:
        return "Bael";
    case ECHIDNA:
        return "Echidna";
    case CREDO:
        return "Credo";
    case AGNUS:
        return "Agnus";
    case SAVIOR:
        return "Savior";
    case SANCTUS_M11:
        return "Sanctus";
    case SANCTUS_M20:
        return "Sanctus2";
    case KYRIE:
        return "Kyrie";
    default:
        return "Enemy";
    }
}

bool macro_setup_enemy_spawn_type(int enemy_id, SpawnableEnemyType& spawn_type) {
    switch (enemy_id) {
    case SCARECROW_LEG:
        spawn_type = SpawnableEnemyType::SCARECROW_LEG;
        return true;
    case SCARECROW_ARM:
        spawn_type = SpawnableEnemyType::SCARECROW_ARM;
        return true;
    case SCARECROW_MEGA:
        spawn_type = SpawnableEnemyType::SCARECROW_MEGA;
        return true;
    case ANGELO_BIANCO:
        spawn_type = SpawnableEnemyType::ANGELO_BIANCO;
        return true;
    case ANGELO_ALTO:
        spawn_type = SpawnableEnemyType::ANGELO_ALTO;
        return true;
    case MEPHISTO:
        spawn_type = SpawnableEnemyType::MEPHISTO;
        return true;
    case FAUST:
        spawn_type = SpawnableEnemyType::FAUST;
        return true;
    case FROST:
        spawn_type = SpawnableEnemyType::FROST;
        return true;
    case ASSAULT:
        spawn_type = SpawnableEnemyType::ASSAULT;
        return true;
    case BLITZ:
        spawn_type = SpawnableEnemyType::BLITZ;
        return true;
    case CHIMERA:
        spawn_type = SpawnableEnemyType::CHIMERA_SEED;
        return true;
    case CUTLASS:
        spawn_type = SpawnableEnemyType::CUTLASS;
        return true;
    case GLADIUS:
        spawn_type = SpawnableEnemyType::GLADIUS;
        return true;
    case BASILISK:
        spawn_type = SpawnableEnemyType::BASILISK;
        return true;
    case BERIAL:
        spawn_type = SpawnableEnemyType::BERIAL;
        return true;
    case BAEL:
        spawn_type = SpawnableEnemyType::BAEL;
        return true;
    case ECHIDNA:
        spawn_type = SpawnableEnemyType::ECHIDNA;
        return true;
    case CREDO:
        spawn_type = SpawnableEnemyType::CREDO;
        return true;
    case AGNUS:
        spawn_type = SpawnableEnemyType::AGNUS;
        return true;
    case SANCTUS_M11:
        spawn_type = SpawnableEnemyType::SANCTUS;
        return true;
    case SANCTUS_M20:
        spawn_type = SpawnableEnemyType::SANCTUS_DIABOLICA;
        return true;
    case KYRIE:
        spawn_type = SpawnableEnemyType::KYRIE;
        return true;
    default:
        return false;
    }
}

std::vector<std::string> split_setup_tokens(const std::string& line) {
    std::vector<std::string> tokens{};
    std::istringstream stream{ line };
    std::string token{};
    while (stream >> token) {
        tokens.push_back(token);
    }
    return tokens;
}

bool setup_token_is(const std::string& token, const char* expected) {
    return normalize_button_token(token) == expected;
}

bool setup_token_is_option(const std::string& token) {
    const auto normalized = normalize_button_token(token);
    return normalized == "HP" || normalized == "POS" || normalized == "POSITION" ||
        normalized == "FACE" || normalized == "FACING" || normalized == "YAW" ||
        normalized == "ROT" || normalized == "ROTATION" ||
        normalized == "TARGET" || normalized == "LOOKAT" ||
        normalized == "UP" || normalized == "FOV";
}

bool parse_setup_vector3(const std::vector<std::string>& tokens, size_t& index, Vector3f& value) {
    if (index + 2 >= tokens.size()) {
        return false;
    }

    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    if (!parse_float(tokens[index], x) || !parse_float(tokens[index + 1], y) || !parse_float(tokens[index + 2], z)) {
        return false;
    }

    value = { x, y, z };
    index += 3;
    return true;
}

std::string join_setup_name_tokens(const std::vector<std::string>& tokens, size_t begin, size_t end) {
    std::string result{};
    for (size_t index = begin; index < end; ++index) {
        if (!result.empty()) {
            result += "_";
        }
        result += tokens[index];
    }
    return result;
}

bool supports_enemy_hp(int id) {
    // Gladius has different damage layouts for native and spawned instances.
    return id != GLADIUS && !is_boss_enemy_id(id) && EnemyTracker::get_enemy_specific_damage_offset(id) != 0;
}

bool parse_macro_setup_line(const std::string& line, MacroScenarioSetup& setup, std::string& error) {
    const auto tokens = split_setup_tokens(line);
    if (tokens.empty()) {
        return true;
    }

    const auto command = normalize_button_token(tokens[0]);
    if (command == "PLAYERHP" || command == "PLAYERDT" || command == "EXCEED" ||
        command == "RG" || command == "DISASTER") {
        if (tokens.size() != 2) {
            error = command + " expects one resource value";
            return false;
        }
        if (!macro_hook::parse_resource(command, tokens[1], setup.resources, error)) return false;
        setup.valid = true;
        return true;
    }
    if (command == "CHARACTER" || command == "CHAR" || command == "ACTIVE") {
        if (tokens.size() != 2 || !parse_character_role(tokens[1], setup.character_role)) {
            error = "invalid Setup Character line";
            return false;
        }
        setup.valid = true;
        return true;
    }

    if (command == "ROOM") {
        if (tokens.size() == 3 && setup_token_is(tokens[1], "BP")) {
            uint32_t floor = 0;
            if (!parse_integer(tokens[2], floor) || floor < 1 || floor > 101) {
                error = "invalid Setup BP floor";
                return false;
            }
            setup.bp_floor_valid = true;
            setup.bp_floor = floor;
            setup.mission_valid = true;
            setup.mission_id = 50;
            setup.valid = true;
            return true;
        }

        size_t room_index = 1;
        if (tokens.size() == 3 && setup_token_is(tokens[1], "ID")) {
            room_index = 2;
        }
        if (room_index < tokens.size() && room_index + 1 == tokens.size()) {
            uint32_t room_id = 0;
            if (!parse_integer(tokens[room_index], room_id)) {
                error = "invalid Setup room id";
                return false;
            }
            setup.room_valid = true;
            setup.room_id = room_id;
            setup.valid = true;
            return true;
        }

        error = "invalid Setup Room line";
        return false;
    }

    if (command == "MISSION") {
        if (tokens.size() != 2 && tokens.size() != 4) {
            error = "invalid Setup Mission line";
            return false;
        }

        uint32_t mission_id = 0;
        if (!parse_integer(tokens[1], mission_id)) {
            error = "invalid Setup mission id";
            return false;
        }
        setup.mission_valid = true;
        setup.mission_id = mission_id;

        if (tokens.size() == 4) {
            if (!setup_token_is(tokens[2], "ROOM")) {
                error = "invalid Setup Mission room syntax";
                return false;
            }
            uint32_t room_id = 0;
            if (!parse_integer(tokens[3], room_id)) {
                error = "invalid Setup room id";
                return false;
            }
            setup.room_valid = true;
            setup.room_id = room_id;
        }
        setup.valid = true;
        return true;
    }

    if (command == "PLAYER") {
        size_t index = 1;
        if (index < tokens.size() && (setup_token_is(tokens[index], "POS") || setup_token_is(tokens[index], "POSITION"))) {
            ++index;
        }
        if (!parse_setup_vector3(tokens, index, setup.player_position)) {
            error = "invalid Setup Player position";
            return false;
        }
        setup.player_position_valid = true;

        while (index < tokens.size()) {
            const auto option = normalize_button_token(tokens[index++]);
            if (option == "FACE" || option == "FACING" || option == "YAW" || option == "ROT" || option == "ROTATION") {
                if (index >= tokens.size()) {
                    error = "invalid Setup Player facing";
                    return false;
                }
                float degrees = 0.0f;
                if (!parse_float(tokens[index++], degrees)) {
                    error = "invalid Setup Player facing";
                    return false;
                }
                setup.player_facing_valid = true;
                setup.player_facing_radians = setup_degrees_to_radians(degrees);
                continue;
            }

            error = "unknown Setup Player option";
            return false;
        }

        setup.valid = true;
        return true;
    }

    if (command == "CAMERA") {
        bool has_position = false;
        bool has_target = false;
        size_t index = 1;
        while (index < tokens.size()) {
            const auto option = normalize_button_token(tokens[index++]);
            if (option == "POS" || option == "POSITION") {
                if (!parse_setup_vector3(tokens, index, setup.camera_position)) {
                    error = "invalid Setup Camera position";
                    return false;
                }
                has_position = true;
                continue;
            }
            if (option == "TARGET" || option == "LOOKAT") {
                if (!parse_setup_vector3(tokens, index, setup.camera_target)) {
                    error = "invalid Setup Camera target";
                    return false;
                }
                has_target = true;
                continue;
            }
            if (option == "UP") {
                if (!parse_setup_vector3(tokens, index, setup.camera_up)) {
                    error = "invalid Setup Camera up vector";
                    return false;
                }
                setup.camera_up_valid = true;
                continue;
            }
            if (option == "FOV") {
                if (index >= tokens.size() || !parse_float(tokens[index++], setup.camera_fov)) {
                    error = "invalid Setup Camera FOV";
                    return false;
                }
                setup.camera_fov_valid = true;
                continue;
            }

            error = "unknown Setup Camera option";
            return false;
        }

        if (!has_position || !has_target) {
            error = "Setup Camera needs Pos and Target";
            return false;
        }
        setup.camera_valid = true;
        setup.valid = true;
        return true;
    }

    if (command == "ENEMY") {
        if (tokens.size() < 4) {
            error = "invalid Setup Enemy line";
            return false;
        }

        MacroSetupEnemy enemy{};
        size_t index = 1;
        if (!parse_integer(tokens[index], enemy.label_index)) {
            enemy.label_index = (uint32_t)setup.enemies.size() + 1;
        }
        else {
            ++index;
        }

        const size_t name_begin = index;
        while (index < tokens.size() && !setup_token_is_option(tokens[index])) {
            ++index;
        }
        if (name_begin == index) {
            error = "missing Setup Enemy type";
            return false;
        }

        const auto enemy_name = join_setup_name_tokens(tokens, name_begin, index);
        if (!parse_enemy_id_name(enemy_name, enemy.enemy_id)) {
            error = "unknown Setup Enemy type";
            return false;
        }

        while (index < tokens.size()) {
            const auto option = normalize_button_token(tokens[index++]);
            if (option == "POS" || option == "POSITION") {
                if (!parse_setup_vector3(tokens, index, enemy.position)) {
                    error = "invalid Setup Enemy position";
                    return false;
                }
                enemy.position_valid = true;
                continue;
            }
            if (option == "FACE" || option == "FACING" || option == "YAW" || option == "ROT" || option == "ROTATION") {
                if (index >= tokens.size()) {
                    error = "invalid Setup Enemy facing";
                    return false;
                }
                float degrees = 0.0f;
                if (!parse_float(tokens[index++], degrees)) {
                    error = "invalid Setup Enemy facing";
                    return false;
                }
                enemy.facing_valid = true;
                enemy.facing_radians = setup_degrees_to_radians(degrees);
                continue;
            }

            if (option == "HP") {
                if (enemy.hp.set || index >= tokens.size() || !macro_hook::parse_amount(tokens[index++], enemy.hp, false)) {
                    error = "invalid or repeated Setup Enemy HP";
                    return false;
                }
                continue;
            }
            error = "unknown Setup Enemy option";
            return false;
        }

        if (!enemy.position_valid && !enemy.facing_valid && !enemy.hp.set) {
            error = "Setup Enemy needs Pos, Face or HP";
            return false;
        }

        if (enemy.hp.set && !supports_enemy_hp(enemy.enemy_id)) {
            error = "Setup HP is not supported for this enemy type";
            return false;
        }
        setup.enemies.push_back(enemy);
        setup.valid = true;
        return true;
    }

    error = "unknown Setup command";
    return false;
}

uint32_t current_player_character_role() {
    auto* player = get_local_player_safe();
    return character_role_from_player_safe(player);
}

bool clip_matches_character_role(const MacroClip& clip, uint32_t role) {
    if (role == MACRO_CHARACTER_INVALID) {
        return false;
    }
    if (clip.switch_character_mode) {
        return true;
    }
    return clip.character_role == role;
}

bool clip_start_modes_overlap(const MacroClip& existing_clip, uint32_t character_role, bool switch_mode) {
    if (existing_clip.switch_character_mode || switch_mode) {
        return true;
    }
    return existing_clip.character_role == character_role;
}

bool macro_action_valid_for_role(uint32_t action_index, uint32_t role) {
    if (action_index >= MACRO_ACTION_COUNT || role >= MACRO_CHARACTER_ROLE_COUNT) {
        return false;
    }

    size_t action_count = 0;
    const auto* actions = macro_action_choices(action_count);
    if (action_index >= action_count) {
        return false;
    }

    if (role == MACRO_CHARACTER_NERO) {
        return actions[action_index].nero_config_key != nullptr;
    }
    if (role == MACRO_CHARACTER_DANTE) {
        return actions[action_index].dante_config_key != nullptr;
    }
    return false;
}

bool macro_action_valid_for_parse(uint32_t action_index, uint32_t role, bool switch_character_mode) {
    if (switch_character_mode) {
        return macro_action_valid_for_role(action_index, MACRO_CHARACTER_NERO) ||
            macro_action_valid_for_role(action_index, MACRO_CHARACTER_DANTE);
    }
    return macro_action_valid_for_role(action_index, role);
}

uint32_t default_action_button_for_role(uint32_t action_index, uint32_t role) {
    if (action_index >= MACRO_ACTION_COUNT || role >= MACRO_CHARACTER_ROLE_COUNT) {
        return 0;
    }

    if (role == MACRO_CHARACTER_NERO) {
        return DEFAULT_NERO_ACTION_BUTTON_MAP[action_index];
    }
    return DEFAULT_DANTE_ACTION_BUTTON_MAP[action_index];
}

uint32_t action_button_for_role(uint32_t action_index, uint32_t role) {
    if (!macro_action_valid_for_role(action_index, role)) {
        return 0;
    }
    return Macro::action_button_map[role][action_index];
}

uint32_t resolve_action_buttons(uint32_t actions, uint32_t role) {
    uint32_t buttons = 0;
    if (role >= MACRO_CHARACTER_ROLE_COUNT) {
        return buttons;
    }

    for (uint32_t action_index = 0; action_index < MACRO_ACTION_COUNT; ++action_index) {
        if ((actions & MACRO_ACTION_BIT(action_index)) != 0) {
            buttons |= action_button_for_role(action_index, role);
        }
    }
    return buttons;
}

uint32_t resolve_global_action_buttons(uint32_t actions, uint32_t role) {
    uint32_t buttons = 0;
    if ((actions & MACRO_ACTION_BIT(MACRO_ACTION_RESET_CAMERA)) != 0) {
        buttons |= action_button_for_role(MACRO_ACTION_RESET_CAMERA, role);
    }
    return buttons;
}

uint32_t playback_action_resolution_role() {
    if (Macro::playback_switch_character_mode) {
        const uint32_t current_role = current_player_character_role();
        if (current_role != MACRO_CHARACTER_INVALID) {
            return current_role;
        }
    }
    return Macro::playback_character_role;
}

bool parse_style_name(const std::string& token, int& style) {
    const auto normalized = normalize_button_token(token);

    uint32_t numeric_style = 0;
    if (parse_integer(normalized, numeric_style) && numeric_style <= 4) {
        style = (int)numeric_style;
        return true;
    }

    static const std::pair<const char*, int> styles[] = {
        {"SM", 0},
        {"SWORDMASTER", 0},
        {"SWORD_MASTER", 0},
        {"GS", 1},
        {"GUNSLINGER", 1},
        {"GUN_SLINGER", 1},
        {"TS", 2},
        {"TRICKSTER", 2},
        {"TRICK_STAR", 2},
        {"RG", 3},
        {"ROYALGUARD", 3},
        {"ROYAL_GUARD", 3},
        {"DS", 4},
        {"DARKSLAYER", 4},
        {"DARK_SLAYER", 4},
    };

    for (const auto& entry : styles) {
        if (normalized == entry.first) {
            style = entry.second;
            return true;
        }
    }

    return false;
}

bool parse_wait_compare_operator(const std::string& token, uint32_t& compare) {
    const auto normalized = normalize_button_token(token);
    if (normalized == "==" || normalized == "=" || normalized == "EQ" || normalized == "EQUAL" || normalized == "EQUALS") {
        compare = MACRO_WAIT_COMPARE_EQ;
    }
    else if (normalized == "!=" || normalized == "<>" || normalized == "NE" || normalized == "NOT_EQUAL" || normalized == "NOT_EQUALS") {
        compare = MACRO_WAIT_COMPARE_NE;
    }
    else if (normalized == ">" || normalized == "GT" || normalized == "GREATER" || normalized == "GREATER_THAN") {
        compare = MACRO_WAIT_COMPARE_GT;
    }
    else if (normalized == ">=" || normalized == "=>" || normalized == "GTE" || normalized == "GE" || normalized == "GREATER_EQUAL" ||
        normalized == "GREATER_THAN_OR_EQUAL") {
        compare = MACRO_WAIT_COMPARE_GTE;
    }
    else if (normalized == "<" || normalized == "LT" || normalized == "LESS" || normalized == "LESS_THAN") {
        compare = MACRO_WAIT_COMPARE_LT;
    }
    else if (normalized == "<=" || normalized == "=<" || normalized == "LTE" || normalized == "LE" || normalized == "LESS_EQUAL" ||
        normalized == "LESS_THAN_OR_EQUAL") {
        compare = MACRO_WAIT_COMPARE_LTE;
    }
    else {
        return false;
    }

    return true;
}

bool parse_wait_float_compare(std::istringstream& stream, uint32_t default_compare, uint32_t& compare, float& value) {
    std::string first_token{};
    stream >> first_token;
    if (first_token.empty()) {
        return false;
    }

    compare = default_compare;
    std::string value_token = first_token;
    uint32_t parsed_compare = 0;
    if (parse_wait_compare_operator(first_token, parsed_compare)) {
        compare = parsed_compare;
        stream >> value_token;
        if (value_token.empty()) {
            return false;
        }
    }

    return parse_float(value_token, value);
}

bool parse_wait_u32_compare(std::istringstream& stream, uint32_t default_compare, uint32_t& compare, uint32_t& value) {
    std::string first_token{};
    stream >> first_token;
    if (first_token.empty()) {
        return false;
    }

    compare = default_compare;
    std::string value_token = first_token;
    uint32_t parsed_compare = 0;
    if (parse_wait_compare_operator(first_token, parsed_compare)) {
        compare = parsed_compare;
        stream >> value_token;
        if (value_token.empty()) {
            return false;
        }
    }

    return parse_integer(value_token, value);
}

bool parse_wait_condition(
    std::istringstream& stream,
    uint32_t& condition,
    int& arg,
    uint32_t& compare,
    float& value,
    uint32_t& value_u32,
    uint32_t& max_ticks) {
    condition = MACRO_WAIT_NONE;
    arg = 0;
    compare = 0;
    value = 0.0f;
    value_u32 = 0;
    max_ticks = DEFAULT_WAIT_UNTIL_TIMEOUT_TICKS;

    std::string condition_token{};
    stream >> condition_token;
    const auto normalized = normalize_button_token(condition_token);
    if (normalized.empty()) {
        return false;
    }

    if (normalized == "ENEMY_STEP" || normalized == "ENEMYSTEP" || normalized == "JC" || normalized == "JUMP_CANCEL") {
        condition = MACRO_WAIT_ENEMY_STEP;
    }
    else if (normalized == "GROUNDED" || normalized == "GROUND") {
        condition = MACRO_WAIT_GROUNDED;
    }
    else if (normalized == "AIRBORNE" || normalized == "AIR" || normalized == "IN_AIR") {
        condition = MACRO_WAIT_AIRBORNE;
    }
    else if (normalized == "STYLE") {
        std::string style_token{};
        stream >> style_token;
        int style = -1;
        if (!parse_style_name(style_token, style)) {
            return false;
        }
        condition = MACRO_WAIT_STYLE;
        arg = style;
    }
    else if (normalized == "CAN_EXCEED" || normalized == "EXCEED_WINDOW") {
        condition = MACRO_WAIT_CAN_EXCEED;
    }
    else if (normalized == "HITSTOP" || normalized == "HIT_STOP") {
        condition = MACRO_WAIT_HITSTOP;
    }
    else if (normalized == "HIT_CONFIRMED" || normalized == "HITCONFIRMED" || normalized == "DAMAGE_REGISTERED" ||
        normalized == "DAMAGE" || normalized == "ENEMY_HIT" || normalized == "HIT") {
        condition = MACRO_WAIT_HIT_CONFIRMED;
    }
    else if (normalized == "LOCKED_ON" || normalized == "LOCKON" || normalized == "LOCK_ON") {
        condition = MACRO_WAIT_LOCKED_ON;
    }
    else if (normalized == "ANIM_FRAME" || normalized == "ANIMFRAME" || normalized == "ANIMATION_FRAME" || normalized == "FRAME") {
        condition = MACRO_WAIT_ANIM_FRAME;
        if (!parse_wait_float_compare(stream, MACRO_WAIT_COMPARE_GTE, compare, value)) {
            return false;
        }
    }
    else if (normalized == "MOVEID2" || normalized == "MOVE_ID2" || normalized == "MOVE_ID" || normalized == "MOVEID") {
        condition = MACRO_WAIT_MOVEID2;
        if (!parse_wait_u32_compare(stream, MACRO_WAIT_COMPARE_EQ, compare, value_u32)) {
            return false;
        }
    }
    else if (normalized == "MOVEID2_CHANGED" || normalized == "MOVE_ID2_CHANGED" || normalized == "MOVE_CHANGED" || normalized == "MOVE_ID_CHANGED") {
        condition = MACRO_WAIT_MOVEID2_CHANGED;
    }
    else if (normalized == "FRAME_REACHED_MAX" || normalized == "ANIM_FRAME_REACHED_MAX" || normalized == "FRAME_MAX" ||
        normalized == "ANIM_FRAME_MAX") {
        condition = MACRO_WAIT_FRAME_REACHED_MAX;
    }
    else {
        return false;
    }

    std::string max_ticks_token{};
    stream >> max_ticks_token;
    if (!max_ticks_token.empty() && (!parse_integer(max_ticks_token, max_ticks) || max_ticks == 0)) {
        return false;
    }

    std::string extra{};
    return !(stream >> extra);
}

short clamp_analog(int value) {
    return (short)std::clamp(value, (int)ANALOG_MIN, (int)ANALOG_MAX);
}

bool parse_left_analog_name(const std::string& token, int& x, int& y) {
    const auto normalized = normalize_button_token(token);

    static const std::pair<const char*, std::pair<int, int>> directions[] = {
        {"MOVE_UP", {0, ANALOG_MAX}},
        {"MOVE_FORWARD", {0, ANALOG_MAX}},
        {"FORWARD", {0, ANALOG_MAX}},
        {"LSTICK_UP", {0, ANALOG_MAX}},
        {"LS_UP", {0, ANALOG_MAX}},
        {"WALK_UP", {0, ANALOG_WALK}},
        {"WALK_FORWARD", {0, ANALOG_WALK}},
        {"SLOW_UP", {0, ANALOG_WALK}},
        {"SLOW_FORWARD", {0, ANALOG_WALK}},
        {"MOVE_DOWN", {0, ANALOG_MIN}},
        {"MOVE_BACK", {0, ANALOG_MIN}},
        {"BACKWARD", {0, ANALOG_MIN}},
        {"LSTICK_DOWN", {0, ANALOG_MIN}},
        {"LS_DOWN", {0, ANALOG_MIN}},
        {"WALK_DOWN", {0, -ANALOG_WALK}},
        {"WALK_BACK", {0, -ANALOG_WALK}},
        {"WALK_BACKWARD", {0, -ANALOG_WALK}},
        {"SLOW_DOWN", {0, -ANALOG_WALK}},
        {"SLOW_BACK", {0, -ANALOG_WALK}},
        {"SLOW_BACKWARD", {0, -ANALOG_WALK}},
        {"MOVE_RIGHT", {ANALOG_MAX, 0}},
        {"LSTICK_RIGHT", {ANALOG_MAX, 0}},
        {"LS_RIGHT", {ANALOG_MAX, 0}},
        {"WALK_RIGHT", {ANALOG_WALK, 0}},
        {"SLOW_RIGHT", {ANALOG_WALK, 0}},
        {"MOVE_LEFT", {ANALOG_MIN, 0}},
        {"LSTICK_LEFT", {ANALOG_MIN, 0}},
        {"LS_LEFT", {ANALOG_MIN, 0}},
        {"WALK_LEFT", {-ANALOG_WALK, 0}},
        {"SLOW_LEFT", {-ANALOG_WALK, 0}},
        {"MOVE_FORWARD_RIGHT", {ANALOG_MAX, ANALOG_MAX}},
        {"MOVE_UP_RIGHT", {ANALOG_MAX, ANALOG_MAX}},
        {"LSTICK_UP_RIGHT", {ANALOG_MAX, ANALOG_MAX}},
        {"LS_UP_RIGHT", {ANALOG_MAX, ANALOG_MAX}},
        {"WALK_FORWARD_RIGHT", {ANALOG_WALK, ANALOG_WALK}},
        {"WALK_UP_RIGHT", {ANALOG_WALK, ANALOG_WALK}},
        {"SLOW_FORWARD_RIGHT", {ANALOG_WALK, ANALOG_WALK}},
        {"SLOW_UP_RIGHT", {ANALOG_WALK, ANALOG_WALK}},
        {"MOVE_FORWARD_LEFT", {ANALOG_MIN, ANALOG_MAX}},
        {"MOVE_UP_LEFT", {ANALOG_MIN, ANALOG_MAX}},
        {"LSTICK_UP_LEFT", {ANALOG_MIN, ANALOG_MAX}},
        {"LS_UP_LEFT", {ANALOG_MIN, ANALOG_MAX}},
        {"WALK_FORWARD_LEFT", {-ANALOG_WALK, ANALOG_WALK}},
        {"WALK_UP_LEFT", {-ANALOG_WALK, ANALOG_WALK}},
        {"SLOW_FORWARD_LEFT", {-ANALOG_WALK, ANALOG_WALK}},
        {"SLOW_UP_LEFT", {-ANALOG_WALK, ANALOG_WALK}},
        {"MOVE_BACK_RIGHT", {ANALOG_MAX, ANALOG_MIN}},
        {"MOVE_DOWN_RIGHT", {ANALOG_MAX, ANALOG_MIN}},
        {"LSTICK_DOWN_RIGHT", {ANALOG_MAX, ANALOG_MIN}},
        {"LS_DOWN_RIGHT", {ANALOG_MAX, ANALOG_MIN}},
        {"WALK_BACK_RIGHT", {ANALOG_WALK, -ANALOG_WALK}},
        {"WALK_DOWN_RIGHT", {ANALOG_WALK, -ANALOG_WALK}},
        {"SLOW_BACK_RIGHT", {ANALOG_WALK, -ANALOG_WALK}},
        {"SLOW_DOWN_RIGHT", {ANALOG_WALK, -ANALOG_WALK}},
        {"MOVE_BACK_LEFT", {ANALOG_MIN, ANALOG_MIN}},
        {"MOVE_DOWN_LEFT", {ANALOG_MIN, ANALOG_MIN}},
        {"LSTICK_DOWN_LEFT", {ANALOG_MIN, ANALOG_MIN}},
        {"LS_DOWN_LEFT", {ANALOG_MIN, ANALOG_MIN}},
        {"WALK_BACK_LEFT", {-ANALOG_WALK, -ANALOG_WALK}},
        {"WALK_DOWN_LEFT", {-ANALOG_WALK, -ANALOG_WALK}},
        {"SLOW_BACK_LEFT", {-ANALOG_WALK, -ANALOG_WALK}},
        {"SLOW_DOWN_LEFT", {-ANALOG_WALK, -ANALOG_WALK}},
    };

    for (const auto& entry : directions) {
        if (normalized == entry.first) {
            x = entry.second.first;
            y = entry.second.second;
            return true;
        }
    }

    return false;
}

bool parse_right_analog_name(const std::string& token, int& x, int& y) {
    const auto normalized = normalize_button_token(token);

    static const std::pair<const char*, std::pair<int, int>> directions[] = {
        {"TW", {0, ANALOG_MAX}},
        {"CAM_UP", {0, ANALOG_MAX}},
        {"CAMERA_UP", {0, ANALOG_MAX}},
        {"RSTICK_UP", {0, ANALOG_MAX}},
        {"RS_UP", {0, ANALOG_MAX}},
        {"RIGHT_STICK_UP", {0, ANALOG_MAX}},
        {"TS", {0, ANALOG_MIN}},
        {"CAM_DOWN", {0, ANALOG_MIN}},
        {"CAMERA_DOWN", {0, ANALOG_MIN}},
        {"RSTICK_DOWN", {0, ANALOG_MIN}},
        {"RS_DOWN", {0, ANALOG_MIN}},
        {"RIGHT_STICK_DOWN", {0, ANALOG_MIN}},
        {"TD", {ANALOG_MAX, 0}},
        {"CAM_RIGHT", {ANALOG_MAX, 0}},
        {"CAMERA_RIGHT", {ANALOG_MAX, 0}},
        {"RSTICK_RIGHT", {ANALOG_MAX, 0}},
        {"RS_RIGHT", {ANALOG_MAX, 0}},
        {"RIGHT_STICK_RIGHT", {ANALOG_MAX, 0}},
        {"TA", {ANALOG_MIN, 0}},
        {"CAM_LEFT", {ANALOG_MIN, 0}},
        {"CAMERA_LEFT", {ANALOG_MIN, 0}},
        {"RSTICK_LEFT", {ANALOG_MIN, 0}},
        {"RS_LEFT", {ANALOG_MIN, 0}},
        {"RIGHT_STICK_LEFT", {ANALOG_MIN, 0}},
        {"TW_TD", {ANALOG_MAX, ANALOG_MAX}},
        {"CAM_UP_RIGHT", {ANALOG_MAX, ANALOG_MAX}},
        {"CAMERA_UP_RIGHT", {ANALOG_MAX, ANALOG_MAX}},
        {"RS_UP_RIGHT", {ANALOG_MAX, ANALOG_MAX}},
        {"RSTICK_UP_RIGHT", {ANALOG_MAX, ANALOG_MAX}},
        {"RIGHT_STICK_UP_RIGHT", {ANALOG_MAX, ANALOG_MAX}},
        {"TW_TA", {ANALOG_MIN, ANALOG_MAX}},
        {"CAM_UP_LEFT", {ANALOG_MIN, ANALOG_MAX}},
        {"CAMERA_UP_LEFT", {ANALOG_MIN, ANALOG_MAX}},
        {"RS_UP_LEFT", {ANALOG_MIN, ANALOG_MAX}},
        {"RSTICK_UP_LEFT", {ANALOG_MIN, ANALOG_MAX}},
        {"RIGHT_STICK_UP_LEFT", {ANALOG_MIN, ANALOG_MAX}},
        {"TS_TD", {ANALOG_MAX, ANALOG_MIN}},
        {"CAM_DOWN_RIGHT", {ANALOG_MAX, ANALOG_MIN}},
        {"CAMERA_DOWN_RIGHT", {ANALOG_MAX, ANALOG_MIN}},
        {"RS_DOWN_RIGHT", {ANALOG_MAX, ANALOG_MIN}},
        {"RSTICK_DOWN_RIGHT", {ANALOG_MAX, ANALOG_MIN}},
        {"RIGHT_STICK_DOWN_RIGHT", {ANALOG_MAX, ANALOG_MIN}},
        {"TS_TA", {ANALOG_MIN, ANALOG_MIN}},
        {"CAM_DOWN_LEFT", {ANALOG_MIN, ANALOG_MIN}},
        {"CAMERA_DOWN_LEFT", {ANALOG_MIN, ANALOG_MIN}},
        {"RS_DOWN_LEFT", {ANALOG_MIN, ANALOG_MIN}},
        {"RSTICK_DOWN_LEFT", {ANALOG_MIN, ANALOG_MIN}},
        {"RIGHT_STICK_DOWN_LEFT", {ANALOG_MIN, ANALOG_MIN}},
    };

    for (const auto& entry : directions) {
        if (normalized == entry.first) {
            x = entry.second.first;
            y = entry.second.second;
            return true;
        }
    }

    return false;
}

void apply_direction_to_input(ParsedMacroInput& input, int x, int y) {
    if (x < 0) {
        if (std::abs(x) < ANALOG_MAX) {
            input.walk_left = true;
        }
        else {
            input.move_left = true;
        }
    }
    else if (x > 0) {
        if (std::abs(x) < ANALOG_MAX) {
            input.walk_right = true;
        }
        else {
            input.move_right = true;
        }
    }

    if (y < 0) {
        if (std::abs(y) < ANALOG_MAX) {
            input.walk_down = true;
        }
        else {
            input.move_down = true;
        }
    }
    else if (y > 0) {
        if (std::abs(y) < ANALOG_MAX) {
            input.walk_up = true;
        }
        else {
            input.move_up = true;
        }
    }
}

void apply_camera_direction_to_input(ParsedMacroInput& input, int x, int y) {
    if (x < 0) {
        input.camera_left = true;
    }
    else if (x > 0) {
        input.camera_right = true;
    }

    if (y < 0) {
        input.camera_down = true;
    }
    else if (y > 0) {
        input.camera_up = true;
    }
}

MacroFrame frame_from_parts(
    uint32_t buttons,
    uint32_t global_buttons,
    uint32_t actions,
    bool move_up,
    bool move_down,
    bool move_left,
    bool move_right,
    bool walk_up,
    bool walk_down,
    bool walk_left,
    bool walk_right,
    bool camera_up,
    bool camera_down,
    bool camera_left,
    bool camera_right,
    bool screen_pause,
    bool screen_resume,
    bool screen_pause_toggle) {
    MacroFrame frame{};
    frame.buttons = buttons;
    frame.global_buttons = global_buttons;
    frame.actions = actions;
    frame.left_x = clamp_analog(
        (move_right ? ANALOG_MAX : 0) + (move_left ? ANALOG_MIN : 0) +
        (walk_right ? ANALOG_WALK : 0) + (walk_left ? -ANALOG_WALK : 0));
    frame.left_y = clamp_analog(
        (move_up ? ANALOG_MAX : 0) + (move_down ? ANALOG_MIN : 0) +
        (walk_up ? ANALOG_WALK : 0) + (walk_down ? -ANALOG_WALK : 0));
    frame.has_left_analog = move_up || move_down || move_left || move_right || walk_up || walk_down || walk_left || walk_right;
    frame.right_x = clamp_analog((camera_right ? ANALOG_MAX : 0) + (camera_left ? ANALOG_MIN : 0));
    frame.right_y = clamp_analog((camera_up ? ANALOG_MAX : 0) + (camera_down ? ANALOG_MIN : 0));
    frame.has_right_analog = camera_up || camera_down || camera_left || camera_right;
    frame.screen_pause = screen_pause;
    frame.screen_resume = screen_resume;
    frame.screen_pause_toggle = screen_pause_toggle;
    return frame;
}

MacroFrame frame_from_input(const ParsedMacroInput& input) {
    return frame_from_parts(
        input.buttons,
        input.global_buttons,
        input.actions,
        input.move_up,
        input.move_down,
        input.move_left,
        input.move_right,
        input.walk_up,
        input.walk_down,
        input.walk_left,
        input.walk_right,
        input.camera_up,
        input.camera_down,
        input.camera_left,
        input.camera_right,
        input.screen_pause,
        input.screen_resume,
        input.screen_pause_toggle);
}

MacroFrame frame_from_character_switch() {
    MacroFrame frame{};
    frame.character_switch = true;
    return frame;
}

MacroFrame frame_from_one_hit_kill(bool toggle, bool value) {
    MacroFrame frame{};
    frame.one_hit_kill_toggle = toggle;
    frame.one_hit_kill_set = !toggle;
    frame.one_hit_kill_value = value;
    return frame;
}

MacroFrame frame_from_held(const HeldMacroInput& input) {
    return frame_from_parts(
        input.buttons,
        input.global_buttons,
        input.actions,
        input.move_up,
        input.move_down,
        input.move_left,
        input.move_right,
        input.walk_up,
        input.walk_down,
        input.walk_left,
        input.walk_right,
        input.camera_up,
        input.camera_down,
        input.camera_left,
        input.camera_right,
        input.screen_pause,
        input.screen_resume,
        input.screen_pause_toggle);
}

MacroFrame frame_from_wait_condition(
    const HeldMacroInput& input,
    uint32_t condition,
    int arg,
    uint32_t compare,
    float value,
    uint32_t value_u32,
    uint32_t max_ticks) {
    auto frame = frame_from_held(input);
    frame.wait_condition = condition;
    frame.wait_arg = arg;
    frame.wait_compare = compare;
    frame.wait_value = value;
    frame.wait_value_u32 = value_u32;
    frame.wait_initial_u32 = 0;
    frame.wait_initial_valid = false;
    frame.wait_max_ticks = max_ticks;
    frame.wait_elapsed_ticks = 0;
    return frame;
}

bool parse_macro_input(
    std::string expression,
    ParsedMacroInput& input,
    uint32_t character_role,
    bool switch_character_mode = false,
    uint32_t releasable_actions = 0) {
    input = {};

    for (auto& c : expression) {
        if (c == '+' || c == '|' || c == ',') {
            c = ' ';
        }
    }

    std::istringstream stream{ expression };
    std::string token{};
    bool found_token = false;
    while (stream >> token) {
        const auto normalized = normalize_button_token(token);
        if (normalized.empty() || normalized == "NONE" || normalized == "WAIT" || normalized == "0") {
            found_token = true;
            continue;
        }

        if (normalized == "FREEZE" || normalized == "SCREEN_FREEZE" || normalized == "SCREEN_PAUSE" ||
            normalized == "TRAINER_PAUSE" || normalized == "FRAME_PAUSE") {
            input.screen_pause = true;
            found_token = true;
            continue;
        }

        if (normalized == "UNFREEZE" || normalized == "RESUME" || normalized == "UNPAUSE" ||
            normalized == "SCREEN_RESUME" || normalized == "SCREEN_UNPAUSE") {
            input.screen_resume = true;
            found_token = true;
            continue;
        }

        if (normalized == "TOGGLE_FREEZE" || normalized == "TOGGLE_PAUSE" || normalized == "SCREEN_PAUSE_TOGGLE") {
            input.screen_pause_toggle = true;
            found_token = true;
            continue;
        }

        uint32_t action_index = 0;
        if (parse_action_name(token, action_index)) {
            if (action_index < MACRO_ACTION_COUNT) {
                if (!(releasable_actions & MACRO_ACTION_BIT(action_index)) &&
                    !macro_action_valid_for_parse(action_index, character_role, switch_character_mode)) {
                    return false;
                }
                input.actions |= MACRO_ACTION_BIT(action_index);
                found_token = true;
                continue;
            }
            return false;
        }

        int direction_x = 0;
        int direction_y = 0;
        if (parse_right_analog_name(token, direction_x, direction_y)) {
            apply_camera_direction_to_input(input, direction_x, direction_y);
            found_token = true;
            continue;
        }

        if (parse_left_analog_name(token, direction_x, direction_y)) {
            apply_direction_to_input(input, direction_x, direction_y);
            found_token = true;
            continue;
        }

        uint32_t button = 0;
        if (!parse_button_name(token, button)) {
            return false;
        }
        input.buttons |= button;
        if ((button & PAD_BUTTON_GLOBAL_ROUTE_MASK) != 0) {
            input.global_buttons |= button;
        }
        found_token = true;
    }

    return found_token;
}

bool parse_playback_command(
    std::string expression,
    MacroFrame& frame,
    uint32_t character_role,
    bool switch_character_mode = false) {
    ParsedMacroInput input{};
    if (!parse_macro_input(std::move(expression), input, character_role, switch_character_mode)) {
        return false;
    }

    frame = frame_from_input(input);
    return true;
}

void hold_input(HeldMacroInput& held, const ParsedMacroInput& input) {
    held.buttons |= input.buttons;
    held.global_buttons |= input.global_buttons;
    held.actions |= input.actions;
    held.move_up |= input.move_up;
    held.move_down |= input.move_down;
    held.move_left |= input.move_left;
    held.move_right |= input.move_right;
    held.walk_up |= input.walk_up;
    held.walk_down |= input.walk_down;
    held.walk_left |= input.walk_left;
    held.walk_right |= input.walk_right;
    held.camera_up |= input.camera_up;
    held.camera_down |= input.camera_down;
    held.camera_left |= input.camera_left;
    held.camera_right |= input.camera_right;
    held.screen_pause |= input.screen_pause;
    held.screen_resume |= input.screen_resume;
    held.screen_pause_toggle |= input.screen_pause_toggle;
}

void release_input(HeldMacroInput& held, const ParsedMacroInput& input) {
    held.buttons &= ~input.buttons;
    held.global_buttons &= ~input.global_buttons;
    held.actions &= ~input.actions;
    if (input.move_up) {
        held.move_up = false;
    }
    if (input.move_down) {
        held.move_down = false;
    }
    if (input.move_left) {
        held.move_left = false;
    }
    if (input.move_right) {
        held.move_right = false;
    }
    if (input.walk_up) {
        held.walk_up = false;
    }
    if (input.walk_down) {
        held.walk_down = false;
    }
    if (input.walk_left) {
        held.walk_left = false;
    }
    if (input.walk_right) {
        held.walk_right = false;
    }
    if (input.camera_up) {
        held.camera_up = false;
    }
    if (input.camera_down) {
        held.camera_down = false;
    }
    if (input.camera_left) {
        held.camera_left = false;
    }
    if (input.camera_right) {
        held.camera_right = false;
    }
    if (input.screen_pause) {
        held.screen_pause = false;
    }
    if (input.screen_resume) {
        held.screen_resume = false;
    }
    if (input.screen_pause_toggle) {
        held.screen_pause_toggle = false;
    }
}

bool append_playback_frames(std::vector<MacroFrame>& frames, uint32_t frame_count, const MacroFrame& frame) {
    if (frame_count == 0 || frame_count > MAX_PLAYBACK_FRAMES || frames.size() > MAX_PLAYBACK_FRAMES - frame_count) {
        return false;
    }

    frames.insert(frames.end(), frame_count, frame);
    return true;
}

uint32_t add_macro_source_line(MacroClip& clip, uint32_t line_number, const std::string& text) {
    if (clip.source_lines.size() >= INVALID_MACRO_SOURCE_LINE_INDEX) {
        return INVALID_MACRO_SOURCE_LINE_INDEX;
    }

    clip.source_lines.push_back(MacroSourceLine{ line_number, text });
    return (uint32_t)clip.source_lines.size() - 1;
}

void tag_appended_frames(std::vector<MacroFrame>& frames, size_t first_frame, uint32_t source_line_index) {
    if (source_line_index == INVALID_MACRO_SOURCE_LINE_INDEX || first_frame >= frames.size()) {
        return;
    }

    for (size_t frame_index = first_frame; frame_index < frames.size(); ++frame_index) {
        frames[frame_index].source_line_index = source_line_index;
    }
}

bool append_tap_macro(
    std::vector<MacroFrame>& frames,
    HeldMacroInput& held,
    const std::string& input_expression,
    uint32_t ticks,
    uint32_t character_role,
    bool switch_character_mode) {
    ParsedMacroInput input{};
    if (ticks == 0 || !parse_macro_input(input_expression, input, character_role, switch_character_mode)) {
        return false;
    }

    // A directed reset already pressed the mapped button. Give the next ordinary tap its own edge.
    const auto reset = MACRO_ACTION_BIT(MACRO_ACTION_RESET_CAMERA);
    if (!frames.empty() && frames.back().hook_command.kind == macro_hook::Kind::CameraReset &&
        (input.actions & reset) && !(held.actions & reset)) {
        if (!append_playback_frames(frames, 1, frame_from_held(held))) return false;
    }

    const auto saved_held = held;
    hold_input(held, input);
    const bool ok = append_playback_frames(frames, ticks, frame_from_held(held));
    held = saved_held;
    return ok;
}

bool append_direction_button_macro(
    std::vector<MacroFrame>& frames,
    HeldMacroInput& held,
    const std::string& direction_expression,
    const std::string& input_expression,
    uint32_t ticks,
    uint32_t character_role,
    bool switch_character_mode) {
    ParsedMacroInput direction{};
    ParsedMacroInput input{};
    if (ticks == 0 || !parse_macro_input(direction_expression, direction, character_role, switch_character_mode) ||
        !parse_macro_input(input_expression, input, character_role, switch_character_mode)) {
        return false;
    }

    const auto saved_held = held;
    hold_input(held, direction);
    hold_input(held, input);
    const bool ok = append_playback_frames(frames, ticks, frame_from_held(held));
    held = saved_held;
    return ok;
}

bool append_back_forward_macro(
    std::vector<MacroFrame>& frames,
    HeldMacroInput& held,
    const std::string& back_expression,
    const std::string& forward_expression,
    const std::string& input_expression,
    uint32_t character_role,
    bool switch_character_mode) {
    ParsedMacroInput back{};
    ParsedMacroInput forward{};
    ParsedMacroInput input{};
    if (!parse_macro_input(back_expression, back, character_role, switch_character_mode) ||
        !parse_macro_input(forward_expression, forward, character_role, switch_character_mode) ||
        !parse_macro_input(input_expression, input, character_role, switch_character_mode)) {
        return false;
    }

    const auto saved_held = held;
    bool ok = true;

    hold_input(held, back);
    ok &= append_playback_frames(frames, 1, frame_from_held(held));

    hold_input(held, forward);
    release_input(held, back);
    ok &= append_playback_frames(frames, 1, frame_from_held(held));

    release_input(held, forward);
    hold_input(held, input);
    ok &= append_playback_frames(frames, 1, frame_from_held(held));

    held = saved_held;
    return ok;
}

void update_analog_info_for_macro(kAnlg* analog) {
    _asm {
            pushad
            mov esi, [analog]
            call UPDATE_ANALOG_INFO_CALL
            popad
    }
}

void get_pad_analog_level(sDevil4Pad* pad, kAnlg* analog, bool right_side) {
    if (!pad || !analog) {
        return;
    }

    const float analog_x = pad->mPadInfo[0].mAnlg[right_side].x;
    const float analog_y = pad->mPadInfo[0].mAnlg[right_side].y;

    if ((0.24f <= std::abs(analog_x)) || (0.24f <= std::abs(analog_y))) {
        analog->x = (short)(int)(analog_x * 127.0f);
        analog->y = (short)(int)(analog_y * 127.0f);
    }
    else {
        analog->x = 0;
        analog->y = 0;
    }
}

void keyboard_to_analog(kAnlg* input, int char_id, int key_id) {
    if (!input) {
        return;
    }

    sKeyboard* keyboard = get_keyboard_safe();
    if (!keyboard) {
        return;
    }

    short analog = input->y;
    short analog_shift = analog >> 0x1f;
    if ((int)((analog ^ analog_shift) - analog_shift) < 0x40) {
        uint32_t key = 0;
        if (char_id == 0) {
            read_saved_key_binding(0x1b0 + key_id * 16, key);
        }
        else if (char_id == 1) {
            read_saved_key_binding(0x298 + key_id * 16, key);
        }
        else {
            key = 0;
        }

        if (keyboard_input_down(keyboard, key, 0x40)) {
            input->x = ANALOG_MAX;
        }

        if (char_id == 0) {
            read_saved_key_binding(0x1b4 + key_id * 16, key);
        }
        else if (char_id == 1) {
            read_saved_key_binding(0x29c + key_id * 16, key);
        }
        else {
            key = 0;
        }

        if (keyboard_input_down(keyboard, key, 0x10)) {
            input->y = ANALOG_MIN;
        }
    }

    analog = input->x;
    analog_shift = analog >> 0x1f;
    if ((int)((analog ^ analog_shift) - analog_shift) < 0x40) {
        uint32_t key = 0;
        if (char_id == 0) {
            read_saved_key_binding(0x1bc + key_id * 16, key);
        }
        else if (char_id == 1) {
            read_saved_key_binding(0x2a4 + key_id * 16, key);
        }
        else {
            key = 0;
        }

        if (keyboard_input_down(keyboard, key, 0x40)) {
            input->x = ANALOG_MAX;
        }

        if (char_id == 0) {
            read_saved_key_binding(0x1b8 + key_id * 4, key);
        }
        else if (char_id == 1) {
            read_saved_key_binding(0x2a0 + key_id * 4, key);
        }
        else {
            key = 0;
        }

        if (keyboard_input_down(keyboard, key, 0x10)) {
            input->x = ANALOG_MIN;
        }
    }
}

bool write_base_player_input_snapshot(cPeripheral* peripheral) {
    if (!peripheral) {
        return false;
    }

    auto* pad = get_global_pad_safe();
    if (!pad) {
        return false;
    }

    peripheral->mPadBtnOn = pad->mPadInfo[0].mBtn.on;
    peripheral->mPadBtnTrg = pad->mPadInfo[0].mBtn.trg;
    peripheral->mPadBtnRel = pad->mPadInfo[0].mBtn.rel;
    std::memcpy(&peripheral->mPadBtnPress, &pad->mPadInfo[0].mPress, sizeof(float) * 15);

    peripheral->mAnlgL = {};
    get_pad_analog_level(pad, &peripheral->mAnlgL, false);
    keyboard_to_analog(&peripheral->mAnlgL, 0, 0);
    update_analog_info_for_macro(&peripheral->mAnlgL);

    peripheral->mAnlgR = {};
    get_pad_analog_level(pad, &peripheral->mAnlgR, true);
    keyboard_to_analog(&peripheral->mAnlgR, 0, 1);
    update_analog_info_for_macro(&peripheral->mAnlgR);

    peripheral->mHoldAnlgL = peripheral->mAnlgL;
    peripheral->mIsHold = false;
    return true;
}

void set_pad_press(cPeripheral* peripheral, uint32_t buttons, uint32_t button_mask, size_t press_index) {
    if ((buttons & button_mask) == 0 || press_index >= 15) {
        return;
    }

    peripheral->mPadBtnPress[press_index] = std::max(peripheral->mPadBtnPress[press_index], 1.0f);
}

void apply_button_press_values(cPeripheral* peripheral, uint32_t buttons) {
    if (!peripheral) {
        return;
    }

    set_pad_press(peripheral, buttons, PAD_BUTTON_L1, PAD_PRESS_L1);
    set_pad_press(peripheral, buttons, PAD_BUTTON_L2, PAD_PRESS_L2);
    set_pad_press(peripheral, buttons, PAD_BUTTON_R1, PAD_PRESS_R1);
    set_pad_press(peripheral, buttons, PAD_BUTTON_R2, PAD_PRESS_R2);
    set_pad_press(peripheral, buttons, PAD_BUTTON_SELECT, PAD_PRESS_SELECT);
    set_pad_press(peripheral, buttons, PAD_BUTTON_L3, PAD_PRESS_L3);
    set_pad_press(peripheral, buttons, PAD_BUTTON_R3, PAD_PRESS_R3);
}

void apply_global_pad_route_for_macro(
    const MacroFrame& frame,
    uint32_t routed_buttons,
    uint32_t previous_routed_buttons,
    uint32_t player_index) {
    if (player_index >= 4) {
        player_index = 0;
    }

    auto* pad = get_global_pad_safe();
    if (!pad) {
        last_global_routed_buttons[player_index] = routed_buttons;
        last_global_right_analog[player_index] = frame.has_right_analog;
        return;
    }

    auto& pad_info = pad->mPadInfo[0];
    const uint32_t pressed_buttons = routed_buttons & ~previous_routed_buttons;
    const uint32_t released_buttons = previous_routed_buttons & ~routed_buttons;

    pad_info.mBtn.on &= ~previous_routed_buttons;
    pad_info.mBtn.on |= routed_buttons;
    pad_info.mBtn.trg |= pressed_buttons;
    pad_info.mBtn.rel |= released_buttons;
    set_global_pad_press(pad_info.mPress, routed_buttons);

    if (frame.has_right_analog) {
        pad_info.mAnlg[1].x = std::clamp(
            pad_info.mAnlg[1].x + (static_cast<float>(frame.right_x) / static_cast<float>(ANALOG_MAX)),
            -1.0f,
            1.0f);
        pad_info.mAnlg[1].y = std::clamp(
            pad_info.mAnlg[1].y + (static_cast<float>(frame.right_y) / static_cast<float>(ANALOG_MAX)),
            -1.0f,
            1.0f);
    }
    else if (last_global_right_analog[player_index]) {
        pad_info.mAnlg[1].x = 0.0f;
        pad_info.mAnlg[1].y = 0.0f;
    }

    last_global_routed_buttons[player_index] = routed_buttons;
    last_global_right_analog[player_index] = frame.has_right_analog;
}

void set_playback_status(const std::string& message) {
    strncpy_s(Macro::playback_status, message.c_str(), _TRUNCATE);
}

bool check_playback_requirements(uint32_t clip_index, uint32_t role) {
    if (clip_index >= Macro::playback_clips.size()) {
        set_playback_status("Playback blocked: no clip selected.");
        return false;
    }
    const auto& clip = Macro::playback_clips[clip_index];
    if (!clip_matches_character_role(clip, role)) {
        set_playback_status(role == MACRO_CHARACTER_INVALID ? "Playback needs a valid Nero or Dante player." :
            std::string("Selected clip requires ") + character_role_label(clip.character_role) +
            "; playback would start as " + character_role_label(role) + ".");
        return false;
    }
    if (clip.uses_hook_commands && !single_player_actions_allowed()) {
        set_playback_status("Hook commands require offline single-player gameplay.");
        return false;
    }
    for (const auto& req : macro_setup.requirements) {
        if (const char* missing = macro_hook::missing_requirement(req.item, role)) {
            set_playback_status("Line " + std::to_string(req.line) + ": missing requirement: " + missing + ".");
            return false;
        }
    }
    return true;
}

uEnemy_Old* select_hit_confirm_enemy(uPlayer_old* player) {
    if (!player) {
        return nullptr;
    }

    uEnemy_Old* candidates[] = {
        player->lockOnTargetPtr3,
        player->lockOnTargetPtr1,
        player->lockOnTargetPtr2,
        player->lockOnTargetPtr4,
    };

    for (auto* enemy : candidates) {
        if (enemy) {
            return enemy;
        }
    }

    uint32_t visited = 0;
    for (uEnemy_Old* enemy = (uEnemy_Old*)devil4_sdk::get_moveline_top(15); enemy && visited < MAX_ENEMY_CHAIN_SCAN; enemy = enemy->nextEnemy, ++visited) {
        if (enemy->isActive) {
            return enemy;
        }
    }

    return nullptr;
}

EnemyHitSample capture_enemy_hit_sample(uPlayer_old* player) {
    EnemyHitSample sample{};

    __try {
        auto* enemy = select_hit_confirm_enemy(player);
        if (!enemy) {
            return sample;
        }

        sample.valid = true;
        sample.ptr = reinterpret_cast<uintptr_t>(enemy);

        if (auto* damage = get_enemy_damage_block(enemy)) {
            sample.damage_valid = true;
            sample.hp = damage->HP;
            sample.hp_taken = damage->HPTaken;
            sample.stun = damage->stun[0];
            sample.displacement = damage->displacement[0];
        }
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        std::memset(&sample, 0, sizeof(sample));
    }

    return sample;
}

void reset_hit_confirmed_wait_state() {
    last_hit_confirmed_enemy = {};
    has_last_hit_confirmed_enemy = false;
}

bool is_hit_confirmed_delta(const EnemyHitSample& previous, const EnemyHitSample& current) {
    if (!previous.valid || !current.valid || previous.ptr != current.ptr ||
        !previous.damage_valid || !current.damage_valid) {
        return false;
    }

    const float hp_delta = current.hp - previous.hp;
    const float hp_taken_delta = current.hp_taken - previous.hp_taken;
    const int stun_delta = current.stun - previous.stun;
    const int displacement_delta = current.displacement - previous.displacement;

    if (hp_delta < -0.01f) {
        return true;
    }
    if (hp_taken_delta > 0.01f) {
        return true;
    }
    if (stun_delta > 0) {
        return true;
    }
    if (previous.displacement == 0 && current.displacement != 0) {
        return true;
    }
    return displacement_delta > 0;
}

bool evaluate_hit_confirmed_wait_condition(const MacroFrame& frame) {
    auto* player = get_local_player_safe();
    if (!player) {
        reset_hit_confirmed_wait_state();
        return false;
    }

    const auto sample = capture_enemy_hit_sample(player);
    if (!sample.valid || !sample.damage_valid) {
        reset_hit_confirmed_wait_state();
        return false;
    }

    if (frame.wait_elapsed_ticks == 0 || !has_last_hit_confirmed_enemy ||
        !last_hit_confirmed_enemy.valid || last_hit_confirmed_enemy.ptr != sample.ptr) {
        last_hit_confirmed_enemy = sample;
        has_last_hit_confirmed_enemy = true;
        return false;
    }

    const bool confirmed = is_hit_confirmed_delta(last_hit_confirmed_enemy, sample);
    last_hit_confirmed_enemy = sample;
    has_last_hit_confirmed_enemy = true;
    return confirmed;
}

uEnemy_Old* get_enemy_chain_head_safe() {
    __try {
        return (uEnemy_Old*)devil4_sdk::get_moveline_top(15);
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return nullptr;
    }
}

bool read_enemy_chain_link_safe(uEnemy_Old* enemy, uEnemy_Old*& next_enemy) {
    next_enemy = nullptr;

    __try {
        if (!enemy) {
            return false;
        }

        next_enemy = enemy->nextEnemy;
        return true;
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        next_enemy = nullptr;
        return false;
    }
}

std::vector<uEnemy_Old*> collect_enemy_chain() {
    std::vector<uEnemy_Old*> enemies{};
    for (uEnemy_Old* enemy = get_enemy_chain_head_safe(); enemy && enemies.size() < MAX_ENEMY_CHAIN_SCAN;) {
        enemies.push_back(enemy);

        uEnemy_Old* next_enemy = nullptr;
        if (!read_enemy_chain_link_safe(enemy, next_enemy)) {
            break;
        }
        enemy = next_enemy;
    }
    return enemies;
}

bool is_boss_enemy_id(int enemy_id) {
    switch (enemy_id) {
    case BERIAL:
    case BAEL:
    case ECHIDNA:
    case CREDO:
    case AGNUS:
    case SAVIOR:
    case SANCTUS_M11:
    case SANCTUS_M20:
        return true;
    default:
        return false;
    }
}

bool is_finite_vector3(const Vector3f& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool is_plausible_setup_enemy_position(const Vector3f& position) {
    constexpr float MAX_SETUP_ENEMY_COORD_ABS = 8000.0f;
    return std::fabs(position.x) <= MAX_SETUP_ENEMY_COORD_ABS &&
        std::fabs(position.y) <= MAX_SETUP_ENEMY_COORD_ABS &&
        std::fabs(position.z) <= MAX_SETUP_ENEMY_COORD_ABS;
}

uDamage_Old* get_enemy_damage_block(uEnemy_Old* enemy) {
    if (!enemy) {
        return nullptr;
    }

    const int enemy_id = (int)enemy->ID;
    if (is_boss_enemy_id(enemy_id)) {
        return nullptr;
    }

    const int damage_offset = EnemyTracker::get_enemy_specific_damage_offset(enemy_id);
    if (damage_offset == 0) {
        return nullptr;
    }

    return (uDamage_Old*)((char*)enemy + damage_offset);
}

bool is_live_macro_setup_enemy(uEnemy_Old* enemy) {
    __try {
        if (!enemy || !enemy->isActive) {
            return false;
        }

        if (!is_finite_vector3(enemy->position) || !is_finite_vector3(enemy->rotation) ||
            !is_plausible_setup_enemy_position(enemy->position)) {
            return false;
        }

        if (auto* damage = get_enemy_damage_block(enemy)) {
            if (damage->isDead || !std::isfinite(damage->HP) || damage->HP <= 0.0f) {
                return false;
            }
        }

        return true;
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

uDamage_Old* writable_enemy_health(uEnemy_Old* enemy) {
    if (!is_live_macro_setup_enemy(enemy) || !supports_enemy_hp(enemy->ID)) return nullptr;
    auto* damage = get_enemy_damage_block(enemy);
    return damage && std::isfinite(damage->HPMax) && damage->HPMax > 0.0f ? damage : nullptr;
}

uint32_t count_live_macro_setup_enemies(int enemy_id) {
    uint32_t count = 0;
    for (auto* enemy : collect_enemy_chain()) {
        if (is_live_macro_setup_enemy(enemy) && (int)enemy->ID == enemy_id) {
            ++count;
        }
    }
    return count;
}

bool capture_enemy_snapshot(uEnemy_Old* enemy, BattleEnemySnapshot& snapshot) {
    std::memset(&snapshot, 0, sizeof(snapshot));
    snapshot.id = -1;

    if (!enemy) {
        return false;
    }

    __try {
        snapshot.ptr = reinterpret_cast<uintptr_t>(enemy);
        snapshot.id = (int)enemy->ID;
        snapshot.is_active = enemy->isActive;
        snapshot.in_battle = enemy->inBattle;
    snapshot.team = enemy->team;
    snapshot.position = enemy->position;
    snapshot.velocity = enemy->velocity;
    snapshot.rotation = enemy->rotation;
    snapshot.dt = enemy->DT;
    snapshot.dt_timer = enemy->DTTimer;

        if (!is_boss_enemy_id(snapshot.id)) {
            if (snapshot.id == BERIAL) {
                snapshot.berial_fire = enemy->berialFire;
                snapshot.berial_fire_timer = enemy->berialFireTimer;
            }
            if (snapshot.id == GLADIUS) {
                snapshot.gladius_timer = enemy->gladiusTimer;
                snapshot.gladius_buried = enemy->gladiusBuried;
            }
            if (snapshot.id == MEPHISTO || snapshot.id == FAUST) {
                snapshot.faust_cloak = enemy->faustCloak;
                snapshot.faust_cloak_timer = enemy->faustCloakTimer;
            }
            if (snapshot.id == BLITZ) {
                snapshot.blitz_electric = enemy->blitzElectric;
                snapshot.blitz_electric_timer = enemy->blitzElectricTimer;
                snapshot.blitz_electric_suicide_timer = enemy->blitzElectricSuicideTimer;
            }
            if (snapshot.id == ANGELO_BIANCO || snapshot.id == ANGELO_ALTO) {
                snapshot.angelo_shield = enemy->angeloShield;
            }
        }

        snapshot.damage_valid = false;
        if (!is_boss_enemy_id(snapshot.id)) {
            if (auto* damage = get_enemy_damage_block(enemy)) {
                snapshot.damage_valid = true;
                snapshot.hp = damage->HP;
                snapshot.hp_max = damage->HPMax;
                snapshot.hp_taken = damage->HPTaken;
                snapshot.prev_damage_resist = damage->prevDamageResist;
                std::copy(std::begin(damage->stun), std::end(damage->stun), std::begin(snapshot.stun));
                std::copy(std::begin(damage->displacement), std::end(damage->displacement), std::begin(snapshot.displacement));
                snapshot.is_dead = damage->isDead;
                snapshot.stun_reset_timer = damage->stunResetTimer;
            }
        }

        return true;
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        std::memset(&snapshot, 0, sizeof(snapshot));
        snapshot.id = -1;
        return false;
    }
}

void apply_enemy_stable_snapshot(uEnemy_Old* enemy, const BattleEnemySnapshot& snapshot) {
    if (!enemy) {
        return;
    }

    enemy->position = snapshot.position;
    enemy->velocity = snapshot.velocity;
    enemy->rotation = snapshot.rotation;
}

void apply_enemy_combat_snapshot(uEnemy_Old* enemy, const BattleEnemySnapshot& snapshot) {
    if (!enemy) {
        return;
    }

    if (is_boss_enemy_id(snapshot.id)) {
        return;
    }

    if (snapshot.damage_valid) {
        if (auto* damage = get_enemy_damage_block(enemy)) {
            damage->HP = snapshot.hp;
            damage->HPMax = snapshot.hp_max;
            damage->HPTaken = snapshot.hp_taken;
            damage->prevDamageResist = snapshot.prev_damage_resist;
            std::copy(std::begin(snapshot.stun), std::end(snapshot.stun), std::begin(damage->stun));
            std::copy(std::begin(snapshot.displacement), std::end(snapshot.displacement), std::begin(damage->displacement));
            damage->stunResetTimer = snapshot.stun_reset_timer;
        }
    }
}

std::string position_snapshot_label() {
    if (!position_snapshot.valid) {
        return "Battle Snapshot: <none>";
    }

    char buffer[320]{};
    std::snprintf(
        buffer,
        sizeof(buffer),
        "Battle Snapshot: %s, mission/room %u/%u, enemies %u chain / %u active, player %s, camera %s",
        character_role_label(position_snapshot.player_character_role),
        position_snapshot.mission_id,
        position_snapshot.room_id,
        position_snapshot.enemy_chain_count,
        position_snapshot.active_enemy_count,
        format_vec3_short(position_snapshot.player_position).c_str(),
        position_snapshot.camera_valid ? "yes" : "no");
    return buffer;
}

void clear_player_resource_snapshots() {
    for (auto& snapshot : position_snapshot.player_resources) {
        snapshot = {};
    }
}

bool capture_player_resource_snapshot(uPlayer_old* player, PlayerResourceSnapshot& snapshot, bool was_active) {
    snapshot = {};

    __try {
        if (!player) {
            return false;
        }

        const uint32_t role = character_role_from_player_safe(player);
        if (role >= MACRO_CHARACTER_ROLE_COUNT) {
            return false;
        }

        snapshot.valid = true;
        snapshot.actor_ptr = reinterpret_cast<uintptr_t>(player);
        snapshot.role = role;
        snapshot.was_active = was_active;
        snapshot.current_style = player->currentStyle;
        snapshot.hp = player->damageStruct.HP;
        snapshot.hp_max = player->damageStruct.HPMax;
        snapshot.hp_taken = player->damageStruct.HPTaken;
        snapshot.prev_damage_resist = player->damageStruct.prevDamageResist;
        snapshot.dt = player->DT;
        snapshot.max_dt = player->maxDT;
        snapshot.dt_active = player->dtActive;
        snapshot.exceed_level = player->exceedLevel;
        snapshot.exceed_timer = player->exceedTimer;
        snapshot.guard_req1 = player->guardReq1;
        snapshot.guard_req2 = player->guardReq2;
        snapshot.guard_timer = player->guardTimer;
        snapshot.revenge_gauge = player->revengeGauge;
        snapshot.disaster_gauge = player->disasterGauge;
        snapshot.dreadnaught = player->dreadnaught;
        return true;
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        snapshot = {};
        return false;
    }
}

void copy_player_resource_snapshot_to_legacy_fields(const PlayerResourceSnapshot& snapshot) {
    if (!snapshot.valid) {
        return;
    }

    position_snapshot.player_current_style = snapshot.current_style;
    position_snapshot.player_hp = snapshot.hp;
    position_snapshot.player_hp_max = snapshot.hp_max;
    position_snapshot.player_hp_taken = snapshot.hp_taken;
    position_snapshot.player_prev_damage_resist = snapshot.prev_damage_resist;
    position_snapshot.player_dt = snapshot.dt;
    position_snapshot.player_max_dt = snapshot.max_dt;
    position_snapshot.player_dt_active = snapshot.dt_active;
    position_snapshot.player_exceed_level = snapshot.exceed_level;
    position_snapshot.player_exceed_timer = snapshot.exceed_timer;
    position_snapshot.player_guard_req1 = snapshot.guard_req1;
    position_snapshot.player_guard_req2 = snapshot.guard_req2;
    position_snapshot.player_guard_timer = snapshot.guard_timer;
    position_snapshot.player_revenge_gauge = snapshot.revenge_gauge;
    position_snapshot.player_disaster_gauge = snapshot.disaster_gauge;
    position_snapshot.player_dreadnaught = snapshot.dreadnaught;
}

uPlayer_old* get_player_for_role_safe(uint32_t role) {
    if (role >= MACRO_CHARACTER_ROLE_COUNT) {
        return nullptr;
    }

    if (auto* player = get_local_player_safe()) {
        if (character_role_from_player_safe(player) == role) {
            return player;
        }
    }

    if (!CharSwitcher::is_ready()) {
        return nullptr;
    }

    uintptr_t candidates[] = {
        CharSwitcher::primary_actor_address(),
        CharSwitcher::secondary_actor_address(),
        CharSwitcher::inactive_actor_address(),
        CharSwitcher::current_actor_address(),
    };

    for (uintptr_t candidate : candidates) {
        if (candidate == 0) {
            continue;
        }

        auto* player = reinterpret_cast<uPlayer_old*>(candidate);
        if (character_role_from_player_safe(player) == role) {
            return player;
        }
    }

    return nullptr;
}

void capture_player_resource_snapshots(uPlayer_old* active_player) {
    clear_player_resource_snapshots();

    PlayerResourceSnapshot active_snapshot{};
    if (capture_player_resource_snapshot(active_player, active_snapshot, true) &&
        active_snapshot.role < MACRO_CHARACTER_ROLE_COUNT) {
        position_snapshot.player_resources[active_snapshot.role] = active_snapshot;
        copy_player_resource_snapshot_to_legacy_fields(active_snapshot);
    }

    if (!CharSwitcher::is_ready()) {
        return;
    }

    uintptr_t candidates[] = {
        CharSwitcher::primary_actor_address(),
        CharSwitcher::secondary_actor_address(),
        CharSwitcher::inactive_actor_address(),
    };

    for (uintptr_t candidate : candidates) {
        if (candidate == 0 || candidate == reinterpret_cast<uintptr_t>(active_player)) {
            continue;
        }

        auto* player = reinterpret_cast<uPlayer_old*>(candidate);
        PlayerResourceSnapshot snapshot{};
        if (!capture_player_resource_snapshot(player, snapshot, false) ||
            snapshot.role >= MACRO_CHARACTER_ROLE_COUNT) {
            continue;
        }

        if (!position_snapshot.player_resources[snapshot.role].valid) {
            position_snapshot.player_resources[snapshot.role] = snapshot;
        }
    }
}

void apply_player_resource_snapshot_values(uPlayer_old* player, const PlayerResourceSnapshot& snapshot, bool clear_input) {
    if (!restore_resources_snapshot || !player || !snapshot.valid) {
        return;
    }

    if (clear_input) {
        clear_player_input_snapshot(player);
    }

    __try {
        player->currentStyle = snapshot.current_style;
        player->damageStruct.HP = snapshot.hp;
        player->damageStruct.HPMax = snapshot.hp_max;
        player->damageStruct.HPTaken = snapshot.hp_taken;
        player->damageStruct.prevDamageResist = snapshot.prev_damage_resist;
        player->DT = snapshot.dt;
        player->maxDT = snapshot.max_dt;
        player->exceedLevel = snapshot.exceed_level;
        player->exceedTimer = snapshot.exceed_timer;
        player->guardReq1 = snapshot.guard_req1;
        player->guardReq2 = snapshot.guard_req2;
        player->guardTimer = snapshot.guard_timer;
        player->revengeGauge = snapshot.revenge_gauge;
        player->disasterGauge = snapshot.disaster_gauge;
        player->dreadnaught = snapshot.dreadnaught;
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return;
    }
}

void clear_player_input_snapshot(uPlayer_old* player) {
    if (!player) {
        return;
    }

    std::fill(std::begin(player->inputHold), std::end(player->inputHold), 0);
    std::fill(std::begin(player->inputPress), std::end(player->inputPress), 0);
    std::fill(std::begin(player->inputRelease), std::end(player->inputRelease), 0);
    player->buttonInputRaw = 0;
    player->stickInputRaw = 0;
    player->lStickDirection = 0.0f;
    player->stickPastThreshold = false;
    player->bufferedJump = 0;
    player->tiltForward = false;
    player->tiltBack = false;
    player->tiltBackForward = false;
    std::fill_n(Macro::last_buttons, 4, 0);
    Macro::clear_input_frames = 2;
    Macro::input_active = Macro::clear_input_frames > 0 || (Macro::mod_enabled && Macro::playback_enabled);
}

void apply_player_resource_snapshot(uPlayer_old* player) {
    if (!restore_resources_snapshot || !player) {
        return;
    }

    const uint32_t role = character_role_from_player_safe(player);
    if (role < MACRO_CHARACTER_ROLE_COUNT && position_snapshot.player_resources[role].valid) {
        apply_player_resource_snapshot_values(player, position_snapshot.player_resources[role], true);
        return;
    }

    PlayerResourceSnapshot legacy_snapshot{};
    legacy_snapshot.valid = true;
    legacy_snapshot.actor_ptr = reinterpret_cast<uintptr_t>(player);
    legacy_snapshot.role = role;
    legacy_snapshot.was_active = true;
    legacy_snapshot.current_style = position_snapshot.player_current_style;
    legacy_snapshot.hp = position_snapshot.player_hp;
    legacy_snapshot.hp_max = position_snapshot.player_hp_max;
    legacy_snapshot.hp_taken = position_snapshot.player_hp_taken;
    legacy_snapshot.prev_damage_resist = position_snapshot.player_prev_damage_resist;
    legacy_snapshot.dt = position_snapshot.player_dt;
    legacy_snapshot.max_dt = position_snapshot.player_max_dt;
    legacy_snapshot.dt_active = position_snapshot.player_dt_active;
    legacy_snapshot.exceed_level = position_snapshot.player_exceed_level;
    legacy_snapshot.exceed_timer = position_snapshot.player_exceed_timer;
    legacy_snapshot.guard_req1 = position_snapshot.player_guard_req1;
    legacy_snapshot.guard_req2 = position_snapshot.player_guard_req2;
    legacy_snapshot.guard_timer = position_snapshot.player_guard_timer;
    legacy_snapshot.revenge_gauge = position_snapshot.player_revenge_gauge;
    legacy_snapshot.disaster_gauge = position_snapshot.player_disaster_gauge;
    legacy_snapshot.dreadnaught = position_snapshot.player_dreadnaught;
    apply_player_resource_snapshot_values(player, legacy_snapshot, true);
}

void clear_pending_player_resource_restore() {
    std::fill(std::begin(pending_player_resource_restore), std::end(pending_player_resource_restore), false);
}

void queue_pending_inactive_player_resource_restore(uint32_t active_role) {
    clear_pending_player_resource_restore();

    if (!restore_resources_snapshot) {
        return;
    }

    for (uint32_t role = 0; role < MACRO_CHARACTER_ROLE_COUNT; ++role) {
        if (role != active_role && position_snapshot.player_resources[role].valid) {
            pending_player_resource_restore[role] = true;
        }
    }
}

void apply_inactive_player_resource_snapshots(uint32_t active_role) {
    if (!restore_resources_snapshot || !CharSwitcher::is_ready()) {
        return;
    }

    for (uint32_t role = 0; role < MACRO_CHARACTER_ROLE_COUNT; ++role) {
        if (role == active_role || !position_snapshot.player_resources[role].valid) {
            continue;
        }

        if (auto* player = get_player_for_role_safe(role)) {
            apply_player_resource_snapshot_values(player, position_snapshot.player_resources[role], false);
        }
    }
}

void tick_pending_player_resource_restore() {
    if (!restore_resources_snapshot || !CharSwitcher::is_switch_settled()) {
        return;
    }

    auto* player = get_local_player_safe();
    const uint32_t current_role = character_role_from_player_safe(player);
    if (current_role >= MACRO_CHARACTER_ROLE_COUNT || !pending_player_resource_restore[current_role]) {
        return;
    }

    if (!player || !position_snapshot.player_resources[current_role].valid) {
        return;
    }

    apply_player_resource_snapshot_values(player, position_snapshot.player_resources[current_role], false);
    pending_player_resource_restore[current_role] = false;
}

bool capture_position_snapshot_unsafe() {
    if (!macro_runtime_ready()) {
        set_playback_status("Battle Snapshot capture failed: gameplay is unavailable.");
        return false;
    }

    auto* player = get_local_player_safe();
    if (!player) {
        set_playback_status("Battle Snapshot capture failed: player is unavailable.");
        return false;
    }

    auto* mediator = get_s_mediator_safe();
    if (!mediator) {
        set_playback_status("Battle Snapshot capture failed: mediator is unavailable.");
        return false;
    }

    const auto current_enemies = collect_enemy_chain();

    clear_pending_player_resource_restore();
    position_snapshot.valid = true;
    position_snapshot.player_ptr = reinterpret_cast<uintptr_t>(player);
    position_snapshot.camera_ptr = 0;
    position_snapshot.player_camera_ptr = 0;
    position_snapshot.mission_id = mediator->missionID;
    position_snapshot.room_id = mediator->roomID;
    position_snapshot.mediator_enemy_count0 = mediator->enemyCount[0];
    position_snapshot.mediator_enemy_count1 = mediator->enemyCount[1];
    position_snapshot.mediator_enemy_count2 = mediator->enemyCount[2];
    position_snapshot.player_character_role = character_role_from_player_safe(player);
    position_snapshot.enemy_chain_count = (uint32_t)current_enemies.size();
    position_snapshot.active_enemy_count = 0;
    position_snapshot.locked_enemy_index = -1;
    position_snapshot.player_locked_on = false;
    position_snapshot.enemies.clear();
    position_snapshot.enemies.reserve(current_enemies.size());

    for (uint32_t index = 0; index < current_enemies.size(); ++index) {
        uEnemy_Old* enemy = current_enemies[index];

        BattleEnemySnapshot enemy_snapshot{};
        if (!capture_enemy_snapshot(enemy, enemy_snapshot)) {
            position_snapshot.valid = false;
            set_playback_status("Battle Snapshot capture failed: enemy chain changed while capturing.");
            return false;
        }
        if (enemy_snapshot.is_active) {
            ++position_snapshot.active_enemy_count;
        }
        position_snapshot.enemies.push_back(enemy_snapshot);
    }

    position_snapshot.player_position = player->mPos;
    position_snapshot.player_velocity = player->m_d_velocity;
    position_snapshot.player_rotation2 = player->rotation2;
    position_snapshot.player_rotation3 = player->rotation3;
    position_snapshot.player_facing_direction = player->facingDirection;
    position_snapshot.player_ground_inertia_x = player->groundInertiaX;
    position_snapshot.player_inertia_y = player->inertiaY;
    position_snapshot.player_ground_inertia_z = player->groundInertiaZ;
    capture_player_resource_snapshots(player);

    position_snapshot.camera_valid = false;
    position_snapshot.player_camera_valid = false;
    if (auto* camera = get_local_camera_safe()) {
        position_snapshot.camera_valid = true;
        position_snapshot.camera_ptr = reinterpret_cast<uintptr_t>(camera);
        position_snapshot.camera_near_clip = camera->mNearPlane;
        position_snapshot.camera_fov = camera->mFov;
        position_snapshot.camera_position = camera->mCameraPos;
        position_snapshot.camera_up = camera->mCameraUp;
        position_snapshot.camera_lookat = camera->mTargetPos;

        if (auto* player_camera = camera->mpCamPlayer) {
            position_snapshot.player_camera_valid = true;
            position_snapshot.player_camera_ptr = reinterpret_cast<uintptr_t>(player_camera);
            position_snapshot.player_camera_position = player_camera->mCameraPos;
            position_snapshot.player_camera_lookat = player_camera->mTargetPos;
            position_snapshot.player_camera_near_clip = player_camera->mNearPlane;
            position_snapshot.player_camera_fov = player_camera->mFov;
        }
    }

    set_playback_status("Battle Snapshot captured.");
    return true;
}

bool capture_position_snapshot() {
    __try {
        return capture_position_snapshot_unsafe();
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        position_snapshot.valid = false;
        strncpy_s(Macro::playback_status, "Battle Snapshot capture failed: gameplay objects changed while capturing.", _TRUNCATE);
        return false;
    }
}

bool apply_position_snapshot_unsafe(bool update_status, bool include_resources) {
    if (!position_snapshot.valid) {
        if (update_status) {
            set_playback_status("Battle Snapshot load failed: no state captured.");
        }
        return false;
    }

    if (!macro_runtime_ready()) {
        if (update_status) {
            set_playback_status("Battle Snapshot load failed: gameplay is unavailable.");
        }
        return false;
    }

    auto* player = get_local_player_safe();
    if (!player) {
        if (update_status) {
            set_playback_status("Battle Snapshot load failed: player is unavailable.");
        }
        return false;
    }

    if (reinterpret_cast<uintptr_t>(player) != position_snapshot.player_ptr) {
        if (update_status) {
            set_playback_status("Battle Snapshot load blocked: the player object changed after capture.");
        }
        return false;
    }

    auto* mediator = get_s_mediator_safe();
    if (!mediator) {
        if (update_status) {
            set_playback_status("Battle Snapshot load failed: mediator is unavailable.");
        }
        return false;
    }

    const uint32_t current_character_role = character_role_from_player_safe(player);
    if (position_snapshot.player_character_role != MACRO_CHARACTER_INVALID &&
        current_character_role != position_snapshot.player_character_role) {
        if (update_status) {
            char buffer[160]{};
            std::snprintf(
                buffer,
                sizeof(buffer),
                "Battle Snapshot load failed: current character is %s, state expects %s.",
                character_role_label(current_character_role),
                character_role_label(position_snapshot.player_character_role));
            set_playback_status(buffer);
        }
        return false;
    }

    if (mediator->missionID != position_snapshot.mission_id || mediator->roomID != position_snapshot.room_id) {
        if (update_status) {
            char buffer[160]{};
            std::snprintf(
                buffer,
                sizeof(buffer),
                "Battle Snapshot load failed: mission/room is %u/%u, state expects %u/%u.",
                mediator->missionID,
                mediator->roomID,
                position_snapshot.mission_id,
                position_snapshot.room_id);
            set_playback_status(buffer);
        }
        return false;
    }

    if (mediator->enemyCount[0] != position_snapshot.mediator_enemy_count0 ||
        mediator->enemyCount[1] != position_snapshot.mediator_enemy_count1 ||
        mediator->enemyCount[2] != position_snapshot.mediator_enemy_count2) {
        if (update_status) {
            set_playback_status("Battle Snapshot load blocked: the encounter enemy counts changed after capture.");
        }
        return false;
    }

    const auto current_enemies = collect_enemy_chain();
    if (current_enemies.size() != position_snapshot.enemies.size()) {
        if (update_status) {
            char buffer[160]{};
            std::snprintf(
                buffer,
                sizeof(buffer),
                "Battle Snapshot load failed: enemy chain has %u entries, state expects %u.",
                (uint32_t)current_enemies.size(),
                (uint32_t)position_snapshot.enemies.size());
            set_playback_status(buffer);
        }
        return false;
    }

    for (uint32_t index = 0; index < current_enemies.size(); ++index) {
        uEnemy_Old* current_enemy = current_enemies[index];
        const auto& enemy_snapshot = position_snapshot.enemies[index];
        if (reinterpret_cast<uintptr_t>(current_enemy) != enemy_snapshot.ptr || (int)current_enemy->ID != enemy_snapshot.id) {
            if (update_status) {
                char buffer[192]{};
                std::snprintf(
                    buffer,
                    sizeof(buffer),
                    "Battle Snapshot load failed: enemy %u mismatch. Current %p id %d, state %p id %d.",
                    index,
                    (void*)current_enemy,
                    current_enemy ? (int)current_enemy->ID : -1,
                    (void*)enemy_snapshot.ptr,
                    enemy_snapshot.id);
                set_playback_status(buffer);
            }
            return false;
        }
        if (current_enemy->isActive != enemy_snapshot.is_active) {
            if (update_status) {
                char buffer[160]{};
                std::snprintf(buffer, sizeof(buffer), "Battle Snapshot load blocked: enemy %u changed lifecycle state.", index);
                set_playback_status(buffer);
            }
            return false;
        }
        if (restore_resources_snapshot && enemy_snapshot.damage_valid) {
            auto* damage = get_enemy_damage_block(current_enemy);
            if (!damage || damage->isDead != enemy_snapshot.is_dead) {
                if (update_status) {
                    char buffer[176]{};
                    std::snprintf(buffer, sizeof(buffer), "Battle Snapshot load blocked: enemy %u death state changed after capture.", index);
                    set_playback_status(buffer);
                }
                return false;
            }
        }
    }

    if (position_snapshot.camera_valid) {
        auto* camera = get_local_camera_safe();
        if (!camera || reinterpret_cast<uintptr_t>(camera) != position_snapshot.camera_ptr) {
            if (update_status) {
                set_playback_status("Battle Snapshot load blocked: the camera object changed after capture.");
            }
            return false;
        }
        if (position_snapshot.player_camera_valid &&
            (!camera->mpCamPlayer || reinterpret_cast<uintptr_t>(camera->mpCamPlayer) != position_snapshot.player_camera_ptr)) {
            if (update_status) {
                set_playback_status("Battle Snapshot load blocked: the player camera changed after capture.");
            }
            return false;
        }
    }

    if (update_status) {
        clear_player_input_snapshot(player);
    }

    player->mPos = position_snapshot.player_position;
    player->m_d_velocity = position_snapshot.player_velocity;
    player->rotation2 = position_snapshot.player_rotation2;
    player->rotation3 = position_snapshot.player_rotation3;
    player->facingDirection = position_snapshot.player_facing_direction;
    player->groundInertiaX = position_snapshot.player_ground_inertia_x;
    player->inertiaY = position_snapshot.player_inertia_y;
    player->groundInertiaZ = position_snapshot.player_ground_inertia_z;
    for (uint32_t index = 0; index < current_enemies.size(); ++index) {
        apply_enemy_stable_snapshot(current_enemies[index], position_snapshot.enemies[index]);
    }

    if (include_resources) {
        apply_player_resource_snapshot(player);
        if (restore_resources_snapshot) {
            for (uint32_t index = 0; index < current_enemies.size(); ++index) {
                apply_enemy_combat_snapshot(current_enemies[index], position_snapshot.enemies[index]);
            }
        }
        apply_inactive_player_resource_snapshots(current_character_role);
        queue_pending_inactive_player_resource_restore(current_character_role);
    }

    if (position_snapshot.camera_valid) {
        if (auto* camera = get_local_camera_safe()) {
            camera->mNearPlane = position_snapshot.camera_near_clip;
            camera->mFov = position_snapshot.camera_fov;
            camera->mCameraPos = position_snapshot.camera_position;
            camera->mCameraUp = position_snapshot.camera_up;
            camera->mTargetPos = position_snapshot.camera_lookat;

            if (position_snapshot.player_camera_valid) {
                if (auto* player_camera = camera->mpCamPlayer) {
                    player_camera->mCameraPos = position_snapshot.player_camera_position;
                    player_camera->mTargetPos = position_snapshot.player_camera_lookat;
                    player_camera->mNearPlane = position_snapshot.player_camera_near_clip;
                    player_camera->mFov = position_snapshot.player_camera_fov;
                }
            }
        }
    }

    if (update_status) {
        if (restore_resources_snapshot) {
            set_playback_status("Snapshot loaded with resources.");
        }
        else {
            set_playback_status("Battle Snapshot loaded.");
        }
    }
    return true;
}

bool apply_position_snapshot(bool update_status, bool include_resources) {
    __try {
        return apply_position_snapshot_unsafe(update_status, include_resources);
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        if (update_status) {
            strncpy_s(Macro::playback_status, "Battle Snapshot load failed: gameplay objects changed while loading.", _TRUNCATE);
        }
        return false;
    }
}

bool load_position_snapshot() {
    if (!apply_position_snapshot(true, true)) {
        return false;
    }
    return true;
}

bool read_current_bp_floor_safe(uint32_t& floor) {
    floor = 0;
    auto* area = get_s_area_safe();
    auto* mediator = get_s_mediator_safe();
    if (!area || !area->aGamePtr || !mediator || mediator->missionID != 50) {
        return false;
    }
    const int current_floor = area->aGamePtr->bp_floor;
    if (current_floor < 1 || current_floor > 101) {
        return false;
    }
    const auto* expected_stage = AreaJump::bp_stage(current_floor);
    if (!expected_stage) {
        return false;
    }
    if (mediator->roomID != (uint32_t)expected_stage->id || area->aGamePtr->room_id != expected_stage->id) {
        return false;
    }
    floor = (uint32_t)current_floor;
    return true;
}

std::string macro_setup_label() {
    if (!macro_setup.valid) {
        return "Macro Setup: <none>";
    }

    char buffer[320]{};
    if (macro_setup.bp_floor_valid) {
        std::snprintf(
            buffer,
            sizeof(buffer),
            "Macro Setup: %s, BP floor %u, player %s, camera %s, enemies %u",
            character_role_label(macro_setup.character_role),
            macro_setup.bp_floor,
            macro_setup.player_position_valid ? "yes" : "no",
            macro_setup.camera_valid ? "yes" : "no",
            (uint32_t)macro_setup.enemies.size());
    }
    else if (macro_setup.room_valid) {
        std::snprintf(
            buffer,
            sizeof(buffer),
            "Macro Setup: %s, room %u, player %s, camera %s, enemies %u",
            character_role_label(macro_setup.character_role),
            macro_setup.room_id,
            macro_setup.player_position_valid ? "yes" : "no",
            macro_setup.camera_valid ? "yes" : "no",
            (uint32_t)macro_setup.enemies.size());
    }
    else {
        std::snprintf(
            buffer,
            sizeof(buffer),
            "Macro Setup: %s, player %s, camera %s, enemies %u",
            character_role_label(macro_setup.character_role),
            macro_setup.player_position_valid ? "yes" : "no",
            macro_setup.camera_valid ? "yes" : "no",
            (uint32_t)macro_setup.enemies.size());
    }
    return buffer;
}

std::string macro_setup_load_label() {
    switch (macro_setup_load.phase) {
    case MacroSetupLoadPhase::WAIT_CHARACTER:
        return std::string("Setup: waiting for ") + character_role_label(macro_setup.character_role);
    case MacroSetupLoadPhase::WAIT_ROOM:
        return "Setup: loading room";
    case MacroSetupLoadPhase::SETTLE_ROOM:
        return "Setup: waiting for room enemies";
    case MacroSetupLoadPhase::PREPARE_ENEMIES:
        return "Setup: checking enemies";
    case MacroSetupLoadPhase::WAIT_ENEMY_SPAWN:
        return std::string("Setup: spawning ") + enemy_id_setup_label(macro_setup_load.waiting_enemy_id);
    case MacroSetupLoadPhase::SETTLE_ENEMY:
        return std::string("Setup: waiting for ") + enemy_id_setup_label(macro_setup_load.waiting_enemy_id);
    default:
        return {};
    }
}

bool validate_macro_setup_room(sMediator* mediator, bool update_status) {
    if (!mediator) {
        if (update_status) {
            set_playback_status("Macro Setup failed: mediator is unavailable.");
        }
        return false;
    }

    if (macro_setup.room_valid && mediator->roomID != macro_setup.room_id) {
        if (update_status) {
            char buffer[160]{};
            std::snprintf(
                buffer,
                sizeof(buffer),
                "Macro Setup failed: room is %u, setup expects %u.",
                mediator->roomID,
                macro_setup.room_id);
            set_playback_status(buffer);
        }
        return false;
    }

    if (macro_setup.bp_floor_valid) {
        uint32_t current_floor = 0;
        if (!read_current_bp_floor_safe(current_floor)) {
            if (update_status) {
                set_playback_status("Macro Setup failed: current BP floor is unavailable.");
            }
            return false;
        }
        if (current_floor != macro_setup.bp_floor) {
            if (update_status) {
                char buffer[160]{};
                std::snprintf(
                    buffer,
                    sizeof(buffer),
                    "Macro Setup failed: BP floor is %u, setup expects %u.",
                    current_floor,
                    macro_setup.bp_floor);
                set_playback_status(buffer);
            }
            return false;
        }
    }

    return true;
}

struct SetupEnemyMatch {
    uEnemy_Old* enemy{};
    uDamage_Old* damage{};
    float hp{};
};

// Keep one slot per Setup line, including gaps while preparing spawns. Never retain these pointers across ticks.
bool match_macro_setup_enemies(std::vector<SetupEnemyMatch>& matched_enemies, bool update_status, bool allow_missing = false) {
    matched_enemies.clear();
    if (macro_setup.enemies.empty()) {
        return true;
    }

    const auto current_enemies = collect_enemy_chain();
    std::vector<bool> used(current_enemies.size(), false);

    for (const auto& setup_enemy : macro_setup.enemies) {
        uEnemy_Old* match = nullptr;
        for (size_t index = 0; index < current_enemies.size(); ++index) {
            if (used[index]) {
                continue;
            }

            auto* enemy = current_enemies[index];
            if (!is_live_macro_setup_enemy(enemy) || (int)enemy->ID != setup_enemy.enemy_id) {
                continue;
            }

            used[index] = true;
            match = enemy;
            break;
        }

        if (!match && !allow_missing) {
            if (update_status) {
                char buffer[192]{};
                std::snprintf(
                    buffer,
                    sizeof(buffer),
                    "Macro Setup failed: missing live enemy %u of type %s.",
                    setup_enemy.label_index,
                    enemy_id_setup_label(setup_enemy.enemy_id));
                set_playback_status(buffer);
            }
            matched_enemies.clear();
            return false;
        }

        SetupEnemyMatch entry{match};
        if (match && setup_enemy.hp.set) {
            entry.damage = writable_enemy_health(match);
            if (!entry.damage || !macro_hook::resolve_amount(setup_enemy.hp, entry.damage->HPMax, entry.hp) || entry.hp <= 0.0f) {
                if (update_status) {
                    set_playback_status("Macro Setup failed: unsupported or invalid HP for enemy " +
                        std::to_string(setup_enemy.label_index) + ".");
                }
                return false;
            }
        }
        matched_enemies.push_back(entry);
    }

    return true;
}

// Setup runs at Present. Create/remove the weapon effect only on the game thread, using the current live actor.
void on_exceed_frame_end(void*) {
    if (!pending_exceed_refresh.load(std::memory_order_relaxed).player) return;
    const auto request = pending_exceed_refresh.exchange({});
    if (!request.player || !macro_runtime_ready() || !single_player_actions_allowed()) return;
    auto* player = get_local_player_safe();
    if (player == request.player) macro_hook::refresh_exceed_effect(player, request.stock);
}

bool apply_macro_setup_unsafe(bool update_status) {
    if (!macro_setup.valid) {
        if (update_status) {
            set_playback_status("Macro Setup failed: no setup block loaded.");
        }
        return false;
    }

    if (!macro_runtime_ready()) {
        if (update_status) {
            set_playback_status("Macro Setup failed: gameplay is unavailable.");
        }
        return false;
    }

    auto* player = get_local_player_safe();
    if (!player) {
        if (update_status) {
            set_playback_status("Macro Setup failed: player is unavailable.");
        }
        return false;
    }

    const uint32_t current_role = character_role_from_player_safe(player);
    if (macro_setup.character_role != MACRO_CHARACTER_INVALID && current_role != macro_setup.character_role) {
        if (update_status) {
            char buffer[192]{};
            std::snprintf(
                buffer,
                sizeof(buffer),
                "Macro Setup failed: current character is %s, setup expects %s.",
                character_role_label(current_role),
                character_role_label(macro_setup.character_role));
            set_playback_status(buffer);
        }
        return false;
    }

    auto* mediator = get_s_mediator_safe();
    if (!validate_macro_setup_room(mediator, update_status)) {
        return false;
    }

    std::vector<SetupEnemyMatch> matched_enemies{};
    if (!match_macro_setup_enemies(matched_enemies, update_status)) {
        return false;
    }

    // Validate all requested values before touching the first position or gauge.
    auto* camera = macro_setup.camera_valid ? get_local_camera_safe() : nullptr;
    if (macro_setup.camera_valid && !camera) {
        if (update_status) set_playback_status("Macro Setup failed: camera is unavailable.");
        return false;
    }
    if (setup_has_resources() && !single_player_actions_allowed()) {
        if (update_status) set_playback_status("Setup resources require offline single-player gameplay.");
        return false;
    }
    if (const char* reason = macro_hook::validate_resources(macro_setup.resources, current_role, player)) {
        if (update_status) set_playback_status(std::string("Macro Setup failed: ") + reason);
        return false;
    }
    macro_hook::apply_resources(macro_setup.resources, player);
    if (const auto stock = macro_setup.resources.exceed) {
        static const bool ready = frame_hooks::install() &&
            frame_hooks::add(frame_hooks::FRAME_END, on_exceed_frame_end, nullptr, "Macro Exceed") > 0;
        if (ready) pending_exceed_refresh.store({player, *stock});
    }

    if (update_status) {
        clear_player_input_snapshot(player);
    }

    if (macro_setup.player_position_valid) {
        player->mPos = macro_setup.player_position;
        player->m_d_velocity = {};
        player->groundInertiaX = 0.0f;
        player->inertiaY = 0.0f;
        player->groundInertiaZ = 0.0f;
    }

    if (macro_setup.player_facing_valid) {
        player->facingDirection = macro_setup.player_facing_radians;
        player->rotation2 = macro_setup.player_facing_radians;
        player->rotation3 = macro_setup.player_facing_radians;
    }

    for (size_t index = 0; index < matched_enemies.size() && index < macro_setup.enemies.size(); ++index) {
        const auto& match = matched_enemies[index];
        auto* enemy = match.enemy;
        const auto& setup_enemy = macro_setup.enemies[index];
        if (!enemy) {
            continue;
        }

        if (match.damage) match.damage->HP = match.hp;
        if (setup_enemy.position_valid) {
            enemy->position = setup_enemy.position;
            enemy->velocity = {};
        }
        if (setup_enemy.facing_valid) {
            enemy->rotation.y = setup_enemy.facing_radians;
        }
    }

    if (camera) {
        camera->mCameraPos = macro_setup.camera_position;
        camera->mTargetPos = macro_setup.camera_target;
        if (macro_setup.camera_up_valid) {
            camera->mCameraUp = macro_setup.camera_up;
        }
        if (macro_setup.camera_fov_valid) {
            camera->mFov = macro_setup.camera_fov;
        }

        if (auto* player_camera = camera->mpCamPlayer) {
            player_camera->mCameraPos = macro_setup.camera_position;
            player_camera->mTargetPos = macro_setup.camera_target;
            if (macro_setup.camera_fov_valid) {
                player_camera->mFov = macro_setup.camera_fov;
            }
        }
    }

    if (update_status) {
        set_playback_status("Macro Setup loaded.");
    }
    return true;
}

bool apply_macro_setup(bool update_status) {
    __try {
        return apply_macro_setup_unsafe(update_status);
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        if (update_status) {
            strncpy_s(Macro::playback_status, "Macro Setup failed: gameplay objects changed while loading.", _TRUNCATE);
        }
        return false;
    }
}

std::string export_current_macro_setup() {
    if (!macro_runtime_ready()) {
        return {};
    }

    auto* player = get_local_player_safe();
    auto* mediator = get_s_mediator_safe();
    if (!player || !mediator) {
        return {};
    }

    std::ostringstream stream{};
    stream << std::setprecision(9);
    stream << "[Setup]\n";
    stream << "Character " << character_role_label(character_role_from_player_safe(player)) << "\n";

    uint32_t bp_floor = 0;
    if (read_current_bp_floor_safe(bp_floor)) {
        stream << "Room BP " << bp_floor << "\n";
    }
    else {
        stream << "Room ID " << mediator->roomID << "\n";
    }

    stream << "Player "
           << player->mPos.x << " " << player->mPos.y << " " << player->mPos.z
           << " Face " << setup_radians_to_degrees(player->facingDirection) << "\n";

    if (copy_setup_resources) {
        macro_hook::export_resources(stream, player, character_role_from_player_safe(player));
    }
    if (auto* camera = get_local_camera_safe()) {
        stream << "Camera Pos "
               << camera->mCameraPos.x << " " << camera->mCameraPos.y << " " << camera->mCameraPos.z
               << " Target "
               << camera->mTargetPos.x << " " << camera->mTargetPos.y << " " << camera->mTargetPos.z
               << " Up "
               << camera->mCameraUp.x << " " << camera->mCameraUp.y << " " << camera->mCameraUp.z
               << " Fov " << camera->mFov << "\n";
    }

    uint32_t setup_enemy_index = 1;
    for (auto* enemy : collect_enemy_chain()) {
        if (!is_live_macro_setup_enemy(enemy)) {
            continue;
        }

        const auto label = enemy_id_setup_label((int)enemy->ID);
        stream << "Enemy " << setup_enemy_index++ << " "
               << (std::strcmp(label, "Enemy") == 0 ? std::to_string((int)enemy->ID) : label)
               << " Pos " << enemy->position.x << " " << enemy->position.y << " " << enemy->position.z
            << " Face " << setup_radians_to_degrees(enemy->rotation.y);
        if (copy_setup_resources) {
            if (auto* damage = writable_enemy_health(enemy)) {
                macro_hook::export_enemy_hp(stream, damage->HP, damage->HPMax);
            }
        }
        stream << "\n";
    }

    stream << "[/Setup]\n";
    return stream.str();
}

bool set_screen_pause(bool paused) {
    if (frame_hooks::ticks_driven()) {   // netplay: pausing one machine splits the session
        return false;
    }
    auto* work_rate = get_work_rate_safe();
    if (!work_rate) {
        ++Macro::screen_pause_fail_count;
        return false;
    }

    if (paused) {
        if (!Macro::screen_pause_active) {
            Macro::screen_pause_restore_speed = work_rate->global_speed;
            Macro::screen_pause_restore_valid = true;
            screen_pause_restore_hotkey_paused = WorkRate::hotkey_paused;
        }
        work_rate->global_speed = 0.0f;
        WorkRate::hotkey_paused = true;
        Macro::screen_pause_active = true;
        ++Macro::screen_pause_request_count;
        return true;
    }

    if (!Macro::screen_pause_active && !Macro::screen_pause_restore_valid) {
        return true;
    }

    if (Macro::screen_pause_restore_valid) {
        work_rate->global_speed = Macro::screen_pause_restore_speed;
    }
    else {
        work_rate->global_speed = 1.0f;
    }
    WorkRate::hotkey_paused = screen_pause_restore_hotkey_paused;
    Macro::screen_pause_active = false;
    Macro::screen_pause_restore_valid = false;
    screen_pause_restore_hotkey_paused = false;
    ++Macro::screen_pause_request_count;
    return true;
}

void apply_screen_pause_action(const MacroFrame& frame) {
    if (frame.screen_pause_toggle) {
        set_screen_pause(!Macro::screen_pause_active);
    }
    if (frame.screen_pause) {
        set_screen_pause(true);
    }
    if (frame.screen_resume) {
        set_screen_pause(false);
    }
}

void apply_character_switch_action(const MacroFrame& frame) {
    if (!frame.character_switch) {
        return;
    }

    if (CharSwitcher::request_macro_switch()) {
        set_playback_status("Character switch requested.");
    }
    else {
        set_playback_status("Character Switcher is not enabled or ready.");
    }
}

const uActor* locked_model_safe() {
    const auto* player = reinterpret_cast<const uPlayer*>(get_local_player_safe());
    if (!player) return nullptr;
    // A real lock need not use the lock-on stance. Its target node belongs to the game.
    __try {
        const auto& lock = player->mLockOn;
        const auto* target = static_cast<const cLockonTarget*>(lock.pTarget);
        return lock.isLockOn && target ? target->model() : nullptr;
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return nullptr;
    }
}

const char* restore_enemy_hp(bool target_only) {
    const void* target = target_only ? locked_model_safe() : nullptr;
    if (target_only && !target) return "No enemy is locked on.";
    bool restored = false;
    for (auto* enemy : collect_enemy_chain()) {
        if (target_only && enemy != target) continue;
        if (auto* damage = writable_enemy_health(enemy)) {
            if (damage->HP < damage->HPMax) damage->HP = damage->HPMax;
            restored = true;
        }
    }
    return restored ? nullptr : "No supported living enemy to heal.";
}

const char* run_hook_action(macro_hook::Command cmd) {
    using macro_hook::Kind;
    switch (cmd.kind) {
    case Kind::RestoreEnemyHp:
        return restore_enemy_hp(cmd.value == 1);
    case Kind::ResetBpTimer: {
        uint32_t floor{};
        auto* mediator = get_s_mediator_safe();
        if (!mediator || !read_current_bp_floor_safe(floor)) return "Not on a Bloody Palace floor.";
        mediator->bpTimer = 7200.0f;
        return nullptr;
    }
    case Kind::Quicksilver: {
        const auto* timer = Quicksilver::get_timer();
        if (!timer) return "Quicksilver is unavailable.";
        if (timer->m_active) return "A time effect is already active.";
        Quicksilver::start_quicksilver(15.0f);
        return timer->m_active ? nullptr : "Quicksilver failed to start.";
    }
    case Kind::TauntSelect: {
        const auto role = current_player_character_role();
        if (role == MACRO_CHARACTER_INVALID) return "No active character.";
        const bool nero = role == MACRO_CHARACTER_NERO;
        if (cmd.value != 0 && (cmd.value < 0xA0) != nero) return "Taunt does not match the current character.";
        TauntSelect::select_taunt(nero, static_cast<int>(cmd.value));
        return nullptr;
    }
    case Kind::CameraFreeze:
    case Kind::CameraAutocorrect:
    case Kind::LastEnemyZoom:
    case Kind::CameraDistance:
    case Kind::CameraHeight:
    case Kind::CameraAngle:
    case Kind::CameraFov:
        return macro_hook::apply_camera(cmd);
    case Kind::ExceedLock:
        if (cmd.value >= 0 && current_player_character_role() != MACRO_CHARACTER_NERO)
            return "Exceed Lock requires Nero.";
        [[fallthrough]];
    case Kind::HideHud:
    case Kind::FreezeEnemies:
    case Kind::InfiniteDt:
    case Kind::InfiniteHpPlayer:
    case Kind::InfiniteHpEnemy:
    case Kind::DamageMultiplier:
        return macro_hook::apply_training(cmd);
    default:
        return "Invalid Hook command.";
    }
}

void queue_hook_action(MacroFrame& frame, uint32_t& buttons, uint32_t player_index) {
    hook_playback.pending = frame.hook_command;
    if (frame.hook_command.kind != macro_hook::Kind::CameraReset) return;

    // The direction must be armed on the same input tick as the mapped press.
    const auto reset = action_button_for_role(MACRO_ACTION_RESET_CAMERA, playback_action_resolution_role());
    auto* pad = get_global_pad_safe();
    if (!reset || !pad || !single_player_actions_allowed()) {
        hook_playback.error = "Camera reset is unavailable.";
        return;
    }
    const auto routed = last_global_routed_buttons[player_index];
    const auto manual = pad->mPad[0].field10_0x15c.On | (pad->mPadInfo[0].mBtn.on & ~routed);
    if ((buttons | manual) & reset) {
        hook_playback.error = "Release the camera reset button first.";
        return;
    }
    if ((routed | Macro::last_buttons[player_index]) & reset) {
        // Emit one release tick between consecutive resets and retry this line.
        --Macro::playback_frame_index;
        hook_playback.pending = {};
        return;
    }
    auto* camera = get_local_camera_safe();
    hook_playback.error = macro_hook::arm_camera_reset(static_cast<int>(frame.hook_command.value),
        camera && !is_game_paused_safe() ? camera->mpCamPlayer : nullptr, get_local_player_safe());
    if (!hook_playback.error) {
        frame.actions |= MACRO_ACTION_BIT(MACRO_ACTION_RESET_CAMERA);
        buttons |= reset;
    }
}

const char* tick_hook_action() {
    using macro_hook::Kind;
    auto& run = hook_playback;
    if (run.error) return run.error;
    if (!single_player_actions_allowed()) return "Hook commands require offline single-player gameplay.";
    if (run.pending.kind == Kind::CameraReset) {
        if (macro_hook::camera_pending()) {
            if (++run.waited >= 3) return "Camera did not accept the reset.";
            return nullptr;
        }
    } else if (run.pending.kind == Kind::SwitchTo) {
        const auto target = static_cast<uint32_t>(run.pending.value);
        const bool at_target = current_player_character_role() == target;
        if (!at_target || (CharSwitcher::mod_enabled && !CharSwitcher::is_switch_settled())) {
            if (!CharSwitcher::mod_enabled) return "Character Switcher is disabled.";
            if (!at_target && !run.switch_requested) {
                if (!CharSwitcher::request_switch_to_role(target)) return "Character Switcher is not ready.";
                run.switch_requested = true;
            }
            if (++run.waited >= 120) return "Timed out waiting for character switch.";
            return nullptr;
        }
        Macro::playback_switch_character_mode = true;
    } else if (const char* error = run_hook_action(run.pending)) {
        return error;
    }
    run = {};
    return nullptr;
}

void apply_one_hit_kill_action(const MacroFrame& frame) {
    if (frame.one_hit_kill_toggle) {
        HealthSettings::one_hit_kill = !HealthSettings::one_hit_kill;
        set_playback_status(HealthSettings::one_hit_kill ? "One Hit Kill enabled." : "One Hit Kill disabled.");
    }
    else if (frame.one_hit_kill_set) {
        HealthSettings::one_hit_kill = frame.one_hit_kill_value;
        set_playback_status(HealthSettings::one_hit_kill ? "One Hit Kill enabled." : "One Hit Kill disabled.");
    }
}

bool is_player_grounded(uPlayer_old* player) {
    if (!player) {
        return false;
    }

    if (player->grounded == 2) {
        return false;
    }
    if (player->grounded == 1) {
        return true;
    }

    if (player->grounded2) {
        return true;
    }

    return player->collisionSettings && player->collisionSettings->mLand != 0;
}

bool compare_wait_float(float current, uint32_t compare, float target) {
    switch (compare) {
    case MACRO_WAIT_COMPARE_EQ:
        return std::fabs(current - target) <= 0.001f;
    case MACRO_WAIT_COMPARE_NE:
        return std::fabs(current - target) > 0.001f;
    case MACRO_WAIT_COMPARE_GT:
        return current > target;
    case MACRO_WAIT_COMPARE_GTE:
        return current >= target;
    case MACRO_WAIT_COMPARE_LT:
        return current < target;
    case MACRO_WAIT_COMPARE_LTE:
        return current <= target;
    default:
        return false;
    }
}

bool compare_wait_u32(uint32_t current, uint32_t compare, uint32_t target) {
    switch (compare) {
    case MACRO_WAIT_COMPARE_EQ:
        return current == target;
    case MACRO_WAIT_COMPARE_NE:
        return current != target;
    case MACRO_WAIT_COMPARE_GT:
        return current > target;
    case MACRO_WAIT_COMPARE_GTE:
        return current >= target;
    case MACRO_WAIT_COMPARE_LT:
        return current < target;
    case MACRO_WAIT_COMPARE_LTE:
        return current <= target;
    default:
        return false;
    }
}

bool has_valid_anim_frame_max(float value) {
    return std::isfinite(value) && value > 0.0f && value < 100000.0f;
}

bool wait_for_next_bool_edge(MacroFrame& frame, bool current_active) {
    if (!frame.wait_initial_valid) {
        frame.wait_initial_u32 = current_active ? 0u : 1u;
        frame.wait_initial_valid = true;
        return false;
    }
    if (!current_active) {
        frame.wait_initial_u32 = 1u;
        return false;
    }
    return frame.wait_initial_u32 != 0;
}

bool evaluate_wait_condition(MacroFrame& frame) {
    if (frame.wait_condition == MACRO_WAIT_NONE) {
        return true;
    }

    if (frame.wait_condition == MACRO_WAIT_ENEMY_STEP) {
        return enemy_step::local_player_can_step_on_enemy();
    }

    auto* player = get_local_player_safe();
    if (!player) {
        return false;
    }

    switch (frame.wait_condition) {
    case MACRO_WAIT_GROUNDED:
        return is_player_grounded(player);
    case MACRO_WAIT_AIRBORNE:
        return !is_player_grounded(player);
    case MACRO_WAIT_STYLE:
        return player->currentStyle == frame.wait_arg;
    case MACRO_WAIT_CAN_EXCEED:
        return wait_for_next_bool_edge(frame, player->canExceed == 1);
    case MACRO_WAIT_HITSTOP:
        return player->hitstop || player->hitstopTimer > 0.0f;
    case MACRO_WAIT_HIT_CONFIRMED:
        return evaluate_hit_confirmed_wait_condition(frame);
    case MACRO_WAIT_LOCKED_ON:
        return player->lockedOn;
    case MACRO_WAIT_ANIM_FRAME:
        return std::isfinite(player->animFrame) && compare_wait_float(player->animFrame, frame.wait_compare, frame.wait_value);
    case MACRO_WAIT_MOVEID2:
        return compare_wait_u32(player->moveID2, frame.wait_compare, frame.wait_value_u32);
    case MACRO_WAIT_MOVEID2_CHANGED:
        if (!frame.wait_initial_valid) {
            frame.wait_initial_u32 = player->moveID2;
            frame.wait_initial_valid = true;
            return false;
        }
        return player->moveID2 != frame.wait_initial_u32;
    case MACRO_WAIT_FRAME_REACHED_MAX:
        return std::isfinite(player->animFrame) && has_valid_anim_frame_max(player->animFrameMax) &&
            player->animFrame >= player->animFrameMax - 0.001f;
    default:
        return false;
    }
}

bool should_advance_wait_frame(MacroFrame& frame) {
    if (frame.wait_condition == MACRO_WAIT_NONE) {
        return true;
    }

    if (evaluate_wait_condition(frame)) {
        frame.wait_elapsed_ticks = 0;
        frame.wait_initial_valid = false;
        return true;
    }

    if (frame.wait_max_ticks != 0 && frame.wait_elapsed_ticks >= frame.wait_max_ticks) {
        frame.wait_elapsed_ticks = 0;
        frame.wait_initial_valid = false;
        set_playback_status("Conditional wait timed out; continuing playback.");
        return true;
    }

    ++frame.wait_elapsed_ticks;
    return false;
}

bool is_absolute_path(const std::string& path) {
    if (path.size() >= 3 && std::isalpha((unsigned char)path[0]) && path[1] == ':' && (path[2] == '\\' || path[2] == '/')) {
        return true;
    }

    return path.rfind("\\\\", 0) == 0 || path.rfind("//", 0) == 0;
}

std::string get_game_directory() {
    char exe_path[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, exe_path, sizeof(exe_path)) == 0) {
        return {};
    }

    std::string directory = exe_path;
    const auto slash = directory.find_last_of("\\/");
    if (slash == std::string::npos) {
        return {};
    }

    return directory.substr(0, slash);
}

std::string resolve_playback_path_text(const char* raw_path) {
    std::string path = trim_copy(raw_path ? raw_path : "");
    if (path.empty() || is_absolute_path(path)) {
        return path;
    }

    const auto game_directory = get_game_directory();
    if (game_directory.empty()) {
        return path;
    }

    return game_directory + "\\" + path;
}

bool is_mouse_vkey(uint32_t vkey) {
    return vkey == VK_LBUTTON || vkey == VK_RBUTTON || vkey == VK_MBUTTON || vkey == VK_XBUTTON1 || vkey == VK_XBUTTON2;
}

bool is_modifier_only_vkey(uint32_t vkey) {
    return vkey == VK_SHIFT || vkey == VK_CONTROL || vkey == VK_MENU ||
        vkey == VK_LSHIFT || vkey == VK_RSHIFT ||
        vkey == VK_LCONTROL || vkey == VK_RCONTROL ||
        vkey == VK_LMENU || vkey == VK_RMENU;
}

bool is_scannable_vkey(uint32_t vkey) {
    return vkey > 0 && vkey < 256 && !is_mouse_vkey(vkey) && !is_modifier_only_vkey(vkey);
}

bool is_down_vkey(uint32_t vkey) {
    return utility::Input::key_down((int)vkey);   // this frame's keyboard (one read a frame, utility::Input::update)
}

bool is_modifier_bind_down(uint32_t vkey) {
    switch (vkey) {
    case VK_SHIFT:
        return is_down_vkey(VK_SHIFT) || is_down_vkey(VK_LSHIFT) || is_down_vkey(VK_RSHIFT);
    case VK_CONTROL:
        return is_down_vkey(VK_CONTROL) || is_down_vkey(VK_LCONTROL) || is_down_vkey(VK_RCONTROL);
    case VK_MENU:
        return is_down_vkey(VK_MENU) || is_down_vkey(VK_LMENU) || is_down_vkey(VK_RMENU);
    default:
        return is_down_vkey(vkey);
    }
}

bool any_hotkey_modifier_down() {
    return is_modifier_bind_down(VK_CONTROL) || is_modifier_bind_down(VK_SHIFT) || is_modifier_bind_down(VK_MENU);
}

std::vector<uint32_t> collect_hotkey_binds(uint32_t trigger_vkey) {
    std::vector<uint32_t> binds{};

    if (is_down_vkey(VK_CONTROL)) {
        binds.push_back(VK_CONTROL);
    }
    if (is_down_vkey(VK_SHIFT)) {
        binds.push_back(VK_SHIFT);
    }
    if (is_down_vkey(VK_MENU)) {
        binds.push_back(VK_MENU);
    }

    binds.push_back(trigger_vkey);
    return binds;
}

std::string vkey_label(uint32_t vkey) {
    if (vkey >= '0' && vkey <= '9') {
        return std::string(1, (char)vkey);
    }

    if (vkey >= 'A' && vkey <= 'Z') {
        return std::string(1, (char)vkey);
    }

    if (vkey >= VK_F1 && vkey <= VK_F24) {
        return "F" + std::to_string((vkey - VK_F1) + 1);
    }

    switch (vkey) {
    case VK_INSERT:
        return "Insert";
    case VK_DELETE:
        return "Delete";
    case VK_HOME:
        return "Home";
    case VK_END:
        return "End";
    case VK_PRIOR:
        return "PageUp";
    case VK_NEXT:
        return "PageDown";
    case VK_SPACE:
        return "Space";
    case VK_TAB:
        return "Tab";
    case VK_RETURN:
        return "Enter";
    case VK_BACK:
        return "Backspace";
    case VK_ESCAPE:
        return "Escape";
    case VK_SHIFT:
        return "Shift";
    case VK_CONTROL:
        return "Ctrl";
    case VK_MENU:
        return "Alt";
    case VK_LSHIFT:
        return "LShift";
    case VK_RSHIFT:
        return "RShift";
    case VK_LCONTROL:
        return "LCtrl";
    case VK_RCONTROL:
        return "RCtrl";
    case VK_LMENU:
        return "LAlt";
    case VK_RMENU:
        return "RAlt";
    case VK_PAUSE:
        return "Pause";
    case VK_SCROLL:
        return "ScrollLock";
    case VK_VOLUME_MUTE:
        return "VolumeMute";
    case VK_VOLUME_DOWN:
        return "VolumeDown";
    case VK_VOLUME_UP:
        return "VolumeUp";
    case VK_MEDIA_PLAY_PAUSE:
        return "MediaPlayPause";
    default:
        char buffer[32]{};
        std::snprintf(buffer, sizeof(buffer), "VK 0x%02X", vkey);
        return buffer;
    }
}

std::string hotkey_binds_label(const std::vector<uint32_t>& binds) {
    if (binds.empty()) {
        return "Unbound";
    }

    std::ostringstream stream{};
    for (size_t i = 0; i < binds.size(); ++i) {
        if (i > 0) {
            stream << " + ";
        }
        stream << vkey_label(binds[i]);
    }
    return stream.str();
}

bool capture_pending_hotkey(uint32_t vkey) {
    if (capture_hotkey_target == 0) {
        return false;
    }

    if (!is_scannable_vkey(vkey)) {
        return false;
    }

    const auto binds = collect_hotkey_binds(vkey);
    if (macro_instance && capture_hotkey_target >= 1 && capture_hotkey_target <= macro_instance->m_hotkeys.size()) {
        auto& hotkey = macro_instance->m_hotkeys[capture_hotkey_target - 1];
        hotkey->m_binds = binds;
        hotkey->m_setting = false;

        if (capture_hotkey_target == 1) {
            Macro::restart_vkey = binds.back();
        }
        else if (capture_hotkey_target == 2) {
            Macro::stop_vkey = binds.back();
        }
        else if (capture_hotkey_target == 3) {
            Macro::capture_snapshot_vkey = binds.back();
        }
        else if (capture_hotkey_target == 4) {
            Macro::load_snapshot_vkey = binds.back();
        }
        else if (capture_hotkey_target == 5) {
            Macro::load_snapshot_play_vkey = binds.back();
        }

        update_config_hotkey_vkeys(macro_instance->m_hotkeys);

        const auto key_label = hotkey_binds_label(binds);
        char message[128]{};
        std::snprintf(message, sizeof(message), "Captured hotkey: %s.", key_label.c_str());
        set_playback_status(message);
        capture_hotkey_target = 0;
        return true;
    }

    set_playback_status("Hotkey capture failed: Macro UI instance is not ready.");
    capture_hotkey_target = 0;
    return true;
}

std::string clip_display_label(const MacroClip& clip, uint32_t clip_index) {
    std::ostringstream stream{};
    stream << (clip_index + 1) << ". ";
    if (!clip.name.empty()) {
        stream << clip.name;
    }
    else {
        stream << "Clip " << (clip_index + 1);
    }

    if (!clip.hotkey_binds.empty()) {
        stream << " [" << hotkey_binds_label(clip.hotkey_binds) << "]";
    }
    if (clip.gamepad_hotkey_button != 0) {
        stream << " [Back/Select + " << gamepad_hotkey_button_label(clip.gamepad_hotkey_button) << "]";
    }
    if (clip.character_role != MACRO_CHARACTER_INVALID) {
        stream << " [" << character_role_label(clip.character_role) << "]";
    }
    if (clip.switch_character_mode) {
        stream << " [Switch]";
    }

    return stream.str();
}

bool hotkey_binds_match_message(const std::vector<uint32_t>& binds, WPARAM key) {
    if (binds.empty() || binds.back() != (uint32_t)key) {
        return false;
    }

    if (binds.size() == 1 && any_hotkey_modifier_down()) {
        return false;
    }

    for (size_t i = 0; i + 1 < binds.size(); ++i) {
        const auto bind = binds[i];
        if (bind >= 256 || !is_modifier_bind_down(bind)) {
            return false;
        }
    }

    return true;
}

void update_config_hotkey_vkeys(const std::vector<std::unique_ptr<utility::Hotkey>>& hotkeys) {
    if (hotkeys.size() < 5) {
        return;
    }

    if (!hotkeys[0]->m_binds.empty()) {
        Macro::restart_vkey = hotkeys[0]->m_binds.back();
    }
    if (!hotkeys[1]->m_binds.empty()) {
        Macro::stop_vkey = hotkeys[1]->m_binds.back();
    }
    if (!hotkeys[2]->m_binds.empty()) {
        Macro::capture_snapshot_vkey = hotkeys[2]->m_binds.back();
    }
    if (!hotkeys[3]->m_binds.empty()) {
        Macro::load_snapshot_vkey = hotkeys[3]->m_binds.back();
    }
    if (!hotkeys[4]->m_binds.empty()) {
        Macro::load_snapshot_play_vkey = hotkeys[4]->m_binds.back();
    }
}

bool hotkey_message_matches(const utility::Hotkey& hotkey, WPARAM key) {
    if (hotkey.m_setting || hotkey.m_is_gamepad || hotkey.m_binds.empty()) {
        return false;
    }

    if (hotkey.m_binds.back() != (uint32_t)key) {
        return false;
    }

    if (hotkey.m_binds.size() == 1 && any_hotkey_modifier_down()) {
        return false;
    }

    for (size_t i = 0; i + 1 < hotkey.m_binds.size(); ++i) {
        const auto bind = hotkey.m_binds[i];
        if (bind >= 256 || !is_modifier_bind_down(bind)) {
            return false;
        }
    }

    return true;
}

bool hotkey_is_default_or_unbound(const utility::Hotkey& hotkey, uint32_t default_vkey) {
    if (hotkey.m_setting) {
        return false;
    }

    return hotkey.m_binds.empty() || (hotkey.m_binds.size() == 1 && hotkey.m_binds[0] == default_vkey);
}

}

void Macro::queue_playback_after_loaded(uint32_t clip_index, bool setup_source) {
    if (clip_index >= Macro::playback_clips.size()) {
        clear_snapshot_play_delay();
        update_input_active();
        set_playback_status(setup_source
            ? "Load Setup + Play failed: selected clip is unavailable."
            : "Load Snapshot + Play failed: selected clip is unavailable.");
        return;
    }

    const uint32_t delay_ticks = setup_source ? Macro::setup_play_delay_ticks : Macro::snapshot_play_delay_ticks;
    if (delay_ticks == 0) {
        restart_playback_clip(clip_index);
        DISPLAY_MESSAGE(!playback_enabled ? playback_status :
            (setup_source ? "Macro Setup loaded; Macro playback started" : "Snapshot loaded; Macro playback started"));
        return;
    }

    playback_delay_pending_clip_index = clip_index;
    playback_delay_pending_uses_setup = setup_source;
    playback_delay_pending_ticks = std::min(delay_ticks, MAX_SNAPSHOT_PLAY_DELAY_TICKS);
    update_input_active();

    const auto clip_label = clip_display_label(Macro::playback_clips[clip_index], clip_index);
    char message[256]{};
    std::snprintf(
        message,
        sizeof(message),
        setup_source
            ? "Macro Setup loaded; playback starts in %u ticks: %s."
            : "Snapshot loaded; playback starts in %u ticks: %s.",
        playback_delay_pending_ticks,
        clip_label.c_str());
    set_playback_status(message);
}

uint32_t Macro::load_position_snapshot_or_queue_character_switch(uint32_t play_after_load_clip_index) {
    clear_pending_player_resource_restore();

    if (position_snapshot.valid && macro_runtime_ready() && position_snapshot.player_character_role != MACRO_CHARACTER_INVALID) {
        auto* player = get_local_player_safe();
        const uint32_t current_character_role = character_role_from_player_safe(player);
        if (current_character_role != MACRO_CHARACTER_INVALID && current_character_role != position_snapshot.player_character_role) {
            if (CharSwitcher::request_switch_to_role(position_snapshot.player_character_role)) {
                snapshot_switch_pending_ticks = SNAPSHOT_CHARACTER_SWITCH_TIMEOUT_TICKS;
                snapshot_switch_pending_clip_index = play_after_load_clip_index;
                update_input_active();

                char buffer[192]{};
                std::snprintf(
                    buffer,
                    sizeof(buffer),
                    "Battle Snapshot queued: switching from %s to %s.",
                    character_role_label(current_character_role),
                    character_role_label(position_snapshot.player_character_role));
                set_playback_status(buffer);
                return SNAPSHOT_LOAD_QUEUED;
            }

            char buffer[192]{};
            std::snprintf(
                buffer,
                sizeof(buffer),
                "Battle Snapshot load blocked: current character is %s, state expects %s, and Character Switcher is not ready.",
                character_role_label(current_character_role),
                character_role_label(position_snapshot.player_character_role));
            set_playback_status(buffer);
            return SNAPSHOT_LOAD_FAILED;
        }

        if (current_character_role == position_snapshot.player_character_role &&
            CharSwitcher::mod_enabled && !CharSwitcher::is_switch_settled()) {
            snapshot_switch_pending_ticks = SNAPSHOT_CHARACTER_SWITCH_TIMEOUT_TICKS;
            snapshot_switch_pending_clip_index = play_after_load_clip_index;
            update_input_active();
            set_playback_status("Battle Snapshot queued: waiting for Character Switcher to settle.");
            return SNAPSHOT_LOAD_QUEUED;
        }
    }

    if (!load_position_snapshot()) {
        return SNAPSHOT_LOAD_FAILED;
    }
    return SNAPSHOT_LOAD_LOADED;
}

uint32_t Macro::begin_macro_setup_load(uint32_t play_after_load_clip_index) {
    if (!macro_setup.valid) {
        set_playback_status("Macro Setup failed: no setup block loaded.");
        return SNAPSHOT_LOAD_FAILED;
    }

    if (!macro_runtime_ready()) {
        set_playback_status("Macro Setup failed: gameplay is unavailable.");
        return SNAPSHOT_LOAD_FAILED;
    }

    if (setup_has_resources() && !single_player_actions_allowed()) {
        set_playback_status("Setup resources require offline single-player gameplay.");
        return SNAPSHOT_LOAD_FAILED;
    }
    const uint32_t role = macro_setup.character_role == MACRO_CHARACTER_INVALID ?
        current_player_character_role() : macro_setup.character_role;
    if (const char* reason = macro_hook::validate_resource_role(macro_setup.resources, role)) {
        set_playback_status(std::string("Macro Setup failed: ") + reason);
        return SNAPSHOT_LOAD_FAILED;
    }
    if (play_after_load_clip_index != INVALID_CLIP_INDEX && !check_playback_requirements(play_after_load_clip_index, role))
        return SNAPSHOT_LOAD_FAILED;

    clear_pending_player_resource_restore();
    clear_macro_setup_load_state();
    macro_setup_load.phase = MacroSetupLoadPhase::WAIT_CHARACTER;
    macro_setup_load.timeout_ticks = SETUP_CHARACTER_SWITCH_TIMEOUT_TICKS;
    macro_setup_load.play_after_load_clip_index = play_after_load_clip_index;

    if (macro_setup.character_role != MACRO_CHARACTER_INVALID) {
        auto* player = get_local_player_safe();
        const uint32_t current_role = character_role_from_player_safe(player);
        if (current_role != MACRO_CHARACTER_INVALID && current_role != macro_setup.character_role) {
            if (!CharSwitcher::request_switch_to_role(macro_setup.character_role)) {
                clear_macro_setup_load_state();
                char buffer[192]{};
                std::snprintf(
                    buffer,
                    sizeof(buffer),
                    "Macro Setup blocked: current character is %s, setup expects %s, and Character Switcher is not ready.",
                    character_role_label(current_role),
                    character_role_label(macro_setup.character_role));
                set_playback_status(buffer);
                return SNAPSHOT_LOAD_FAILED;
            }

            char buffer[192]{};
            std::snprintf(
                buffer,
                sizeof(buffer),
                "Macro Setup queued: switching from %s to %s.",
                character_role_label(current_role),
                character_role_label(macro_setup.character_role));
            set_playback_status(buffer);
        }
        else {
            set_playback_status("Macro Setup queued: preparing character and room.");
        }
    }
    else {
        set_playback_status("Macro Setup queued: preparing room.");
    }

    update_input_active();
    return SNAPSHOT_LOAD_QUEUED;
}

void Macro::tick_snapshot_character_switch() {
    if (snapshot_switch_pending_ticks == 0) {
        return;
    }

    if (!Macro::mod_enabled || !macro_cached_runtime_ready) {
        clear_snapshot_play_delay();
        return;
    }

    if (!position_snapshot.valid || position_snapshot.player_character_role == MACRO_CHARACTER_INVALID) {
        clear_snapshot_play_delay();
        set_playback_status("Battle Snapshot load failed: no valid character state captured.");
        update_input_active();
        return;
    }

    auto* player = get_local_player_safe();
    const uint32_t current_character_role = character_role_from_player_safe(player);
    if (current_character_role == position_snapshot.player_character_role && CharSwitcher::is_switch_settled()) {
        const uint32_t play_after_load_clip_index = snapshot_switch_pending_clip_index;
        snapshot_switch_pending_ticks = 0;
        snapshot_switch_pending_clip_index = INVALID_CLIP_INDEX;

        if (!load_position_snapshot()) {
            update_input_active();
            return;
        }

        if (play_after_load_clip_index != INVALID_CLIP_INDEX) {
            queue_playback_after_loaded(play_after_load_clip_index, false);
        }
        else {
            update_input_active();
            DISPLAY_MESSAGE("Battle Snapshot loaded");
        }
        return;
    }

    --snapshot_switch_pending_ticks;
    if (snapshot_switch_pending_ticks == 0) {
        CharSwitcher::clear_macro_switch_request();
        snapshot_switch_pending_clip_index = INVALID_CLIP_INDEX;
        update_input_active();

        char buffer[192]{};
        std::snprintf(
            buffer,
            sizeof(buffer),
            "Battle Snapshot load failed: timed out waiting for %s.",
            character_role_label(position_snapshot.player_character_role));
        set_playback_status(buffer);
    }
}

void Macro::tick_macro_setup_load() {
    if (!macro_setup_load_pending()) {
        return;
    }

    auto fail = [](const std::string& message) {
        clear_macro_setup_load_state();
        CharSwitcher::clear_macro_switch_request();
        set_playback_status(message);
        Macro::update_input_active();
    };

    if (!mod_enabled || !macro_setup.valid) {
        fail("Macro Setup failed: setup is no longer available.");
        return;
    }

    if (!macro_runtime_ready()) {
        return;
    }

    switch (macro_setup_load.phase) {
    case MacroSetupLoadPhase::WAIT_CHARACTER: {
        if (macro_setup.character_role == MACRO_CHARACTER_INVALID) {
            macro_setup_load.phase = MacroSetupLoadPhase::WAIT_ROOM;
            macro_setup_load.timeout_ticks = 0;
            return;
        }

        const uint32_t current_role = character_role_from_player_safe(get_local_player_safe());
        const bool switch_settled = !CharSwitcher::mod_enabled || CharSwitcher::is_switch_settled();
        if (current_role == macro_setup.character_role && switch_settled) {
            macro_setup_load.phase = MacroSetupLoadPhase::WAIT_ROOM;
            macro_setup_load.timeout_ticks = 0;
            CharSwitcher::clear_macro_switch_request();
            return;
        }

        if (macro_setup_load.timeout_ticks > 0) {
            --macro_setup_load.timeout_ticks;
        }
        if (macro_setup_load.timeout_ticks == 0) {
            fail(std::string("Macro Setup failed: timed out waiting for ") +
                character_role_label(macro_setup.character_role) + ".");
        }
        return;
    }

    case MacroSetupLoadPhase::WAIT_ROOM: {
        auto* mediator = get_s_mediator_safe();
        if (!mediator) {
            return;
        }

        bool room_matches = true;
        if (macro_setup.bp_floor_valid) {
            uint32_t current_floor = 0;
            room_matches = read_current_bp_floor_safe(current_floor) && current_floor == macro_setup.bp_floor;
        }
        else if (macro_setup.room_valid) {
            room_matches = mediator->roomID == macro_setup.room_id;
        }

        if (room_matches) {
            if (macro_setup_load.timeout_ticks > 0) {
                macro_setup_load.phase = MacroSetupLoadPhase::SETTLE_ROOM;
                macro_setup_load.settle_ticks = SETUP_ROOM_SETTLE_TICKS;
                set_playback_status("Macro Setup: room loaded; waiting for native enemies.");
            }
            else {
                macro_setup_load.phase = MacroSetupLoadPhase::PREPARE_ENEMIES;
            }
            return;
        }

        if (macro_setup_load.timeout_ticks == 0) {
            if (const char* reason = macro_hook::validate_resource_layout(macro_setup.resources, get_local_player_safe())) {
                fail(std::string("Macro Setup failed: ") + reason);
                return;
            }
            bool jump_started = false;
            if (macro_setup.bp_floor_valid) {
                if (mediator->missionID != 50) {
                    fail("Macro Setup failed: enter Bloody Palace before loading a BP setup.");
                    return;
                }
                macro_setup_load.timeout_ticks = SETUP_ROOM_LOAD_TIMEOUT_TICKS;
                jump_started = AreaJump::jump_to_bp_floor((int)macro_setup.bp_floor);
            }
            else if (macro_setup.room_valid) {
                macro_setup_load.timeout_ticks = SETUP_ROOM_LOAD_TIMEOUT_TICKS;
                jump_started = AreaJump::jump_to_room_id((int)macro_setup.room_id);
            }

            if (!jump_started) {
                fail("Macro Setup failed: the requested room could not be loaded.");
                return;
            }
            set_playback_status("Macro Setup: loading the requested room.");
            return;
        }

        --macro_setup_load.timeout_ticks;
        if (macro_setup_load.timeout_ticks == 0) {
            fail("Macro Setup failed: timed out while loading the requested room.");
        }
        return;
    }

    case MacroSetupLoadPhase::SETTLE_ROOM:
        if (macro_setup_load.settle_ticks > 0) {
            --macro_setup_load.settle_ticks;
        }
        if (macro_setup_load.settle_ticks == 0) {
            macro_setup_load.phase = MacroSetupLoadPhase::PREPARE_ENEMIES;
        }
        return;

    case MacroSetupLoadPhase::PREPARE_ENEMIES: {
        const auto index_to_play = macro_setup_load.play_after_load_clip_index;
        const auto role = current_player_character_role();
        if (index_to_play != INVALID_CLIP_INDEX && !check_playback_requirements(index_to_play, role)) {
            fail(playback_status);
            return;
        }
        if (setup_has_resources() && !single_player_actions_allowed()) {
            fail("Setup resources require offline single-player gameplay.");
            return;
        }
        if (const char* reason = macro_hook::validate_resources(macro_setup.resources, role, get_local_player_safe())) {
            fail(std::string("Macro Setup failed: ") + reason);
            return;
        }
        std::vector<SetupEnemyMatch> matches;
        if (!match_macro_setup_enemies(matches, true, true)) {
            fail(playback_status);
            return;
        }

        for (size_t index = 0; index < matches.size(); ++index) {
            if (matches[index].enemy) continue;
            const int missing_enemy_id = macro_setup.enemies[index].enemy_id;
            uint32_t required_count = 1;
            for (size_t earlier = 0; earlier < index; ++earlier) {
                if (macro_setup.enemies[earlier].enemy_id == missing_enemy_id) ++required_count;
            }
            SpawnableEnemyType spawn_type{};
            if (!macro_setup_enemy_spawn_type(missing_enemy_id, spawn_type)) {
                fail(std::string("Macro Setup failed: ") + enemy_id_setup_label(missing_enemy_id) +
                    " cannot be generated by the current Enemy Spawn feature.");
                return;
            }

            macro_setup_load.phase = MacroSetupLoadPhase::WAIT_ENEMY_SPAWN;
            macro_setup_load.timeout_ticks = SETUP_ENEMY_SPAWN_TIMEOUT_TICKS;
            macro_setup_load.waiting_enemy_id = missing_enemy_id;
            macro_setup_load.waiting_enemy_count = required_count;
            EnemySpawn::spawn_em00x(spawn_type);
            set_playback_status(std::string("Macro Setup: generating missing ") +
                enemy_id_setup_label(missing_enemy_id) + ".");
            return;
        }

        const uint32_t play_after_load_clip_index = macro_setup_load.play_after_load_clip_index;
        clear_macro_setup_load_state();
        if (!apply_macro_setup(true)) {
            update_input_active();
            return;
        }

        if (play_after_load_clip_index != INVALID_CLIP_INDEX) {
            queue_playback_after_loaded(play_after_load_clip_index, true);
        }
        else {
            update_input_active();
            DISPLAY_MESSAGE("Macro Setup loaded");
        }
        return;
    }

    case MacroSetupLoadPhase::WAIT_ENEMY_SPAWN:
        if (count_live_macro_setup_enemies(macro_setup_load.waiting_enemy_id) >= macro_setup_load.waiting_enemy_count) {
            macro_setup_load.phase = MacroSetupLoadPhase::SETTLE_ENEMY;
            macro_setup_load.settle_ticks = SETUP_ENEMY_SETTLE_TICKS;
            return;
        }
        if (macro_setup_load.timeout_ticks > 0) {
            --macro_setup_load.timeout_ticks;
        }
        if (macro_setup_load.timeout_ticks == 0) {
            fail(std::string("Macro Setup failed: timed out while generating ") +
                enemy_id_setup_label(macro_setup_load.waiting_enemy_id) + ".");
        }
        return;

    case MacroSetupLoadPhase::SETTLE_ENEMY:
        if (macro_setup_load.settle_ticks > 0) {
            --macro_setup_load.settle_ticks;
        }
        if (macro_setup_load.settle_ticks == 0) {
            macro_setup_load.phase = MacroSetupLoadPhase::PREPARE_ENEMIES;
        }
        return;

    default:
        clear_macro_setup_load_state();
        update_input_active();
        return;
    }
}

bool Macro::mod_enabled = false;
bool Macro::playback_enabled = false;
bool Macro::input_active = false;
uint32_t Macro::last_buttons[4] = {};
uint32_t Macro::playback_frame_index = 0;
uint32_t Macro::clear_input_frames = 0;
uint32_t Macro::restart_vkey = DEFAULT_RESTART_VKEY;
uint32_t Macro::stop_vkey = DEFAULT_STOP_VKEY;
uint32_t Macro::capture_snapshot_vkey = DEFAULT_CAPTURE_SNAPSHOT_VKEY;
uint32_t Macro::load_snapshot_vkey = DEFAULT_LOAD_SNAPSHOT_VKEY;
uint32_t Macro::load_snapshot_play_vkey = DEFAULT_LOAD_SNAPSHOT_PLAY_VKEY;
uint32_t Macro::snapshot_play_delay_ticks = DEFAULT_SNAPSHOT_PLAY_DELAY_TICKS;
uint32_t Macro::setup_play_delay_ticks = DEFAULT_SNAPSHOT_PLAY_DELAY_TICKS;
uint32_t Macro::action_button_map[MACRO_CHARACTER_ROLE_COUNT][MACRO_ACTION_COUNT] = {
    {
        PAD_BUTTON_Y,
        PAD_BUTTON_X,
        PAD_BUTTON_L2,
        PAD_BUTTON_A,
        PAD_BUTTON_B,
        0,
        PAD_BUTTON_L1,
        PAD_BUTTON_R1,
        0,
        0,
        PAD_BUTTON_SELECT,
        PAD_BUTTON_L3,
        PAD_BUTTON_R3,
    },
    {
        PAD_BUTTON_Y,
        PAD_BUTTON_X,
        0,
        PAD_BUTTON_A,
        0,
        PAD_BUTTON_B,
        PAD_BUTTON_L1,
        PAD_BUTTON_R1,
        PAD_BUTTON_L2,
        PAD_BUTTON_R2,
        PAD_BUTTON_SELECT,
        PAD_BUTTON_L3,
        PAD_BUTTON_R3,
    },
};
uint32_t Macro::gamepad_hotkey_buttons[GAMEPAD_HOTKEY_COUNT] = {
    PAD_BUTTON_A,
    PAD_BUTTON_B,
    PAD_BUTTON_X,
    PAD_BUTTON_Y,
    PAD_BUTTON_R1,
    PAD_BUTTON_L1,
    PAD_BUTTON_R2,
};
bool Macro::gamepad_hotkeys_enabled = false;
bool Macro::playback_overlay_enabled = true;
uint32_t Macro::playback_slot = PLAYBACK_SLOT_MAIN;
uint32_t Macro::selected_clip_index = 0;
uint32_t Macro::loaded_clip_index = INVALID_CLIP_INDEX;
uint32_t Macro::playback_character_role = MACRO_CHARACTER_INVALID;
bool Macro::playback_switch_character_mode = false;
uint32_t Macro::playback_current_frame_index = INVALID_PLAYBACK_FRAME_INDEX;
bool Macro::screen_pause_active = false;
bool Macro::screen_pause_restore_valid = false;
float Macro::screen_pause_restore_speed = 1.0f;
uint32_t Macro::screen_pause_request_count = 0;
uint32_t Macro::screen_pause_fail_count = 0;
char Macro::playback_path[260] = "macro.txt";
char Macro::loaded_playback_path[260] = "";
char Macro::playback_status[256] = "No Macro file loaded.";
std::vector<MacroClip> Macro::playback_clips{};
std::vector<MacroFrame> Macro::playback_frames{};
std::vector<MacroSourceLine> Macro::playback_source_lines{};
uintptr_t Macro::player_pad_jmp_ret = 0;

std::optional<std::string> Macro::on_initialize() {
    macro_instance = this;
    ensure_keyboard_hotkeys(m_hotkeys);

    if (!install_hook_offset(0x3AFD10, player_pad_hook, &player_pad_update_detour, &player_pad_jmp_ret, 6)) {
        return "Failed to initialize Macro player input hook";
    }

    return Mod::on_initialize();
}

bool __stdcall Macro::dispatch_player_pad_update(cPeripheral* peripheral) {
    // uPlayer::cPeripheral::update reads player 1's bindings through sMediator +0x24 without a check (0x7AFEDB), and
    // every uPlayer's main runs it first thing (0x7A7E84), before Clones' owner check (0x7A7EA2). A second player (a
    // clone, a co-op player) that still moves while player 1 is gone, e.g. a Bloody Palace floor change, crashed there
    // (a friend's report, 2026-12-15). With no player 1 the update is skipped: the stock game never runs it then
    sMediator* mediator = devil4_sdk::get_sMediator();
    if (!mediator || !mediator->player_ptr) return true;
    // The delay or a hotkey can start playback on this very tick. Only the local actor advances either.
    if (reinterpret_cast<uintptr_t>(peripheral) == reinterpret_cast<uintptr_t>(mediator->player_ptr) + offsetof(uPlayer, mPeripheral)) {
        on_pad_update_tick(peripheral);
        if (input_active) {
            on_player_pad_update(peripheral);
            return true;
        }
    }

    return player_pad_update_fallback && player_pad_update_fallback(peripheral);
}

void Macro::set_pad_update_fallback(PadUpdateFallback fallback) {
    player_pad_update_fallback = fallback;
}

void Macro::prepare_for_external_transition() {
    macro_cached_runtime_ready = false;
    pending_exceed_refresh.store({});
    if (!has_pending_macro_output()) {
        return;
    }
    suspend_macro_runtime_for_transition(InputCleanup::Reset);
}

void Macro::on_stage_start() {
    prepare_for_external_transition();
}

void Macro::on_stage_end() {
    prepare_for_external_transition();
}

void __stdcall Macro::on_pad_update_tick(cPeripheral* peripheral) {
    if (!pad_detour_work_pending()) {
        return;
    }

    if (!macro_cached_runtime_ready) {
        suspend_macro_runtime_for_transition_once();
        poll_gamepad_hotkeys(peripheral, false);
        return;
    }

    if (snapshot_work_pending()) {
        tick_snapshot_character_switch();
        tick_playback_delay();
    }

    poll_gamepad_hotkeys(peripheral, gamepad_hotkeys_enabled || capture_gamepad_hotkey_target != 0);
}

void __stdcall Macro::on_player_pad_update(cPeripheral* peripheral) {
    if (!peripheral || !input_active) {
        return;
    }

    if (!macro_cached_runtime_ready) {
        suspend_macro_runtime_for_transition_once();
        return;
    }

    uint32_t player_index = 0;
    if (!read_peripheral_player_index_safe(peripheral, player_index)) {
        suspend_macro_runtime_for_transition_once();
        return;
    }
    if (player_index >= 4) {
        player_index = 0;
    }

    last_player_peripheral = peripheral;
    last_player_index = player_index;
    write_test_input(peripheral, player_index);
}

bool apply_macro_output_to_peripheral(
    cPeripheral* peripheral,
    const MacroFrame& macro_frame,
    uint32_t buttons,
    uint32_t player_index) {
    if (!peripheral) {
        return false;
    }
    if (player_index >= 4) {
        player_index = 0;
    }

    const uint32_t action_role = playback_action_resolution_role();
    const uint32_t routed_global_buttons =
        macro_frame.global_buttons | resolve_global_action_buttons(macro_frame.actions, action_role);
    const uint32_t previous_global_buttons = last_global_routed_buttons[player_index];

    const uint32_t base_buttons = peripheral->mPadBtnOn;
    // On the first tick after a reset our history is empty, but a physically held button is not a new press.
    const uint32_t previous_buttons = Macro::last_buttons[player_index] | (base_buttons & ~peripheral->mPadBtnTrg);
    const uint32_t output_buttons = base_buttons | buttons;

    peripheral->mPadBtnOn = output_buttons;
    peripheral->mPadBtnTrg = output_buttons & ~previous_buttons;
    peripheral->mPadBtnRel = (previous_buttons | peripheral->mPadBtnRel) & ~output_buttons;
    apply_button_press_values(peripheral, output_buttons);

    apply_global_pad_route_for_macro(macro_frame, routed_global_buttons, previous_global_buttons, player_index);

    if (macro_frame.has_left_analog) {
        peripheral->mAnlgL.x = clamp_analog((int)peripheral->mAnlgL.x + macro_frame.left_x);
        peripheral->mAnlgL.y = clamp_analog((int)peripheral->mAnlgL.y + macro_frame.left_y);
        update_analog_info_for_macro(&peripheral->mAnlgL);
        peripheral->mHoldAnlgL = peripheral->mAnlgL;
        peripheral->mIsHold = false;
    }

    if (macro_frame.has_right_analog) {
        peripheral->mAnlgR.x = clamp_analog((int)peripheral->mAnlgR.x + macro_frame.right_x);
        peripheral->mAnlgR.y = clamp_analog((int)peripheral->mAnlgR.y + macro_frame.right_y);
        update_analog_info_for_macro(&peripheral->mAnlgR);
    }

    apply_screen_pause_action(macro_frame);
    apply_character_switch_action(macro_frame);
    apply_one_hit_kill_action(macro_frame);

    last_player_owned_buttons[player_index] = buttons;
    Macro::last_buttons[player_index] = output_buttons;
    return true;
}

void Macro::write_test_input(cPeripheral* peripheral, uint32_t player_index) {
    if (!peripheral || !macro_cached_runtime_ready) {
        suspend_macro_runtime_for_transition_once();
        return;
    }
    if (player_index >= 4) {
        player_index = 0;
    }

    uint32_t buttons = 0;
    MacroFrame macro_frame{};
    const bool was_clearing_input = clear_input_frames > 0;

    if (was_clearing_input) {
        buttons = 0;
        --clear_input_frames;
    }
    else if (playback_enabled) {
        if (playback_frames.empty()) {
            buttons = 0;
        }
        else {
            begin_playback_timer_if_pending();

            bool found_frame = hook_playback.has_pending_action();
            if (found_frame && playback_current_frame_index < playback_frames.size()) {
                // Repeat only the held input, never another reset pulse or switch request.
                if (hook_playback.pending.kind == macro_hook::Kind::CameraReset && !hook_playback.error &&
                    macro_hook::cancel_camera_reset()) {
                    hook_playback.error = "Camera did not accept the reset.";
                }
                macro_frame = playback_frames[playback_current_frame_index];
                buttons = macro_frame.buttons | resolve_action_buttons(macro_frame.actions, playback_action_resolution_role());
            } else if (found_frame) {
                hook_playback.error = "The pending command is no longer available.";
            }
            while (!found_frame && playback_frame_index < playback_frames.size()) {
                const uint32_t candidate_frame_index = playback_frame_index;
                auto& candidate_frame = playback_frames[candidate_frame_index];
                if (candidate_frame.wait_condition != MACRO_WAIT_NONE) {
                    if (should_advance_wait_frame(candidate_frame)) {
                        ++playback_frame_index;
                        continue;
                    }
                }
                else {
                    ++playback_frame_index;
                }

                macro_frame = candidate_frame;
                buttons = macro_frame.buttons | resolve_action_buttons(macro_frame.actions, playback_action_resolution_role());
                if (macro_frame.hook_command.kind != macro_hook::Kind::None) {
                    queue_hook_action(macro_frame, buttons, player_index);
                }
                playback_current_frame_index = candidate_frame_index;
                found_frame = true;
                break;
            }

            if (!found_frame) {
                playback_enabled = false;
                playback_current_frame_index = INVALID_PLAYBACK_FRAME_INDEX;
                finalize_playback_timer();
                buttons = 0;
                set_playback_status("Playback finished.");
                update_input_active();
            }
        }
    }

    if (!write_base_player_input_snapshot(peripheral)) {
        suspend_macro_runtime_for_transition_once();
        return;
    }

    if (!apply_macro_output_to_peripheral(peripheral, macro_frame, buttons, player_index)) {
        suspend_macro_runtime_for_transition_once();
        return;
    }

    update_input_active();
}

void Macro::reset_input_state() {
    cancel_pending_hook_action();
    std::fill_n(last_buttons, 4, 0);
    std::fill_n(last_player_owned_buttons, 4, 0);
    for (uint32_t player_index = 0; player_index < 4; ++player_index) {
        clear_global_macro_route(player_index);
    }
    CharSwitcher::clear_macro_switch_request();
    playback_frame_index = 0;
    playback_current_frame_index = INVALID_PLAYBACK_FRAME_INDEX;
    for (auto& frame : playback_frames) {
        frame.wait_elapsed_ticks = 0;
        frame.wait_initial_valid = false;
    }
    reset_hit_confirmed_wait_state();
    update_input_active();
}

static bool load_clip_into_playback_state(uint32_t clip_index) {
    if (clip_index >= Macro::playback_clips.size()) {
        Macro::playback_frames.clear();
        Macro::playback_source_lines.clear();
        Macro::loaded_clip_index = INVALID_CLIP_INDEX;
        Macro::playback_character_role = MACRO_CHARACTER_INVALID;
        Macro::playback_switch_character_mode = false;
        Macro::playback_current_frame_index = INVALID_PLAYBACK_FRAME_INDEX;
        return false;
    }

    const auto& clip = Macro::playback_clips[clip_index];
    Macro::playback_frames = clip.frames;
    Macro::playback_source_lines = clip.source_lines;
    Macro::playback_frame_index = 0;
    Macro::loaded_clip_index = clip_index;
    Macro::playback_character_role = clip.character_role;
    Macro::playback_switch_character_mode = clip.switch_character_mode;
    Macro::playback_current_frame_index = INVALID_PLAYBACK_FRAME_INDEX;
    return !Macro::playback_frames.empty();
}

// Reads a Macro file's clips and Setup block. On failure `error` says what and where.
static bool parse_macro_stream(std::istream& file, std::vector<MacroClip>& playback_clips, MacroScenarioSetup& macro_setup,
    std::string& error) {
    auto fail_with_message = [&](const char* format, uint32_t value) {
        char message[256]{};
        std::snprintf(message, sizeof(message), format, value);
        error = message;
        return false;
    };

    auto fail_with_text = [&](uint32_t line, const std::string& text) {
        char message[256]{};
        std::snprintf(message, sizeof(message), "Line %u: %s.", line, text.c_str());
        error = message;
        return false;
    };

    auto ensure_clip_name = [](MacroClip& clip, uint32_t clip_index) {
        if (clip.name.empty()) {
            clip.name = "Clip " + std::to_string(clip_index + 1);
        }
    };

    std::string line{};
    uint32_t line_number = 0;
    HeldMacroInput held_input{};
    bool in_setup_block = false;
    bool in_requirements = false;
    uint32_t parse_role = MACRO_CHARACTER_INVALID;
    bool directed_switch = false;
    while (std::getline(file, line)) {
        ++line_number;

        const auto comment = line.find_first_of("#;");
        if (comment != std::string::npos) {
            line = line.substr(0, comment);
        }

        line = trim_copy(line);
        if (line.empty()) {
            continue;
        }

        if (line[0] == '[') {
            auto read_single_header_tag = [&](std::string& value) {
                size_t offset = 0;
                while (offset < line.size() && std::isspace((unsigned char)line[offset]) != 0) {
                    ++offset;
                }
                if (offset >= line.size() || line[offset] != '[') {
                    return false;
                }
                const auto close = line.find(']', offset + 1);
                if (close == std::string::npos) {
                    return false;
                }
                value = trim_copy(line.substr(offset + 1, close - offset - 1));
                offset = close + 1;
                while (offset < line.size() && std::isspace((unsigned char)line[offset]) != 0) {
                    ++offset;
                }
                return offset == line.size();
            };

            std::string single_tag{};
            if (read_single_header_tag(single_tag)) {
                const auto setup_tag = normalize_button_token(single_tag);
                if (setup_tag == "REQUIREMENTS") {
                    if (in_requirements || in_setup_block || !macro_setup.requirements.empty() || !playback_clips.empty()) {
                        return fail_with_text(line_number, "expected one Requirements block before clips, outside Setup");
                    }
                    in_requirements = true;
                    continue;
                }
                if (setup_tag == "/REQUIREMENTS") {
                    if (!in_requirements || macro_setup.requirements.empty()) {
                        return fail_with_text(line_number, "missing or empty Requirements block");
                    }
                    in_requirements = false;
                    continue;
                }
                if (in_requirements) return fail_with_text(line_number, "expected [/Requirements]");
                if (setup_tag == "SETUP" || setup_tag == "MACRO_SETUP") {
                    if (in_setup_block) {
                        return fail_with_text(line_number, "nested Setup block");
                    }
                    if (!playback_clips.empty()) {
                        return fail_with_text(line_number, "Setup block must appear before macro clips");
                    }
                    if (macro_setup.header_line != 0) {
                        return fail_with_text(line_number, "duplicate Setup block");
                    }
                    macro_setup.header_line = line_number;
                    in_setup_block = true;
                    continue;
                }

                if (setup_tag == "/SETUP" || setup_tag == "END_SETUP" || setup_tag == "ENDSETUP") {
                    if (!in_setup_block) {
                        return fail_with_text(line_number, "Setup end without Setup block");
                    }
                    if (!macro_setup.valid) {
                        return fail_with_text(line_number, "empty Setup block");
                    }
                    if (auto* reason = macro_hook::validate_resource_role(macro_setup.resources, macro_setup.character_role)) {
                        return fail_with_text(line_number, reason);
                    }
                    in_setup_block = false;
                    continue;
                }
            }

            if (in_requirements) return fail_with_text(line_number, "expected [/Requirements] before clips");
            if (in_setup_block) {
                return fail_with_text(line_number, "Setup block must end with [/Setup] before macro clips");
            }

            if (!playback_clips.empty()) {
                auto& previous_clip = playback_clips.back();
                if (previous_clip.frames.empty()) {
                    return fail_with_message("Line %u: section has no playback ticks.", previous_clip.header_line);
                }
            }

            auto read_header_tag = [&](size_t& offset, std::string& value) {
                while (offset < line.size() && std::isspace((unsigned char)line[offset]) != 0) {
                    ++offset;
                }
                if (offset >= line.size() || line[offset] != '[') {
                    return false;
                }
                const auto close = line.find(']', offset + 1);
                if (close == std::string::npos) {
                    return false;
                }
                value = trim_copy(line.substr(offset + 1, close - offset - 1));
                offset = close + 1;
                return true;
            };

            size_t header_offset = 0;
            std::string hotkey_expression{};
            if (!read_header_tag(header_offset, hotkey_expression)) {
                return fail_with_message("Line %u: invalid section header.", line_number);
            }

            std::vector<uint32_t> clip_binds{};
            if (!parse_hotkey_binds(hotkey_expression, clip_binds)) {
                return fail_with_message("Line %u: invalid section hotkey.", line_number);
            }

            std::string second_tag{};
            if (!read_header_tag(header_offset, second_tag)) {
                return fail_with_message("Line %u: section header must include [Nero], [Dante], or [Switch].", line_number);
            }

            uint32_t character_role = MACRO_CHARACTER_INVALID;
            uint32_t gamepad_hotkey_button = 0;
            bool switch_character_mode = false;
            if (parse_switch_character_mode(second_tag)) {
                switch_character_mode = true;
            }
            else if (!parse_character_role(second_tag, character_role)) {
                if (!parse_gamepad_hotkey_button_expression(second_tag, gamepad_hotkey_button)) {
                    return fail_with_message("Line %u: invalid gamepad hotkey or character tag.", line_number);
                }

                std::string role_tag{};
                if (!read_header_tag(header_offset, role_tag)) {
                    return fail_with_message("Line %u: section header must end with [Nero], [Dante], or [Switch].", line_number);
                }
                if (parse_switch_character_mode(role_tag)) {
                    switch_character_mode = true;
                }
                else if (!parse_character_role(role_tag, character_role)) {
                    return fail_with_message("Line %u: section header must end with [Nero], [Dante], or [Switch].", line_number);
                }
            }

            for (const auto& clip : playback_clips) {
                if (!clip_binds.empty() && clip.hotkey_binds == clip_binds &&
                    clip_start_modes_overlap(clip, character_role, switch_character_mode)) {
                    return fail_with_message("Line %u: duplicate section hotkey and character mode.", line_number);
                }
                if (gamepad_hotkey_button != 0 && clip.gamepad_hotkey_button == gamepad_hotkey_button &&
                    clip_start_modes_overlap(clip, character_role, switch_character_mode)) {
                    return fail_with_message("Line %u: duplicate section gamepad hotkey and character mode.", line_number);
                }
            }

            playback_clips.emplace_back();
            auto& new_clip = playback_clips.back();
            new_clip.hotkey_binds = std::move(clip_binds);
            new_clip.gamepad_hotkey_button = gamepad_hotkey_button;
            new_clip.character_role = character_role;
            new_clip.switch_character_mode = switch_character_mode;
            parse_role = character_role;
            directed_switch = false;
            new_clip.name = trim_copy(line.substr(header_offset));
            new_clip.header_line = line_number;
            ensure_clip_name(new_clip, (uint32_t)playback_clips.size() - 1);
            held_input = {};
            continue;
        }

        if (in_requirements) {
            RequiredMod requirement{};
            requirement.line = line_number;
            std::string reason;
            if (!macro_hook::parse_requirement(line, requirement.item, reason)) {
                return fail_with_text(line_number, reason);
            }
            macro_setup.requirements.push_back(requirement);
            continue;
        }
        if (in_setup_block) {
            std::string setup_error{};
            if (!parse_macro_setup_line(line, macro_setup, setup_error)) {
                return fail_with_text(line_number, setup_error);
            }
            continue;
        }

        if (playback_clips.empty()) {
            return fail_with_message("Line %u: script commands must be inside a [Hotkey][Nero/Dante] section.", line_number);
        }

        std::istringstream stream{ line };
        std::string first_token{};
        stream >> first_token;
        auto& current_clip = playback_clips.back();
        const bool parse_switch_mode = parse_role == MACRO_CHARACTER_INVALID;

        uint32_t frame_count = 0;
        if (parse_integer(first_token, frame_count)) {
            if (frame_count == 0) {
                return fail_with_message("Line %u: invalid frame count.", line_number);
            }

            std::string button_expression{};
            std::getline(stream, button_expression);
            button_expression = trim_copy(button_expression);
            if (button_expression.empty()) {
                button_expression = "NONE";
            }

            MacroFrame frame{};
            if (!parse_playback_command(button_expression, frame, parse_role, parse_switch_mode)) {
                return fail_with_message("Line %u: invalid input token.", line_number);
            }

            frame.source_line_index = add_macro_source_line(current_clip, line_number, line);
            if (!append_playback_frames(current_clip.frames, frame_count, frame)) {
                error = "Macro file is too long.";
                return false;
            }

            continue;
        }

        const auto command = normalize_button_token(first_token);
        if (command == "WAIT") {
            std::string frame_token{};
            stream >> frame_token;
            if (!parse_integer(frame_token, frame_count) || frame_count == 0) {
                return fail_with_message("Line %u: invalid WAIT frame count.", line_number);
            }

            auto frame = frame_from_held(held_input);
            frame.source_line_index = add_macro_source_line(current_clip, line_number, line);
            if (!append_playback_frames(current_clip.frames, frame_count, frame)) {
                error = "Macro file is too long.";
                return false;
            }

            continue;
        }

        if (command == "WAIT_UNTIL" || command == "WAITUNTIL" || command == "UNTIL") {
            uint32_t condition = MACRO_WAIT_NONE;
            int arg = 0;
            uint32_t compare = 0;
            float value = 0.0f;
            uint32_t value_u32 = 0;
            uint32_t max_ticks = 0;
            if (!parse_wait_condition(stream, condition, arg, compare, value, value_u32, max_ticks)) {
                return fail_with_message("Line %u: invalid WAIT_UNTIL condition.", line_number);
            }

            auto frame = frame_from_wait_condition(held_input, condition, arg, compare, value, value_u32, max_ticks);
            frame.source_line_index = add_macro_source_line(current_clip, line_number, line);
            if (!append_playback_frames(current_clip.frames, 1, frame)) {
                error = "Macro file is too long.";
                return false;
            }

            continue;
        }

        if (command == "HOLD" || command == "PRESS") {
            std::string expression{};
            std::getline(stream, expression);
            expression = trim_copy(expression);
            ParsedMacroInput input{};
            if (expression.empty() || !parse_macro_input(expression, input, parse_role, parse_switch_mode)) {
                return fail_with_message("Line %u: invalid HOLD input.", line_number);
            }

            hold_input(held_input, input);
            continue;
        }

        if (command == "RELEASE" || command == "REL") {
            std::string expression{};
            std::getline(stream, expression);
            expression = trim_copy(expression);
            const auto normalized_expression = normalize_button_token(expression);
            if (normalized_expression == "ALL" || normalized_expression == "NONE" || normalized_expression == "0") {
                held_input = {};
                continue;
            }

            ParsedMacroInput input{};
            // A targeted switch changes the role, not the held set. RELEASE can still remove the old role's actions.
            if (expression.empty() || !parse_macro_input(expression, input, parse_role, parse_switch_mode, held_input.actions)) {
                return fail_with_message("Line %u: invalid RELEASE input.", line_number);
            }

            release_input(held_input, input);
            continue;
        }

        if (command == "CLEAR") {
            held_input = {};
            continue;
        }

        if (command == "TAP") {
            std::string input_expression{};
            std::string ticks_token{};
            stream >> input_expression >> ticks_token;

            uint32_t ticks = 1;
            if (input_expression.empty() || (!ticks_token.empty() && !parse_integer(ticks_token, ticks))) {
                return fail_with_message("Line %u: invalid TAP command.", line_number);
            }

            const auto first_frame = current_clip.frames.size();
            const auto source_line_index = add_macro_source_line(current_clip, line_number, line);
            if (!append_tap_macro(
                    current_clip.frames,
                    held_input,
                    input_expression,
                    ticks,
                    parse_role,
                    parse_switch_mode)) {
                error = "Macro file is too long or TAP input is invalid.";
                return false;
            }
            tag_appended_frames(current_clip.frames, first_frame, source_line_index);

            continue;
        }

        if (command == "DIR" || command == "DIRECTION") {
            std::string direction_expression{};
            std::string input_expression{};
            std::string ticks_token{};
            stream >> direction_expression >> input_expression >> ticks_token;

            uint32_t ticks = 34;
            if (direction_expression.empty() || input_expression.empty() || (!ticks_token.empty() && !parse_integer(ticks_token, ticks))) {
                return fail_with_message("Line %u: invalid DIR command.", line_number);
            }

            const auto first_frame = current_clip.frames.size();
            const auto source_line_index = add_macro_source_line(current_clip, line_number, line);
            if (!append_direction_button_macro(
                    current_clip.frames,
                    held_input,
                    direction_expression,
                    input_expression,
                    ticks,
                    parse_role,
                    parse_switch_mode)) {
                error = "Macro file is too long or DIR input is invalid.";
                return false;
            }
            tag_appended_frames(current_clip.frames, first_frame, source_line_index);

            continue;
        }

        if (command == "BACK_FORWARD" || command == "BACKFORWARD" || command == "BF") {
            std::string back_expression{};
            std::string forward_expression{};
            std::string input_expression{};
            stream >> back_expression >> forward_expression >> input_expression;

            if (back_expression.empty() || forward_expression.empty() || input_expression.empty()) {
                return fail_with_message("Line %u: invalid BACK_FORWARD command.", line_number);
            }

            const auto first_frame = current_clip.frames.size();
            const auto source_line_index = add_macro_source_line(current_clip, line_number, line);
            if (!append_back_forward_macro(
                    current_clip.frames,
                    held_input,
                    back_expression,
                    forward_expression,
                    input_expression,
                    parse_role,
                    parse_switch_mode)) {
                error = "Macro file is too long or BACK_FORWARD input is invalid.";
                return false;
            }
            tag_appended_frames(current_clip.frames, first_frame, source_line_index);

            continue;
        }

        if (command == "FREEZE" || command == "SCREEN_FREEZE" || command == "SCREEN_PAUSE" ||
            command == "TRAINER_PAUSE" || command == "FRAME_PAUSE" ||
            command == "UNFREEZE" || command == "RESUME" || command == "UNPAUSE" ||
            command == "SCREEN_RESUME" || command == "SCREEN_UNPAUSE" ||
            command == "TOGGLE_FREEZE" || command == "TOGGLE_PAUSE" || command == "SCREEN_PAUSE_TOGGLE") {
            ParsedMacroInput input{};
            if (!parse_macro_input(command, input, parse_role, parse_switch_mode)) {
                return fail_with_message("Line %u: invalid screen pause command.", line_number);
            }

            auto frame = frame_from_input(input);
            frame.source_line_index = add_macro_source_line(current_clip, line_number, line);
            if (!append_playback_frames(current_clip.frames, 1, frame)) {
                error = "Macro file is too long.";
                return false;
            }

            continue;
        }

        const bool switching = command == "CHARACTER_SWITCH" || command == "SWITCH_CHARACTER" ||
            command == "CHAR_SWITCH" || command == "CHARACTER_SWAP" || command == "SWAP_CHARACTER";
        if (switching && stream.eof()) {
            if (directed_switch) parse_role = MACRO_CHARACTER_INVALID;
            auto frame = frame_from_character_switch();
            frame.source_line_index = add_macro_source_line(current_clip, line_number, line);
            if (!append_playback_frames(current_clip.frames, 1, frame)) {
                error = "Macro file is too long.";
                return false;
            }

            continue;
        }

        if (command == "ONE_HIT_KILL" || command == "ONEHITKILL" || command == "OHK") {
            std::string action_token{};
            std::string extra{};
            stream >> action_token >> extra;
            if (!extra.empty()) {
                return fail_with_message("Line %u: invalid ONE_HIT_KILL command.", line_number);
            }

            const auto action = normalize_button_token(action_token);
            bool toggle = false;
            bool value = false;
            if (action.empty() || action == "TOGGLE") {
                toggle = true;
            }
            else if (action == "ON" || action == "ENABLE" || action == "ENABLED" || action == "TRUE" || action == "1") {
                value = true;
            }
            else if (action == "OFF" || action == "DISABLE" || action == "DISABLED" || action == "FALSE" || action == "0") {
                value = false;
            }
            else {
                return fail_with_message("Line %u: invalid ONE_HIT_KILL command.", line_number);
            }

            auto frame = frame_from_one_hit_kill(toggle, value);
            frame.source_line_index = add_macro_source_line(current_clip, line_number, line);
            if (!append_playback_frames(current_clip.frames, 1, frame)) {
                error = "Macro file is too long.";
                return false;
            }

            continue;
        }

        if (command == "BOSS") {
            std::string directive{};
            std::getline(stream, directive);
            current_clip.directives.push_back(trim_copy(directive));
            continue;
        }

        if (command == "SET") {
            std::string expression{};
            std::getline(stream, expression);
            expression = trim_copy(expression);
            ParsedMacroInput input{};
            if (expression.empty() || !parse_macro_input(expression, input, parse_role, parse_switch_mode)) {
                return fail_with_message("Line %u: invalid SET input.", line_number);
            }

            held_input = {};
            hold_input(held_input, input);
            continue;
        }

        std::string args, parse_error;
        std::getline(stream, args);
        std::transform(args.begin(), args.end(), args.begin(), [](unsigned char ch) { return (char)std::toupper(ch); });
        auto frame = frame_from_held(held_input);
        if (!macro_hook::parse_command(switching ? "CHARACTER_SWITCH" : command, args, frame.hook_command, parse_error)) {
            return fail_with_text(line_number, parse_error.empty() ? "unknown command" : parse_error);
        }
        current_clip.uses_hook_commands = true;
        if (frame.hook_command.kind == macro_hook::Kind::SwitchTo) {
            // The header remains the entry requirement, not the role of later commands.
            parse_role = static_cast<uint32_t>(frame.hook_command.value);
            directed_switch = true;
        }
        frame.source_line_index = add_macro_source_line(current_clip, line_number, line);
        if (!append_playback_frames(current_clip.frames, 1, frame)) {
            return fail_with_text(line_number, "Macro file is too long");
        }
    }

    if (in_requirements) return fail_with_text(line_number, "Requirements block is missing [/Requirements]");
    if (in_setup_block) {
        return fail_with_text(line_number, "Setup block is missing [/Setup]");
    }

    if (!playback_clips.empty()) {
        auto& last_clip = playback_clips.back();
        if (last_clip.frames.empty()) {
            return fail_with_message("Line %u: section has no playback ticks.", last_clip.header_line);
        }
        for (uint32_t clip_index = 0; clip_index < playback_clips.size(); ++clip_index) {
            ensure_clip_name(playback_clips[clip_index], clip_index);
        }
    }
    return true;
}

bool Macro::parse_clip_file(const std::string& path, std::vector<MacroClip>& clips, std::string& error) {
    clips.clear();
    std::ifstream file{ utility::widen(resolve_playback_path_text(path.c_str())) };
    if (!file) {
        error = "could not open the file";
        return false;
    }
    MacroScenarioSetup setup{};
    if (!parse_macro_stream(file, clips, setup, error)) {
        clips.clear();
        return false;
    }
    if (!setup.requirements.empty() || std::any_of(clips.begin(), clips.end(), [](const MacroClip& c) { return c.uses_hook_commands; })) {
        error = "Requirements and Hook commands need the player Macro system.";
        clips.clear();
        return false;
    }
    return true;
}

uint32_t Macro::frame_pad_buttons(const MacroFrame& frame, uint32_t role) {
    return frame.buttons | resolve_action_buttons(frame.actions, role);
}

bool Macro::load_playback_file() {
    cancel_pending_hook_action();
    if (macro_setup_load_pending()) {
        CharSwitcher::clear_macro_switch_request();
        clear_macro_setup_load_state();
    }
    clear_snapshot_play_delay();
    playback_frames.clear();
    playback_source_lines.clear();
    playback_clips.clear();
    playback_frame_index = 0;
    playback_current_frame_index = INVALID_PLAYBACK_FRAME_INDEX;
    loaded_clip_index = INVALID_CLIP_INDEX;
    playback_character_role = MACRO_CHARACTER_INVALID;
    playback_switch_character_mode = false;
    loaded_playback_path[0] = '\0';
    macro_setup = {};

    const std::string file_path = resolve_playback_path();
    std::ifstream file{ utility::widen(file_path) };
    if (!file) {
        set_playback_status("Could not open Macro file.");
        return false;
    }

    auto clear_failed_load = [&]() {
        playback_frames.clear();
        playback_source_lines.clear();
        playback_clips.clear();
        playback_current_frame_index = INVALID_PLAYBACK_FRAME_INDEX;
        loaded_clip_index = INVALID_CLIP_INDEX;
        playback_character_role = MACRO_CHARACTER_INVALID;
        playback_switch_character_mode = false;
        loaded_playback_path[0] = '\0';
        macro_setup = {};
    };

    std::string parse_error{};
    if (!parse_macro_stream(file, playback_clips, macro_setup, parse_error)) {
        set_playback_status(parse_error);
        clear_failed_load();
        return false;
    }

    if (playback_clips.empty()) {
        if (!macro_setup.valid) {
            set_playback_status("Macro file has no clips or Setup block.");
            clear_failed_load();
            return false;
        }

        selected_clip_index = 0;
        char message[160]{};
        std::snprintf(message, sizeof(message), "Loaded Setup-only Macro file with %u enemies.", (uint32_t)macro_setup.enemies.size());
        set_playback_status(message);
        strncpy_s(loaded_playback_path, file_path.c_str(), _TRUNCATE);
        remember_macro_file_write_time(file_path);
        return true;
    }

    if (selected_clip_index >= playback_clips.size()) {
        selected_clip_index = 0;
    }

    if (!load_clip_into_playback_state(selected_clip_index)) {
        set_playback_status("Selected Macro clip has no playback ticks.");
        clear_failed_load();
        return false;
    }

    char message[256]{};
    std::snprintf(
        message,
        sizeof(message),
        macro_setup.valid ? "Loaded %u clips with Macro Setup; selected clip has %u ticks." : "Loaded %u clips; selected clip has %u ticks.",
        (uint32_t)playback_clips.size(),
        (uint32_t)playback_frames.size());
    set_playback_status(message);
    strncpy_s(loaded_playback_path, file_path.c_str(), _TRUNCATE);
    remember_macro_file_write_time(file_path);

    return true;
}

std::string Macro::resolve_playback_path() {
    return resolve_playback_path_text(get_selected_playback_path_text().c_str());
}

static void release_live_macro_input() {
    if (Macro::screen_pause_active) set_screen_pause(false);
    clear_last_peripheral_output(InputCleanup::PreserveManual);
}

bool Macro::reload_playback_file() {
    clear_snapshot_play_delay();
    const bool was_playing = playback_enabled;
    if (was_playing) release_live_macro_input();

    if (!load_playback_file() || (was_playing && !check_playback_requirements(loaded_clip_index, current_player_character_role()))) {
        finalize_playback_timer();
        playback_enabled = false;
        update_input_active();
        return false;
    }

    reset_input_state();
    playback_enabled = was_playing;
    if (was_playing) {
        queue_playback_timer_start();
    }
    else {
        clear_playback_timer();
    }
    update_input_active();

    if (playback_clips.empty() && macro_setup.valid) {
        set_playback_status("Reloaded Setup-only Macro file.");
    }
    else {
        char message[256]{};
        std::snprintf(
            message,
            sizeof(message),
            macro_setup.valid ? "Reloaded %u clips with Macro Setup; selected clip has %u ticks." : "Reloaded %u clips; selected clip has %u ticks.",
            (uint32_t)playback_clips.size(),
            (uint32_t)playback_frames.size());
        set_playback_status(message);
    }
    return true;
}

void Macro::restart_playback_clip(uint32_t clip_index) {
    cancel_pending_hook_action();
    clear_snapshot_play_delay();

    if (screen_pause_active) {
        set_screen_pause(false);
    }

    if (!macro_runtime_ready()) {
        playback_enabled = false;
        clear_playback_timer();
        reset_input_state();
        update_input_active();
        set_playback_status("Playback blocked: gameplay is unavailable.");
        return;
    }

    if (clip_index >= playback_clips.size() || !load_clip_into_playback_state(clip_index)) {
        playback_enabled = false;
        update_input_active();
        set_playback_status("Selected Macro clip is unavailable.");
        return;
    }

    if (!check_playback_requirements(clip_index, current_player_character_role())) {
        playback_enabled = false;
        clear_playback_timer();
        update_input_active();
        return;
    }
    selected_clip_index = clip_index;
    mod_enabled = true;
    playback_enabled = true;
    reset_input_state();
    queue_playback_timer_start();
    update_input_active();

    const auto clip_label = clip_display_label(playback_clips[clip_index], clip_index);
    char message[256]{};
    std::snprintf(message, sizeof(message), "Playback started: %s.", clip_label.c_str());
    set_playback_status(message);
}

void Macro::restart_playback() {
    if (!load_playback_file()) {
        playback_enabled = false;
        update_input_active();
        return;
    }

    if (playback_clips.empty()) {
        playback_enabled = false;
        clear_playback_timer();
        reset_input_state();
        update_input_active();
        set_playback_status("Play Macro failed: this file contains Setup but no macro clips.");
        return;
    }

    restart_playback_clip(selected_clip_index);
}

void Macro::clear_snapshot_play_delay() {
    if (snapshot_switch_pending_ticks > 0) CharSwitcher::clear_macro_switch_request();
    playback_delay_pending_ticks = 0;
    playback_delay_pending_clip_index = INVALID_CLIP_INDEX;
    playback_delay_pending_uses_setup = false;
    snapshot_switch_pending_ticks = 0;
    snapshot_switch_pending_clip_index = INVALID_CLIP_INDEX;
}

bool Macro::load_snapshot_then_play() {
    if (!macro_runtime_ready()) {
        playback_enabled = false;
        clear_snapshot_play_delay();
        update_input_active();
        set_playback_status("Load Snapshot + Play failed: gameplay is unavailable.");
        return false;
    }

    if (!load_playback_file()) {
        playback_enabled = false;
        clear_snapshot_play_delay();
        update_input_active();
        return false;
    }

    if (playback_clips.empty()) {
        playback_enabled = false;
        clear_snapshot_play_delay();
        update_input_active();
        set_playback_status("Load Snapshot + Play failed: this file contains no macro clips.");
        return false;
    }

    const uint32_t clip_index = selected_clip_index < playback_clips.size() ? selected_clip_index : 0;
    playback_enabled = false;
    clear_playback_timer();
    reset_input_state();
    clear_last_peripheral_output();

    if (!position_snapshot.valid) {
        set_playback_status("Battle Snapshot load failed: no state captured.");
        update_input_active();
        return false;
    }
    if (!check_playback_requirements(clip_index, position_snapshot.player_character_role)) {
        clear_snapshot_play_delay();
        update_input_active();
        return false;
    }
    const uint32_t snapshot_load_result = load_position_snapshot_or_queue_character_switch(clip_index);
    if (snapshot_load_result == SNAPSHOT_LOAD_FAILED) {
        clear_snapshot_play_delay();
        update_input_active();
        return false;
    }
    if (snapshot_load_result == SNAPSHOT_LOAD_QUEUED) {
        return true;
    }

    queue_playback_after_loaded(clip_index, false);
    return playback_enabled || playback_delay_pending_clip_index != INVALID_CLIP_INDEX;
}

bool Macro::load_macro_setup(bool play_after_load) {
    if (!macro_runtime_ready()) {
        clear_snapshot_play_delay();
        clear_macro_setup_load_state();
        set_playback_status("Load Setup failed: gameplay is unavailable.");
        return false;
    }

    if (!load_playback_file()) {
        clear_snapshot_play_delay();
        clear_macro_setup_load_state();
        return false;
    }

    if (play_after_load && playback_clips.empty()) {
        set_playback_status("Load Setup + Play failed: this file contains Setup but no macro clips.");
        return false;
    }

    const uint32_t clip_index = play_after_load
        ? (selected_clip_index < playback_clips.size() ? selected_clip_index : 0)
        : INVALID_CLIP_INDEX;

    playback_enabled = false;
    clear_playback_timer();
    reset_input_state();
    clear_last_peripheral_output();
    clear_snapshot_play_delay();

    return begin_macro_setup_load(clip_index) != SNAPSHOT_LOAD_FAILED;
}

void Macro::tick_playback_delay() {
    if (playback_delay_pending_clip_index == INVALID_CLIP_INDEX) {
        return;
    }

    if (!mod_enabled || !macro_cached_runtime_ready) {
        clear_snapshot_play_delay();
        return;
    }

    if (playback_delay_pending_ticks > 0) {
        --playback_delay_pending_ticks;
        if (playback_delay_pending_ticks > 0) {
            return;
        }
    }

    const uint32_t clip_index = playback_delay_pending_clip_index;
    const bool uses_setup = playback_delay_pending_uses_setup;
    clear_snapshot_play_delay();
    restart_playback_clip(clip_index);
    DISPLAY_MESSAGE(!playback_enabled ? playback_status :
        (uses_setup ? "Macro Setup loaded; Macro playback started" : "Snapshot loaded; Macro playback started"));
}

void Macro::stop_all_input() {
    cancel_pending_hook_action();
    clear_snapshot_play_delay();
    clear_macro_setup_load_state();
    clear_pending_player_resource_restore();

    release_live_macro_input();
    playback_enabled = false;
    finalize_playback_timer();
    CharSwitcher::clear_macro_switch_request();
    playback_frame_index = 0;
    playback_current_frame_index = INVALID_PLAYBACK_FRAME_INDEX;
    clear_input_frames = 4;
    reset_hit_confirmed_wait_state();
    update_input_active();
    set_playback_status("Playback stopped; clearing input.");
}

void Macro::check_auto_reload_file() {
    if (!mod_enabled || playback_enabled || snapshot_work_pending()) {
        return;
    }

    const std::string file_path = resolve_playback_path();
    uint64_t write_time = 0;
    uint64_t file_size = 0;
    if (!get_file_fingerprint(file_path, write_time, file_size)) {
        return;
    }

    if (known_macro_file_time_path != file_path) {
        if (reload_playback_file()) {
            set_playback_status("Macro file selected; loaded.");
        }
        return;
    }

    if (known_macro_file_write_time == 0) {
        known_macro_file_write_time = write_time;
        known_macro_file_size = file_size;
        return;
    }

    if (write_time == known_macro_file_write_time && file_size == known_macro_file_size) {
        return;
    }

    known_macro_file_write_time = write_time;
    known_macro_file_size = file_size;
    if (reload_playback_file()) {
        set_playback_status("Macro file changed; auto-reloaded.");
    }
}

void Macro::on_frame(fmilliseconds& dt) {
    (void)dt;
    if (!playback_enabled || !mod_enabled) cancel_pending_hook_action();
    check_auto_reload_file();

    macro_cached_runtime_ready = mod_enabled && macro_runtime_ready();
    const bool runtime_ready = macro_cached_runtime_ready;
    if (mod_enabled && !runtime_ready) {
        suspend_macro_runtime_for_transition_once();
        poll_raw_keyboard(false);
        poll_gamepad_hotkeys(nullptr, false);
        return;
    }

    if (macro_suspended_for_transition && runtime_ready) {
        macro_suspended_for_transition = false;
        if (screen_pause_active) {
            set_screen_pause(false);
        }
        if (!macro_setup_load_pending()) {
            set_playback_status("Macro ready.");
        }
    }

    if (runtime_ready) {
        if (hook_playback.has_pending_action()) {
            if (const char* error = tick_hook_action()) {
                uint32_t line = 0;
                if (playback_current_frame_index < playback_frames.size()) {
                    const auto source = playback_frames[playback_current_frame_index].source_line_index;
                    if (source < playback_source_lines.size()) line = playback_source_lines[source].line_number;
                }
                stop_all_input();
                set_playback_status("Line " + std::to_string(line) + ": " + error);
                DISPLAY_MESSAGE(playback_status);
                return;
            }
        }
        tick_macro_setup_load();
        tick_pending_player_resource_restore();
    }

    check_hotkeys();
    poll_gamepad_hotkeys(nullptr, mod_enabled && (gamepad_hotkeys_enabled || capture_gamepad_hotkey_target != 0));
    draw_macro_playback_overlay();
}

void Macro::update_input_active() {
    input_active = clear_input_frames > 0 || (mod_enabled && playback_enabled);
}

void Macro::on_gui_frame(int display) {
    if (display == DISPLAY_SYSTEM_A) {
        macro_instance = this;
        ensure_keyboard_hotkeys(m_hotkeys);
        ensure_keyboard_hotkey_binds(m_hotkeys);

        ImGui::BeginGroup();
        if (ImGui::Checkbox(_("Macro"), &mod_enabled)) {
            if (!mod_enabled) {
                stop_all_input();
            } else {
                update_input_active();
            }
        }

        if (mod_enabled) {
            ImGui::Indent(lineIndent);

            refresh_playback_file_choices();
            if (ImGui::BeginCombo(_("Macro File"), get_playback_slot_label(playback_slot))) {
                for (uint32_t slot = 0; slot < playback_file_choices.size(); ++slot) {
                    const bool is_selected = playback_slot == slot;
                    if (ImGui::Selectable(get_playback_slot_label(slot), is_selected)) {
                        playback_slot = slot;
                        selected_clip_index = 0;
                        reload_playback_file();
                    }
                    if (is_selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }

                const bool custom_selected = playback_slot == PLAYBACK_SLOT_CUSTOM;
                if (ImGui::Selectable(CUSTOM_PLAYBACK_LABEL, custom_selected)) {
                    playback_slot = PLAYBACK_SLOT_CUSTOM;
                    selected_clip_index = 0;
                    reload_playback_file();
                }
                if (custom_selected) {
                    ImGui::SetItemDefaultFocus();
                }

                ImGui::EndCombo();
            }

            if (playback_slot == PLAYBACK_SLOT_CUSTOM) {
                ImGui::InputText(_("Custom Macro File"), playback_path, sizeof(playback_path));
            }

            if (!playback_clips.empty()) {
                uint32_t preview_clip_index = selected_clip_index;
                if (preview_clip_index >= playback_clips.size()) {
                    preview_clip_index = 0;
                }

                const auto preview_label = clip_display_label(playback_clips[preview_clip_index], preview_clip_index);
                if (ImGui::BeginCombo(_("Macro Clip"), preview_label.c_str())) {
                    for (uint32_t clip_index = 0; clip_index < playback_clips.size(); ++clip_index) {
                        const bool is_selected = clip_index == selected_clip_index;
                        const auto clip_label  = clip_display_label(playback_clips[clip_index], clip_index);
                        if (ImGui::Selectable(clip_label.c_str(), is_selected)) {
                            selected_clip_index = clip_index;
                            set_playback_status("Macro clip selected.");
                        }
                        if (is_selected) {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                    ImGui::EndCombo();
                }
            }

            if (ImGui::CollapsingHeader(_("Keyboard Hotkeys"), ImGuiTreeNodeFlags_DefaultOpen) && m_hotkeys.size() >= 7) {
                const float set_width = ImGui::CalcTextSize(_("Set")).x + ImGui::GetStyle().FramePadding.x * 2.0f;
                const float clear_width = ImGui::CalcTextSize(_("Clear")).x + ImGui::GetStyle().FramePadding.x * 2.0f;
                if (ImGui::BeginTable(
                        "##MacroKeyboardHotkeys",
                        3,
                        ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoSavedSettings)) {
                    ImGui::TableSetupColumn("##Action", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("##Set", ImGuiTableColumnFlags_WidthFixed, set_width);
                    ImGui::TableSetupColumn("##Clear", ImGuiTableColumnFlags_WidthFixed, clear_width);

                    auto draw_macro_hotkey = [&](const char* action_label, uint32_t target, utility::Hotkey& hotkey) {
                        ImGui::PushID((int)target);
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        const auto label = hotkey_binds_label(hotkey.m_binds);
                        ImGui::TextWrapped("%s: %s", action_label, label.c_str());
                        ImGui::TableSetColumnIndex(1);
                        if (ImGui::Button(_("Set"), ImVec2(-FLT_MIN, 0.0f))) {
                            capture_hotkey_target = target;
                            hotkey.m_setting      = true;
                            std::fill_n(raw_key_down, 256, false);
                            set_playback_status("Press the new macro hotkey.");
                        }
                        ImGui::TableSetColumnIndex(2);
                        if (ImGui::Button(_("Clear"), ImVec2(-FLT_MIN, 0.0f))) {
                            hotkey.m_binds   = hotkey.m_default_keys;
                            hotkey.m_setting = false;
                            if (capture_hotkey_target == target) {
                                capture_hotkey_target = 0;
                            }
                            update_config_hotkey_vkeys(m_hotkeys);
                            set_playback_status("Macro hotkey restored to default.");
                        }
                        ImGui::PopID();
                    };

                    draw_macro_hotkey(_("Play Macro"), 1, *m_hotkeys[0]);
                    draw_macro_hotkey(_("Stop Macro / Clear Input"), 2, *m_hotkeys[1]);
                    draw_macro_hotkey(_("Capture Snapshot"), 3, *m_hotkeys[2]);
                    draw_macro_hotkey(_("Load Snapshot"), 4, *m_hotkeys[3]);
                    draw_macro_hotkey(_("Load Snapshot + Play Macro"), 5, *m_hotkeys[4]);
                    draw_macro_hotkey(_("Load Setup"), 6, *m_hotkeys[5]);
                    draw_macro_hotkey(_("Load Setup + Play Macro"), 7, *m_hotkeys[6]);
                    ImGui::EndTable();
                }

                if (capture_hotkey_target != 0) {
                    ImGui::TextWrapped(_("Capturing hotkey: press a non-modifier key. Ctrl, Shift, and Alt are captured as modifiers."));
                }
            }
            if (ImGui::CollapsingHeader(_("Gamepad Hotkeys"), ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::Checkbox(_("Enable Gamepad Hotkeys"), &gamepad_hotkeys_enabled);
                ImGui::SameLine();
                help_marker(_(
                    "Controller shortcuts require holding Back/Select first, then pressing one shortcut button. While enabled, Back/Select is reserved for shortcuts and will not trigger its original game action, which is Taunt in the default layout. The shortcut input is consumed by the mod so the game will not also receive it."));
                ImGui::TextWrapped(_("All gamepad hotkeys use Back/Select as the fixed prefix. To set or use one, hold Back/Select first, then press the shortcut button."));
                ImGui::TextWrapped(_("While this option is enabled, manual Back/Select is reserved for shortcuts and will not trigger the game's original taunt. Macro playback can still send Back/Select with commands such as HOLD SELECT and RELEASE SELECT."));
                ImGui::TextWrapped(_("Macro clip headers can also define Back/Select shortcuts, for example [V][X/SQUARE][Nero]. A matching clip shortcut starts that clip directly."));

                const char* gamepad_action_labels[GAMEPAD_HOTKEY_COUNT] = {
                    _("Play"),
                    _("Stop"),
                    _("Capture"),
                    _("Load Snapshot"),
                    _("Load Snapshot + Play"),
                    _("Load Setup"),
                    _("Load Setup + Play"),
                };

                const float set_width = ImGui::CalcTextSize(_("Set")).x + ImGui::GetStyle().FramePadding.x * 2.0f;
                const float clear_width = ImGui::CalcTextSize(_("Clear")).x + ImGui::GetStyle().FramePadding.x * 2.0f;
                if (ImGui::BeginTable(
                        "##MacroGamepadHotkeys",
                        3,
                        ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoSavedSettings)) {
                    ImGui::TableSetupColumn("##Action", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("##Set", ImGuiTableColumnFlags_WidthFixed, set_width);
                    ImGui::TableSetupColumn("##Clear", ImGuiTableColumnFlags_WidthFixed, clear_width);

                    for (uint32_t index = 0; index < GAMEPAD_HOTKEY_COUNT; ++index) {
                        ImGui::PushID((int)(100 + index));
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextWrapped(
                            "%s: Back/Select + %s",
                            gamepad_action_labels[index],
                            gamepad_hotkey_button_label(gamepad_hotkey_buttons[index]));
                        ImGui::TableSetColumnIndex(1);
                        if (ImGui::Button(_("Set"), ImVec2(-FLT_MIN, 0.0f))) {
                            capture_gamepad_hotkey_target = index + 1;
                            gamepad_hotkey_raw_buttons = 0;
                            set_playback_status("Hold Back/Select and press the new gamepad hotkey button.");
                        }
                        ImGui::TableSetColumnIndex(2);
                        if (ImGui::Button(_("Clear"), ImVec2(-FLT_MIN, 0.0f))) {
                            gamepad_hotkey_buttons[index] = DEFAULT_GAMEPAD_HOTKEY_BUTTONS[index];
                            if (capture_gamepad_hotkey_target == index + 1) {
                                capture_gamepad_hotkey_target = 0;
                            }
                            set_playback_status("Gamepad hotkey restored to default.");
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }

                if (capture_gamepad_hotkey_target != 0) {
                    ImGui::TextWrapped(_("Capturing gamepad hotkey: hold Back/Select first, then press one non-Back controller button."));
                }
            }

            if (ImGui::CollapsingHeader(_("Action Mapping"))) {
                ImGui::TextWrapped(_("Action names use the mapping for the clip character tag. Match Nero and Dante separately to DMC4's in-game controller settings; this does not remap the game by itself."));
                size_t action_count = 0;
                const auto* actions = macro_action_choices(action_count);
                size_t button_count = 0;
                const auto* buttons = macro_button_choices(button_count);
                for (uint32_t role = 0; role < MACRO_CHARACTER_ROLE_COUNT; ++role) {
                    ImGui::PushID((int)(1000 + role));
                    ImGui::Text("%s", character_role_label(role));
                    for (uint32_t action_index = 0; action_index < action_count && action_index < MACRO_ACTION_COUNT; ++action_index) {
                        if (!macro_action_valid_for_role(action_index, role)) {
                            continue;
                        }
                        ImGui::PushID((int)action_index);
                        const auto current_button = action_button_map[role][action_index];
                        if (ImGui::BeginCombo(actions[action_index].label, macro_button_label(current_button))) {
                            for (size_t button_index = 0; button_index < button_count; ++button_index) {
                                const bool is_selected = current_button == buttons[button_index].button;
                                if (ImGui::Selectable(buttons[button_index].label, is_selected)) {
                                    action_button_map[role][action_index] = buttons[button_index].button;
                                    if (reload_playback_file()) set_playback_status("Action mapping updated.");
                                }
                                if (is_selected) {
                                    ImGui::SetItemDefaultFocus();
                                }
                            }
                            ImGui::EndCombo();
                        }
                        ImGui::PopID();
                    }
                    ImGui::PopID();
                }
                if (ImGui::Button(_("Reset Action Mapping"))) {
                    for (uint32_t role = 0; role < MACRO_CHARACTER_ROLE_COUNT; ++role) {
                        for (uint32_t action_index = 0; action_index < MACRO_ACTION_COUNT; ++action_index) {
                            action_button_map[role][action_index] = default_action_button_for_role(action_index, role);
                        }
                    }
                    if (reload_playback_file()) set_playback_status("Action mapping restored to default.");
                }
            }

            if (!macro_runtime_ready()) {
                suspend_macro_runtime_for_transition_once();
                ImGui::TextWrapped(_("Macro status: %s"), playback_status);
                ImGui::Unindent(lineIndent);
                ImGui::EndGroup();
                return;
            }

            ImGui::SeparatorText(_("Playback"));
            ImGui::Checkbox(_("Show Macro Playback Overlay"), &playback_overlay_enabled);
            ImGui::SameLine();
            help_marker(_("During playback, show the selected clip, current source line, tick progress, and wait progress directly on the game screen."));
            ImGui::TextWrapped(_("The selected macro file reloads automatically after saving, as long as playback is stopped."));
            ImGui::TextWrapped(_("Play Macro, Load Snapshot + Play Macro, and Load Setup + Play Macro use the selected Macro File and Macro Clip above."));
            if (ImGui::Button(_("Play Macro"))) {
                if (playback_start_busy()) {
                    set_playback_status("Playback already running; Play Macro ignored.");
                }
                else {
                    restart_playback();
                }
            }
            ImGui::SameLine();
            if (ImGui::Button(_("Stop Macro"))) {
                stop_all_input();
            }
            ImGui::Text(_("Macro tick: %u / %u"), playback_frame_index, (uint32_t)playback_frames.size());
            const auto playback_time = format_playback_time(get_playback_elapsed_seconds());
            ImGui::Text(_("Macro time: %s"), playback_time.c_str());
            ImGui::TextWrapped(_("Macro status: %s"), playback_status);

            ImGui::SeparatorText(_("Battle Snapshot"));
            ImGui::Checkbox(_("Restore Resources"), &restore_resources_snapshot);
            int snapshot_delay_ticks = (int)std::min(snapshot_play_delay_ticks, MAX_SNAPSHOT_PLAY_DELAY_TICKS);
            ImGui::TextUnformatted(_("Snapshot Play Delay Ticks"));
            ImGui::SameLine();
            help_marker(_("Delay between loading a Battle Snapshot and starting the selected macro clip."));
            ImGui::SetNextItemWidth(120.0f);
            if (ImGui::InputInt("##SnapshotPlayDelayTicks", &snapshot_delay_ticks)) {
                snapshot_play_delay_ticks = (uint32_t)std::clamp(snapshot_delay_ticks, 0, (int)MAX_SNAPSHOT_PLAY_DELAY_TICKS);
            }
            if (ImGui::Button(_("Capture Snapshot"))) {
                if (playback_start_busy()) {
                    set_playback_status("Playback or practice loading is already running; Capture Snapshot ignored.");
                }
                else if (capture_position_snapshot()) {
                    DISPLAY_MESSAGE("Snapshot captured");
                }
            }
            ImGui::SameLine();
            if (ImGui::Button(_("Load Snapshot"))) {
                if (playback_start_busy()) {
                    set_playback_status("Playback or practice loading is already running; Load Snapshot ignored.");
                }
                else {
                    const uint32_t snapshot_load_result = load_position_snapshot_or_queue_character_switch(INVALID_CLIP_INDEX);
                    if (snapshot_load_result == SNAPSHOT_LOAD_LOADED) {
                        DISPLAY_MESSAGE("Snapshot loaded");
                    }
                }
            }
            ImGui::SameLine();
            if (ImGui::Button(_("Load Snapshot + Play Macro"))) {
                if (playback_start_busy()) {
                    set_playback_status("Playback already running; Load Snapshot + Play ignored.");
                }
                else if (load_snapshot_then_play() && !playback_enabled) {
                    DISPLAY_MESSAGE(snapshot_switch_pending_ticks > 0 ? "Snapshot load queued" : "Snapshot loaded; Macro playback queued");
                }
            }
            ImGui::TextWrapped(_("%s"), position_snapshot_label().c_str());
            if (playback_delay_pending_clip_index != INVALID_CLIP_INDEX && !playback_delay_pending_uses_setup) {
                ImGui::Text(_("Snapshot playback delay: %u"), playback_delay_pending_ticks);
            }
            if (snapshot_switch_pending_ticks > 0) {
                ImGui::Text(_("Snapshot character switch wait: %u"), snapshot_switch_pending_ticks);
            }

            ImGui::SeparatorText(_("Macro Setup"));
            int setup_delay_ticks = (int)std::min(setup_play_delay_ticks, MAX_SNAPSHOT_PLAY_DELAY_TICKS);
            ImGui::TextUnformatted(_("Setup Play Delay Ticks"));
            ImGui::SameLine();
            help_marker(_("Delay between finishing Macro Setup and starting the selected macro clip."));
            ImGui::SetNextItemWidth(120.0f);
            if (ImGui::InputInt("##SetupPlayDelayTicks", &setup_delay_ticks)) {
                setup_play_delay_ticks = (uint32_t)std::clamp(setup_delay_ticks, 0, (int)MAX_SNAPSHOT_PLAY_DELAY_TICKS);
            }
            ImGui::TextWrapped(_("%s"), macro_setup_label().c_str());
        ImGui::Checkbox(_("Include resources when copying Setup"), &copy_setup_resources);
            if (ImGui::Button(_("Copy Current Setup"))) {
                const auto setup_text = export_current_macro_setup();
                if (setup_text.empty()) {
                    set_playback_status("Macro Setup export failed: gameplay is unavailable.");
                }
                else {
                    ImGui::SetClipboardText(setup_text.c_str());
                    set_playback_status("Current Macro Setup copied to clipboard.");
                }
            }
            ImGui::SameLine();
            if (ImGui::Button(_("Load Setup"))) {
                if (playback_start_busy()) {
                    set_playback_status("Playback or practice loading is already running; Load Setup ignored.");
                }
                else if (load_macro_setup(false)) {
                    DISPLAY_MESSAGE("Macro Setup load queued");
                }
            }
            ImGui::SameLine();
            if (ImGui::Button(_("Load Setup + Play Macro"))) {
                if (playback_start_busy()) {
                    set_playback_status("Playback or practice loading is already running; Load Setup + Play ignored.");
                }
                else if (load_macro_setup(true)) {
                    DISPLAY_MESSAGE("Macro Setup load queued");
                }
            }
            ImGui::SameLine();
            help_marker(_("Copy creates a [Setup] block from the current scene. Load Setup reads the selected Macro File, switches character if needed, loads the requested room, waits for native enemies, generates missing enemies, and applies player, enemy, and camera placement. Extra enemies are left alone."));
            if (macro_setup_load_pending()) {
                ImGui::TextWrapped(_("%s"), macro_setup_load_label().c_str());
            }
            if (playback_delay_pending_clip_index != INVALID_CLIP_INDEX && playback_delay_pending_uses_setup) {
                ImGui::Text(_("Setup playback delay: %u"), playback_delay_pending_ticks);
            }

            ImGui::Unindent(lineIndent);
        }
        ImGui::EndGroup();
    }
}

void Macro::handle_hotkey_actions(
    bool restart_pressed,
    bool stop_pressed,
    bool capture_snapshot_pressed,
    bool load_snapshot_pressed,
    bool load_snapshot_play_pressed,
    bool load_setup_pressed,
    bool load_setup_play_pressed) {
    if (!mod_enabled) {
        return;
    }

    if (stop_pressed) {
        stop_all_input();
        DISPLAY_MESSAGE("Macro stopped");
        return;
    }

    if (playback_start_busy()) {
        if (restart_pressed || capture_snapshot_pressed || load_snapshot_pressed || load_snapshot_play_pressed ||
            load_setup_pressed || load_setup_play_pressed) {
            set_playback_status("Playback already running; start request ignored.");
        }
        restart_pressed = false;
        capture_snapshot_pressed = false;
        load_snapshot_pressed = false;
        load_snapshot_play_pressed = false;
        load_setup_pressed = false;
        load_setup_play_pressed = false;
    }

    if (load_setup_play_pressed) {
        if (load_macro_setup(true)) {
            DISPLAY_MESSAGE("Macro Setup load queued");
        }
        return;
    }

    if (load_setup_pressed) {
        if (load_macro_setup(false)) {
            DISPLAY_MESSAGE("Macro Setup load queued");
        }
        return;
    }

    if (load_snapshot_play_pressed) {
        if (load_snapshot_then_play() && !playback_enabled) {
            DISPLAY_MESSAGE(snapshot_switch_pending_ticks > 0 ? "Snapshot load queued" : "Snapshot loaded; Macro playback queued");
        }
        return;
    }

    if (restart_pressed) {
        restart_playback();
        DISPLAY_MESSAGE(playback_enabled ? "Macro playback started" : playback_status);
    }

    if (capture_snapshot_pressed) {
        clear_snapshot_play_delay();
        if (capture_position_snapshot()) {
            DISPLAY_MESSAGE("Battle Snapshot captured");
        }
    }

    if (load_snapshot_pressed) {
        clear_snapshot_play_delay();
        const uint32_t snapshot_load_result = load_position_snapshot_or_queue_character_switch(INVALID_CLIP_INDEX);
        if (snapshot_load_result == SNAPSHOT_LOAD_LOADED) {
            DISPLAY_MESSAGE("Battle Snapshot loaded");
        }
    }
}

void Macro::poll_raw_keyboard(bool trigger_actions) {
    bool restart_pressed = false;
    bool stop_pressed = false;
    bool capture_snapshot_pressed = false;
    bool load_snapshot_pressed = false;
    bool load_snapshot_play_pressed = false;
    bool load_setup_pressed = false;
    bool load_setup_play_pressed = false;
    uint32_t clip_hotkey_index = INVALID_CLIP_INDEX;
    uint32_t clip_hotkey_score = 0;

    for (uint32_t vkey = 1; vkey < 256; ++vkey) {
        const bool is_down = utility::Input::key_down((int)vkey);
        const bool went_down = is_down && !raw_key_down[vkey];
        raw_key_down[vkey] = is_down;

        if (!went_down || !is_scannable_vkey(vkey)) {
            continue;
        }

        if (trigger_actions && capture_hotkey_target != 0) {
            if (!is_game_window_foreground()) {
                continue;
            }
            capture_pending_hotkey(vkey);
            continue;
        }

        if (trigger_actions) {
            if (macro_instance && macro_instance->m_hotkeys.size() >= 7) {
                auto& restart_hotkey = *macro_instance->m_hotkeys[0];
                auto& stop_hotkey = *macro_instance->m_hotkeys[1];
                auto& capture_snapshot_hotkey = *macro_instance->m_hotkeys[2];
                auto& load_snapshot_hotkey = *macro_instance->m_hotkeys[3];
                auto& load_snapshot_play_hotkey = *macro_instance->m_hotkeys[4];
                auto& load_setup_hotkey = *macro_instance->m_hotkeys[5];
                auto& load_setup_play_hotkey = *macro_instance->m_hotkeys[6];

                restart_pressed |= hotkey_message_matches(restart_hotkey, vkey);
                stop_pressed |= hotkey_message_matches(stop_hotkey, vkey);
                capture_snapshot_pressed |= hotkey_message_matches(capture_snapshot_hotkey, vkey);
                load_snapshot_pressed |= hotkey_message_matches(load_snapshot_hotkey, vkey);
                load_snapshot_play_pressed |= hotkey_message_matches(load_snapshot_play_hotkey, vkey);
                load_setup_pressed |= hotkey_message_matches(load_setup_hotkey, vkey);
                load_setup_play_pressed |= hotkey_message_matches(load_setup_play_hotkey, vkey);

                restart_pressed |= vkey == DEFAULT_RESTART_VKEY && !any_hotkey_modifier_down() && hotkey_is_default_or_unbound(restart_hotkey, DEFAULT_RESTART_VKEY);
                stop_pressed |= vkey == DEFAULT_STOP_VKEY && !any_hotkey_modifier_down() && hotkey_is_default_or_unbound(stop_hotkey, DEFAULT_STOP_VKEY);
                capture_snapshot_pressed |= vkey == DEFAULT_CAPTURE_SNAPSHOT_VKEY && !any_hotkey_modifier_down() && hotkey_is_default_or_unbound(capture_snapshot_hotkey, DEFAULT_CAPTURE_SNAPSHOT_VKEY);
                load_snapshot_pressed |= vkey == DEFAULT_LOAD_SNAPSHOT_VKEY && !any_hotkey_modifier_down() && hotkey_is_default_or_unbound(load_snapshot_hotkey, DEFAULT_LOAD_SNAPSHOT_VKEY);
                load_snapshot_play_pressed |= vkey == DEFAULT_LOAD_SNAPSHOT_PLAY_VKEY && !any_hotkey_modifier_down() &&
                    hotkey_is_default_or_unbound(load_snapshot_play_hotkey, DEFAULT_LOAD_SNAPSHOT_PLAY_VKEY);
            }
            else {
                restart_pressed |= vkey == DEFAULT_RESTART_VKEY && !any_hotkey_modifier_down();
                stop_pressed |= vkey == DEFAULT_STOP_VKEY && !any_hotkey_modifier_down();
                capture_snapshot_pressed |= vkey == DEFAULT_CAPTURE_SNAPSHOT_VKEY && !any_hotkey_modifier_down();
                load_snapshot_pressed |= vkey == DEFAULT_LOAD_SNAPSHOT_VKEY && !any_hotkey_modifier_down();
                load_snapshot_play_pressed |= vkey == DEFAULT_LOAD_SNAPSHOT_PLAY_VKEY && !any_hotkey_modifier_down();
            }

            const uint32_t current_role = current_player_character_role();
            for (uint32_t clip_index = 0; clip_index < playback_clips.size(); ++clip_index) {
                const auto& binds = playback_clips[clip_index].hotkey_binds;
                if (clip_matches_character_role(playback_clips[clip_index], current_role) &&
                    hotkey_binds_match_message(binds, vkey) && binds.size() > clip_hotkey_score) {
                    clip_hotkey_index = clip_index;
                    clip_hotkey_score = (uint32_t)binds.size();
                }
            }
        }
    }

    if (trigger_actions) {
        if (!is_game_window_foreground()) {
            restart_pressed = false;
            capture_snapshot_pressed = false;
            load_snapshot_pressed = false;
            load_snapshot_play_pressed = false;
            load_setup_pressed = false;
            load_setup_play_pressed = false;
            clip_hotkey_index = INVALID_CLIP_INDEX;
        }

        handle_hotkey_actions(
            restart_pressed,
            stop_pressed,
            capture_snapshot_pressed,
            load_snapshot_pressed,
            load_snapshot_play_pressed,
            load_setup_pressed,
            load_setup_play_pressed);
        if (!restart_pressed && !stop_pressed && !capture_snapshot_pressed && !load_snapshot_pressed &&
            !load_snapshot_play_pressed && !load_setup_pressed && !load_setup_play_pressed &&
            clip_hotkey_index != INVALID_CLIP_INDEX) {
            if (playback_start_busy()) {
                set_playback_status("Playback already running; clip hotkey ignored.");
            }
            else {
                restart_playback_clip(clip_hotkey_index);
                DISPLAY_MESSAGE(playback_enabled ? "Macro clip playback started" : playback_status);
            }
        }
    }
}

void Macro::poll_gamepad_hotkeys(cPeripheral* peripheral, bool trigger_actions) {
    if (!trigger_actions) {
        gamepad_hotkey_chord_state = 0;
        gamepad_hotkey_raw_buttons = 0;
        return;
    }

    if (!peripheral && capture_gamepad_hotkey_target == 0) {
        return;
    }

    uint32_t player_index = 0;
    if (peripheral && !read_peripheral_player_index_safe(peripheral, player_index)) {
        gamepad_hotkey_chord_state = 0;
        return;
    }

    if (player_index != 0) {
        return;
    }

    uint32_t buttons = 0;
    if (!read_gamepad_buttons_safe(buttons)) {
        gamepad_hotkey_chord_state = 0;
        gamepad_hotkey_raw_buttons = 0;
        return;
    }

    const uint32_t pressed_buttons = buttons & ~gamepad_hotkey_raw_buttons;
    gamepad_hotkey_raw_buttons = buttons;
    const auto now = std::chrono::steady_clock::now();
    const bool hotkey_context = gamepad_hotkeys_enabled || capture_gamepad_hotkey_target != 0;
    const bool prefix_active = gamepad_hotkey_prefix_active(buttons, now);

    if (hotkey_context) {
        uint32_t consume_buttons = buttons & PAD_BUTTON_SELECT;
        if (prefix_active) {
            consume_buttons |= buttons & (configured_gamepad_hotkey_button_mask() | clip_gamepad_hotkey_button_mask());
        }
        consume_gamepad_hotkey_buttons(peripheral, consume_buttons);
    }

    if (capture_gamepad_hotkey_target != 0) {
        if (!prefix_active) {
            return;
        }

        uint32_t captured_button = first_valid_gamepad_hotkey_button(pressed_buttons);

        consume_gamepad_hotkey_buttons(peripheral, (buttons & PAD_BUTTON_SELECT) | (buttons & captured_button));
        if (captured_button == 0) {
            return;
        }

        const uint32_t target_index = capture_gamepad_hotkey_target - 1;
        if (target_index < GAMEPAD_HOTKEY_COUNT) {
            gamepad_hotkey_buttons[target_index] =
                sanitize_gamepad_hotkey_button(captured_button, DEFAULT_GAMEPAD_HOTKEY_BUTTONS[target_index]);
            set_playback_status("Gamepad hotkey updated.");
        }
        capture_gamepad_hotkey_target = 0;
        return;
    }

    if (!gamepad_hotkeys_enabled || capture_hotkey_target != 0) {
        gamepad_hotkey_chord_state = 0;
        return;
    }

    const uint32_t chord_buttons = gamepad_hotkey_buttons_from_rolling_chord(buttons, pressed_buttons, now);
    uint32_t clip_hotkey_index = INVALID_CLIP_INDEX;
    uint32_t clip_hotkey_button = 0;
    if (chord_buttons != 0 && is_game_window_foreground()) {
        const uint32_t current_role = current_player_character_role();
        for (uint32_t clip_index = 0; clip_index < playback_clips.size(); ++clip_index) {
            const auto& clip = playback_clips[clip_index];
            if (clip_matches_character_role(clip, current_role) && clip.gamepad_hotkey_button != 0 &&
                (chord_buttons & clip.gamepad_hotkey_button) != 0) {
                clip_hotkey_index = clip_index;
                clip_hotkey_button = clip.gamepad_hotkey_button;
                break;
            }
        }
    }

    if (clip_hotkey_index != INVALID_CLIP_INDEX) {
        consume_gamepad_hotkey_buttons(peripheral, (buttons & PAD_BUTTON_SELECT) | (buttons & clip_hotkey_button));
        if (playback_start_busy()) {
            set_playback_status("Playback already running; clip hotkey ignored.");
        }
        else {
            restart_playback_clip(clip_hotkey_index);
            DISPLAY_MESSAGE(playback_enabled ? "Macro clip playback started" : playback_status);
        }
        return;
    }

    const uint32_t chord_actions = gamepad_hotkey_actions_from_rolling_chord(buttons, pressed_buttons, now);
    if (chord_actions != 0) {
        consume_gamepad_hotkey_buttons(peripheral, (buttons & PAD_BUTTON_SELECT) | (buttons & gamepad_hotkey_buttons_from_actions(chord_actions)));
    }

    uint32_t pressed_actions = chord_actions & ~gamepad_hotkey_chord_state;
    gamepad_hotkey_chord_state = chord_actions;

    if (pressed_actions == 0) {
        return;
    }

    bool restart_pressed = (pressed_actions & GAMEPAD_HOTKEY_ACTION_PLAY) != 0;
    bool stop_pressed = (pressed_actions & GAMEPAD_HOTKEY_ACTION_STOP) != 0;
    bool capture_snapshot_pressed = (pressed_actions & GAMEPAD_HOTKEY_ACTION_CAPTURE_SNAPSHOT) != 0;
    bool load_snapshot_pressed = (pressed_actions & GAMEPAD_HOTKEY_ACTION_LOAD_SNAPSHOT) != 0;
    bool load_snapshot_play_pressed = (pressed_actions & GAMEPAD_HOTKEY_ACTION_LOAD_SNAPSHOT_PLAY) != 0;
    bool load_setup_pressed = (pressed_actions & GAMEPAD_HOTKEY_ACTION_LOAD_SETUP) != 0;
    bool load_setup_play_pressed = (pressed_actions & GAMEPAD_HOTKEY_ACTION_LOAD_SETUP_PLAY) != 0;

    if (!is_game_window_foreground()) {
        restart_pressed = false;
        capture_snapshot_pressed = false;
        load_snapshot_pressed = false;
        load_snapshot_play_pressed = false;
        load_setup_pressed = false;
        load_setup_play_pressed = false;
    }

    if (playback_start_busy()) {
        restart_pressed = false;
        load_snapshot_play_pressed = false;
        load_setup_pressed = false;
        load_setup_play_pressed = false;
    }

    handle_hotkey_actions(
        restart_pressed,
        stop_pressed,
        capture_snapshot_pressed,
        load_snapshot_pressed,
        load_snapshot_play_pressed,
        load_setup_pressed,
        load_setup_play_pressed);
}

void Macro::check_hotkeys() {
    ensure_keyboard_hotkeys(m_hotkeys);
    ensure_keyboard_hotkey_binds(m_hotkeys);
    if (!mod_enabled) {
        if (capture_hotkey_target != 0) {
            capture_hotkey_target = 0;
            for (auto& hotkey : m_hotkeys) {
                if (hotkey) {
                    hotkey->m_setting = false;
                }
            }
        }
        capture_gamepad_hotkey_target = 0;
        poll_raw_keyboard(false);
        return;
    }

    poll_raw_keyboard(true);
}

void Macro::on_update_input(utility::Input& input) {
    (void)input;
    ensure_keyboard_hotkeys(m_hotkeys);
    ensure_keyboard_hotkey_binds(m_hotkeys);
}

bool Macro::on_message(HWND wnd, UINT message, WPARAM w_param, LPARAM l_param) {
    (void)wnd;

    if (message != WM_KEYDOWN && message != WM_SYSKEYDOWN) {
        return true;
    }

    if ((l_param & (1 << 30)) != 0) {
        return true;
    }

    if (mod_enabled && capture_hotkey_target != 0 && w_param < 256) {
        capture_pending_hotkey((uint32_t)w_param);
    }

    return true;
}

void Macro::on_config_load(const utility::Config& cfg) {
    cancel_pending_hook_action();
    ensure_keyboard_hotkeys(m_hotkeys);
    // Legacy keyboard_macro_* keys are intentionally preserved so existing tester configs keep working.
    mod_enabled = cfg.get<bool>("keyboard_macro_enabled").value_or(false);
    playback_enabled = false;
    clear_playback_timer();
    loaded_playback_path[0] = '\0';
    restart_vkey = std::clamp(cfg.get<uint32_t>("keyboard_macro_restart_vkey").value_or(DEFAULT_RESTART_VKEY), 1u, 255u);
    stop_vkey = std::clamp(cfg.get<uint32_t>("keyboard_macro_stop_vkey").value_or(DEFAULT_STOP_VKEY), 1u, 255u);
    capture_snapshot_vkey = std::clamp(cfg.get<uint32_t>("keyboard_macro_capture_snapshot_vkey").value_or(DEFAULT_CAPTURE_SNAPSHOT_VKEY), 1u, 255u);
    load_snapshot_vkey = std::clamp(cfg.get<uint32_t>("keyboard_macro_load_snapshot_vkey").value_or(DEFAULT_LOAD_SNAPSHOT_VKEY), 1u, 255u);
    load_snapshot_play_vkey =
        std::clamp(cfg.get<uint32_t>("keyboard_macro_load_snapshot_play_vkey").value_or(DEFAULT_LOAD_SNAPSHOT_PLAY_VKEY), 1u, 255u);
    snapshot_play_delay_ticks = std::min(
        cfg.get<uint32_t>("keyboard_macro_snapshot_play_delay_ticks").value_or(DEFAULT_SNAPSHOT_PLAY_DELAY_TICKS),
        MAX_SNAPSHOT_PLAY_DELAY_TICKS);
    setup_play_delay_ticks = std::min(
        cfg.get<uint32_t>("macro_setup_play_delay_ticks").value_or(DEFAULT_SNAPSHOT_PLAY_DELAY_TICKS),
        MAX_SNAPSHOT_PLAY_DELAY_TICKS);
    restore_resources_snapshot = cfg.get<bool>("keyboard_macro_restore_resources").value_or(false);
    gamepad_hotkeys_enabled = cfg.get<bool>("keyboard_macro_gamepad_hotkeys").value_or(false);
    playback_overlay_enabled = cfg.get<bool>("keyboard_macro_playback_overlay").value_or(true);
    gamepad_hotkey_buttons[0] = sanitize_gamepad_hotkey_button(
        cfg.get<uint32_t>("keyboard_macro_gamepad_play_button").value_or(DEFAULT_GAMEPAD_HOTKEY_BUTTONS[0]),
        DEFAULT_GAMEPAD_HOTKEY_BUTTONS[0]);
    gamepad_hotkey_buttons[1] = sanitize_gamepad_hotkey_button(
        cfg.get<uint32_t>("keyboard_macro_gamepad_stop_button").value_or(DEFAULT_GAMEPAD_HOTKEY_BUTTONS[1]),
        DEFAULT_GAMEPAD_HOTKEY_BUTTONS[1]);
    gamepad_hotkey_buttons[2] = sanitize_gamepad_hotkey_button(
        cfg.get<uint32_t>("keyboard_macro_gamepad_capture_snapshot_button").value_or(DEFAULT_GAMEPAD_HOTKEY_BUTTONS[2]),
        DEFAULT_GAMEPAD_HOTKEY_BUTTONS[2]);
    gamepad_hotkey_buttons[3] = sanitize_gamepad_hotkey_button(
        cfg.get<uint32_t>("keyboard_macro_gamepad_load_snapshot_button").value_or(DEFAULT_GAMEPAD_HOTKEY_BUTTONS[3]),
        DEFAULT_GAMEPAD_HOTKEY_BUTTONS[3]);
    gamepad_hotkey_buttons[4] = sanitize_gamepad_hotkey_button(
        cfg.get<uint32_t>("keyboard_macro_gamepad_load_snapshot_play_button").value_or(DEFAULT_GAMEPAD_HOTKEY_BUTTONS[4]),
        DEFAULT_GAMEPAD_HOTKEY_BUTTONS[4]);
    gamepad_hotkey_buttons[5] = sanitize_gamepad_hotkey_button(
        cfg.get<uint32_t>("macro_gamepad_load_setup_button").value_or(DEFAULT_GAMEPAD_HOTKEY_BUTTONS[5]),
        DEFAULT_GAMEPAD_HOTKEY_BUTTONS[5]);
    gamepad_hotkey_buttons[6] = sanitize_gamepad_hotkey_button(
        cfg.get<uint32_t>("macro_gamepad_load_setup_play_button").value_or(DEFAULT_GAMEPAD_HOTKEY_BUTTONS[6]),
        DEFAULT_GAMEPAD_HOTKEY_BUTTONS[6]);
    size_t action_count = 0;
    const auto* actions = macro_action_choices(action_count);
    for (uint32_t role = 0; role < MACRO_CHARACTER_ROLE_COUNT; ++role) {
        for (uint32_t action_index = 0; action_index < action_count && action_index < MACRO_ACTION_COUNT; ++action_index) {
            const char* config_key = role == MACRO_CHARACTER_NERO ?
                actions[action_index].nero_config_key : actions[action_index].dante_config_key;
            const uint32_t default_button = default_action_button_for_role(action_index, role);
            if (!config_key) {
                action_button_map[role][action_index] = 0;
                continue;
            }
            action_button_map[role][action_index] = sanitize_macro_button(
                cfg.get<uint32_t>(config_key).value_or(default_button),
                default_button);
        }
    }
    if (m_hotkeys.size() >= 7) {
        if (!cfg.get("keyboard_macro_restart_key")) {
            m_hotkeys[0]->m_default_keys = { restart_vkey };
        }
        if (!cfg.get("keyboard_macro_stop_clear_key")) {
            m_hotkeys[1]->m_default_keys = { stop_vkey };
        }
        if (!cfg.get("keyboard_macro_capture_snapshot_key")) {
            m_hotkeys[2]->m_default_keys = { capture_snapshot_vkey };
        }
        if (!cfg.get("keyboard_macro_load_snapshot_key")) {
            m_hotkeys[3]->m_default_keys = { load_snapshot_vkey };
        }
        if (!cfg.get("keyboard_macro_load_snapshot_play_key")) {
            m_hotkeys[4]->m_default_keys = { load_snapshot_play_vkey };
        }
    }
    refresh_playback_file_choices();

    const auto saved_path = cfg.get("keyboard_macro_playback_path").value_or(DEFAULT_PLAYBACK_FILE);
    const auto custom_path = cfg.get("keyboard_macro_custom_path").value_or(saved_path);
    strncpy_s(playback_path, custom_path.c_str(), _TRUNCATE);
    selected_clip_index = cfg.get<uint32_t>("keyboard_macro_clip_index").value_or(0u);
    loaded_clip_index = INVALID_CLIP_INDEX;

    uint32_t inferred_slot = PLAYBACK_SLOT_MAIN;
    if (infer_playback_slot_from_path(saved_path, inferred_slot)) {
        playback_slot = inferred_slot;
    }
    else {
        playback_slot = PLAYBACK_SLOT_CUSTOM;
    }

    load_playback_file();
    reset_input_state();
    update_input_active();
}

void Macro::on_config_save(utility::Config& cfg) {
    // Save legacy keyboard_macro_* keys for compatibility with earlier macro test builds.
    cfg.set<bool>("keyboard_macro_enabled", mod_enabled);
    ensure_keyboard_hotkeys(m_hotkeys);
    if (m_hotkeys.size() >= 7) {
        if (!m_hotkeys[0]->m_binds.empty()) {
            restart_vkey = m_hotkeys[0]->m_binds.back();
        }
        if (!m_hotkeys[1]->m_binds.empty()) {
            stop_vkey = m_hotkeys[1]->m_binds.back();
        }
        if (!m_hotkeys[2]->m_binds.empty()) {
            capture_snapshot_vkey = m_hotkeys[2]->m_binds.back();
        }
        if (!m_hotkeys[3]->m_binds.empty()) {
            load_snapshot_vkey = m_hotkeys[3]->m_binds.back();
        }
        if (!m_hotkeys[4]->m_binds.empty()) {
            load_snapshot_play_vkey = m_hotkeys[4]->m_binds.back();
        }
    }
    cfg.set<uint32_t>("keyboard_macro_restart_vkey", restart_vkey);
    cfg.set<uint32_t>("keyboard_macro_stop_vkey", stop_vkey);
    cfg.set<uint32_t>("keyboard_macro_capture_snapshot_vkey", capture_snapshot_vkey);
    cfg.set<uint32_t>("keyboard_macro_load_snapshot_vkey", load_snapshot_vkey);
    cfg.set<uint32_t>("keyboard_macro_load_snapshot_play_vkey", load_snapshot_play_vkey);
    cfg.set<uint32_t>("keyboard_macro_snapshot_play_delay_ticks", snapshot_play_delay_ticks);
    cfg.set<uint32_t>("macro_setup_play_delay_ticks", setup_play_delay_ticks);
    cfg.set<bool>("keyboard_macro_restore_resources", restore_resources_snapshot);
    cfg.set<bool>("keyboard_macro_gamepad_hotkeys", gamepad_hotkeys_enabled);
    cfg.set<bool>("keyboard_macro_playback_overlay", playback_overlay_enabled);
    cfg.set<uint32_t>("keyboard_macro_gamepad_play_button", gamepad_hotkey_buttons[0]);
    cfg.set<uint32_t>("keyboard_macro_gamepad_stop_button", gamepad_hotkey_buttons[1]);
    cfg.set<uint32_t>("keyboard_macro_gamepad_capture_snapshot_button", gamepad_hotkey_buttons[2]);
    cfg.set<uint32_t>("keyboard_macro_gamepad_load_snapshot_button", gamepad_hotkey_buttons[3]);
    cfg.set<uint32_t>("keyboard_macro_gamepad_load_snapshot_play_button", gamepad_hotkey_buttons[4]);
    cfg.set<uint32_t>("macro_gamepad_load_setup_button", gamepad_hotkey_buttons[5]);
    cfg.set<uint32_t>("macro_gamepad_load_setup_play_button", gamepad_hotkey_buttons[6]);
    size_t action_count = 0;
    const auto* actions = macro_action_choices(action_count);
    for (uint32_t role = 0; role < MACRO_CHARACTER_ROLE_COUNT; ++role) {
        for (uint32_t action_index = 0; action_index < action_count && action_index < MACRO_ACTION_COUNT; ++action_index) {
            const char* config_key = role == MACRO_CHARACTER_NERO ?
                actions[action_index].nero_config_key : actions[action_index].dante_config_key;
            if (config_key) {
                cfg.set<uint32_t>(config_key, action_button_map[role][action_index]);
            }
        }
    }
    cfg.set<uint32_t>("keyboard_macro_slot", playback_slot);
    cfg.set<uint32_t>("keyboard_macro_clip_index", selected_clip_index);
    cfg.set("keyboard_macro_custom_path", playback_path);
    cfg.set("keyboard_macro_playback_path", get_selected_playback_path_text());
}
