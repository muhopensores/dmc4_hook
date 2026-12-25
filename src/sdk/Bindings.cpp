#include "Bindings.hpp"
#include "CharacterFiles.hpp"
#include "Clones.hpp"
#include "Pad.hpp"
#include "Players.hpp"
#include "uPlayer.hpp"
#include "ConfigFile.hpp"
#include "Devil4.hpp"
#include "PlayerTypes.hpp"
#include "Save.hpp"
#include "../utility/FunctionHook.hpp"
#include <windows.h>
#include <spdlog/spdlog.h>
#include <cctype>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#undef naked
#define naked __declspec(naked)

namespace bindings {
namespace {

constexpr const char* kFile = "dmc4_hook_bindings.ini";
constexpr uintptr_t kSetInterface = 0x7A91E0;   // uPlayer::setInterface (thiscall)
constexpr uintptr_t kCamX = 0x421DD0;           // cCameraPlayer::moveRightStickAxisX (esi = camera): KB 19 / 20
constexpr uintptr_t kCamY = 0x4223B0;           // cCameraPlayer::moveRightStickAxisY: KB 21 / 22 / 24, pad 16
constexpr uintptr_t kBossCamY = 0x4C9350;       // uCameraBoss::moveRightStickAxisY: the same
constexpr uintptr_t kBuildBlock = 0x49F8F0;     // the save block from sSave (eax = block, edx = sSave)

// the slots the game reads from the other character's block (Vibed/RE/key_config.md section 3)
constexpr int kStyleFirst = 7, kStyleLast = 11;   // style action, Trickster / Gunslinger / Swordmaster / Royalguard
constexpr int kGrabFirst = 5, kGrabLast = 6;      // Devil Bringer, Exceed

struct Binding {
    uint32_t pad = 0, key = 0, with = 0;
};
struct Stored {
    Set set{};
    bool made = false;   // defaults made or read from the file
    // R2: the character's actions (its character file's, read once), the file's defaults beside them (save() writes only
    // what differs), and the ini's overrides by id (kept for actions the character file doesn't have, to rewrite them)
    std::vector<Action> actions, defaults;
    std::vector<std::vector<uint32_t>> pad_else, key_else;   // per action: its other defaults, in order
    bool actions_made = false;
    bool settled = false;   // the actions' defaults checked against the set (settle_actions)
    std::map<std::string, Binding> overrides;
};
std::map<std::string, Stored> g_store;   // by lower-case character name (sections of characters not registered kept)
CRITICAL_SECTION g_lock;                 // a swap in sSave, and the save block builder
bool g_installed = false;
bool g_loaded = false;
std::unique_ptr<FunctionHook> g_set_interface, g_cam_x, g_cam_y, g_boss_cam_y, g_build;
uintptr_t g_set_interface_fn = 0, g_cam_x_fn = 0, g_cam_y_fn = 0, g_boss_cam_y_fn = 0, g_build_fn = 0;

std::string key_of(const char* name) {
    std::string s = name ? name : "";
    for (char& ch : s) ch = (char)std::tolower((unsigned char)ch);
    return s;
}

Set& block_set(kButtonData& b) { return *reinterpret_cast<Set*>(&b); }
static_assert(sizeof(kButtonData) == sizeof(Set));

void load_file() {
    g_loaded = true;
    std::ifstream in(kFile);
    if (!in) return;
    std::string line, section;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line[start] == ';' || line[start] == '#') continue;
        if (line[start] == '[') {
            const size_t end = line.find(']', start);
            section = end == std::string::npos ? "" : key_of(line.substr(start + 1, end - start - 1).c_str());
            continue;
        }
        const size_t eq = line.find('=');
        if (section.empty() || eq == std::string::npos) continue;
        std::string key = line.substr(start, eq - start);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        std::istringstream values(line.substr(eq + 1));
        Stored& st = g_store[section];
        if (key.rfind("action.", 0) == 0) {   // action.<id> = pad key with
            Binding b;
            std::string with;
            std::string v;
            if (values >> v) b.pad = (uint32_t)std::strtoul(v.c_str(), nullptr, 0);
            if (values >> v) b.key = (uint32_t)std::strtoul(v.c_str(), nullptr, 0);
            if (values >> with) b.with = with_bits(with.c_str());
            st.overrides[key.substr(7)] = b;
            continue;
        }
        uint32_t* dst = key == "pad" ? st.set.pad : key == "keys" ? st.set.keys : nullptr;
        const int n = key == "pad" ? kPad : kKeys;
        if (!dst) {
            spdlog::warn("Bindings: {}: [{}] unknown key {}", kFile, section, key);
            continue;
        }
        std::string v;
        int i = 0;
        while (i < n && values >> v) dst[i++] = (uint32_t)std::strtoul(v.c_str(), nullptr, 0);
        if (i != n) spdlog::warn("Bindings: {}: [{}] {} has {} values, {} expected (the rest 0)", kFile, section, key, i, n);
        st.made = true;
    }
}

// A non-base character's defaults: its base's set (as the save holds it now), minus its character file's unused slots
void make_defaults(int character, Stored& st) {
    sSave* save = sSave::instance();
    if (!save) return;
    const int base = player_types::base(character);
    st.set = block_set(player_types::is_nero_base(base) ? save->mNero.mBtn : save->mDante.mBtn);
    character_files::Files f;
    character_files::load(player_types::name(character), base, f);
    for (const int i : f.buttons_unused) {
        if (i >= 0 && i < kPad) st.set.pad[i] = 0;
        if (i >= 0 && i < kKeys) st.set.keys[i] = 0;
    }
    st.made = true;
}

// Around the game's readers: the set into both sSave blocks, then back. Nested calls (none known) keep the outer one.
struct Swap {
    Set saved_dante{}, saved_nero{};
    bool on = false;
};
int g_depth = 0;

// true when it took the lock (swap_out must follow)
bool swap_in(uintptr_t player, Swap& s) {
    if (!player) return false;
    Set eff;
    if (!effective(player, eff)) return false;
    sSave* save = sSave::instance();
    if (!save) return false;
    EnterCriticalSection(&g_lock);
    if (g_depth++ == 0) {
        s.saved_dante = block_set(save->mDante.mBtn);
        s.saved_nero = block_set(save->mNero.mBtn);
        block_set(save->mDante.mBtn) = eff;
        block_set(save->mNero.mBtn) = eff;
        s.on = true;
    }
    return true;
}

void swap_out(Swap& s) {
    if (s.on) {
        if (sSave* save = sSave::instance()) {
            block_set(save->mDante.mBtn) = s.saved_dante;
            block_set(save->mNero.mBtn) = s.saved_nero;
        }
    }
    --g_depth;
    LeaveCriticalSection(&g_lock);
}

void __fastcall set_interface(uintptr_t player, void*) {
    Swap s;
    const bool entered = swap_in(player, s);
    reinterpret_cast<void(__fastcall*)(uintptr_t, void*)>(g_set_interface_fn)(player, nullptr);
    if (entered) swap_out(s);
}

// the camera's readers: player 1's set (they read sMediator::mpPlayer's mPlayerID)
Swap g_cam_swap;
bool g_cam_entered = false;
void __cdecl cam_in() {
    g_cam_swap = Swap{};
    g_cam_entered = swap_in(reinterpret_cast<uintptr_t>(devil4_sdk::get_local_player()), g_cam_swap);
}
void __cdecl cam_out() {
    if (g_cam_entered) swap_out(g_cam_swap);
    g_cam_entered = false;
}

naked void cam_x_detour() {
    __asm {
        pushad
        call cam_in
        popad
        call dword ptr [g_cam_x_fn]
        pushad
        call cam_out
        popad
        ret
    }
}
naked void cam_y_detour() {
    __asm {
        pushad
        call cam_in
        popad
        call dword ptr [g_cam_y_fn]
        pushad
        call cam_out
        popad
        ret
    }
}
naked void boss_cam_y_detour() {
    __asm {
        pushad
        call cam_in
        popad
        call dword ptr [g_boss_cam_y_fn]
        pushad
        call cam_out
        popad
        ret
    }
}

void __cdecl build_lock() { EnterCriticalSection(&g_lock); }
void __cdecl build_unlock() { LeaveCriticalSection(&g_lock); }
// eax = block, edx = sSave, returns eax
naked void build_detour() {
    __asm {
        push eax
        push ecx
        push edx
        call build_lock
        pop edx
        pop ecx
        pop eax
        call dword ptr [g_build_fn]
        push eax
        push ecx
        push edx
        call build_unlock
        pop edx
        pop ecx
        pop eax
        ret
    }
}

bool hook(std::unique_ptr<FunctionHook>& h, uintptr_t at, void* detour, uintptr_t& original, const char* what) {
    auto fh = std::make_unique<FunctionHook>(at, detour);
    if (!fh->create()) {
        spdlog::error("Bindings: no hook at {:x} ({})", at, what);
        return false;
    }
    original = fh->get_original();
    h = std::move(fh);
    return true;
}

// ---- R2: actions ----
Stored* stored_for(int character) {
    const char* name = player_types::name(character);
    if (!name) return nullptr;
    if (!g_loaded) load_file();
    return &g_store[key_of(name)];
}

void copy_text(char* dst, size_t n, const std::string& s) {
    std::strncpy(dst, s.c_str(), n - 1);
    dst[n - 1] = 0;
}

void ensure_actions(int character, Stored& st) {
    if (st.actions_made) return;
    st.actions_made = true;
    character_files::Files f;
    character_files::load(player_types::name(character), player_types::base(character), f);
    for (const auto& a : f.button_actions) {
        if ((int)st.actions.size() >= kMaxActions) {
            spdlog::warn("Bindings: {}: over {} actions; {} left out", player_types::name(character), kMaxActions, a.id);
            break;
        }
        Action act{};
        copy_text(act.id, sizeof act.id, a.id);
        copy_text(act.label, sizeof act.label, a.label.empty() ? a.id : a.label);
        act.pad = a.pad;
        act.key = a.key;
        act.with = with_bits(a.with.c_str());
        act.bindable = a.bindable;
        st.defaults.push_back(act);
        st.pad_else.push_back(a.pad_else);
        st.key_else.push_back(a.key_else);
        const auto o = st.overrides.find(a.id);
        if (a.bindable && o != st.overrides.end()) {
            act.pad = o->second.pad;
            act.key = o->second.key;
            act.with = o->second.with;
        }
        st.actions.push_back(act);
    }
}

// Is `value` on the character's set or on an action but `self`, so that both would fire together (the key-config pages'
// rule: equal, and the same chord)? fixed: count the actions off the pages too.
bool taken(const Stored& st, size_t self, bool keys, uint32_t value, bool fixed) {
    const uint32_t with = st.actions[self].with;
    if (!with) {
        for (int i = 0; i < (keys ? kKeys : kPad); ++i) {
            if (keys ? st.set.keys[i] == value : (st.set.pad[i] & value) != 0) return true;
        }
    }
    for (size_t i = 0; i < st.actions.size(); ++i) {
        const Action& other = st.actions[i];
        if (i == self || other.with != with || (!other.bindable && !fixed)) continue;
        if (keys ? other.key == value : (other.pad & value) != 0) return true;
    }
    return false;
}

// The actions' defaults are fixed in the character file, the set is the player's own Dante / Nero layout: where a default
// is on a button that layout uses (Ryu's bow and the stock lock-on, both R1), the action takes its first free pad_else /
// key_else, else any free button, else none. Actions the player bound stay. save() keeps what was picked.
void settle_actions(Stored& st) {
    if (st.settled || !st.made || !st.actions_made) return;
    st.settled = true;
    constexpr uint32_t kSparePad[] = {0x800, 0x400, 0x200, 0x100, 0x2000, 0x80, 0x20, 0x10, 0x40,
                                      0x1000, 0x8000, 0x4000, 0x1};
    const char* const kSpareKeys = "EQRFCXZTGBHUYLMNOP1234567890IJKVWASD";
    for (const bool keys : {false, true}) {
        // the clashing ones off first, so that a button one of them leaves is free for another
        std::vector<size_t> moving;
        for (size_t i = 0; i < st.actions.size(); ++i) {
            Action& act = st.actions[i];
            uint32_t& value = keys ? act.key : act.pad;
            if (!act.bindable || !value || st.overrides.count(act.id) || !taken(st, i, keys, value, false)) continue;
            value = 0;
            moving.push_back(i);
        }
        for (const size_t i : moving) {
            std::vector<uint32_t> choices = keys ? st.key_else[i] : st.pad_else[i];
            if (keys) for (const char* key = kSpareKeys; *key; ++key) choices.push_back((uint32_t)*key);
            else choices.insert(choices.end(), std::begin(kSparePad), std::end(kSparePad));
            Action& act = st.actions[i];
            uint32_t& value = keys ? act.key : act.pad;
            for (const uint32_t choice : choices) {
                if (!choice || taken(st, i, keys, choice, true)) continue;
                value = choice;
                break;
            }
            spdlog::info("Bindings: {}: its default {} is in use, {:#x} instead", act.id, keys ? "key" : "pad button", value);
        }
    }
}

std::vector<Action>* actions_of(int character) {
    Stored* st = stored_for(character);
    if (!st) return nullptr;
    ensure_actions(character, *st);
    settle_actions(*st);
    return &st->actions;
}

struct Word {
    uint32_t on = 0, trg = 0;
};
std::unordered_map<uintptr_t, Word> g_words;   // by player (rebuilt every tick from his inputs: nothing to roll back)

bool key_bit(const uint32_t* bits, uint32_t vk) { return vk && vk < 256 && ((bits[vk >> 5] >> (vk & 31)) & 1); }

void action_tick(uintptr_t player, void*) {
    if (clones::owner_of(player)) return;   // a clone replays its owner's interface
    const std::vector<Action>* acts = actions_of(player_types::of(player));
    if (!acts || acts->empty()) {
        g_words.erase(player);
        return;
    }
    const uPlayer* p = reinterpret_cast<const uPlayer*>(player);
    const uint32_t pad_on = p->mPeripheral.mPadBtnOn, pad_trg = p->mPeripheral.mPadBtnTrg, held = p->mInterface.mBtnOn;
    const sKeyboard* kb = player_info::has_keyboard(player) ? *reinterpret_cast<sKeyboard**>(0xE559C0) : nullptr;
    Word w;
    for (size_t i = 0; i < acts->size(); ++i) {
        const Action& a = (*acts)[i];
        if (a.with && (held & a.with) != a.with) continue;
        const bool on = (pad_on & a.pad) || (kb && key_bit(kb->mState.on, a.key));
        const bool trg = (pad_trg & a.pad) || (kb && key_bit(kb->mState.trg, a.key));
        if (on) w.on |= 1u << i;
        if (trg) w.trg |= 1u << i;
    }
    g_words[player] = w;
}

const char* const kWithNames[] = {"melee", "gun", "jump", "taunt", "lockon", "target", "dt", "change_melee", "change_gun",
                                  "style", "grab"};

std::string with_names(uint32_t bits) {
    std::string s;
    for (int i = 0; i < (int)(sizeof kWithNames / sizeof *kWithNames); ++i) {
        if (bits & (1u << i)) s += (s.empty() ? "" : "+") + std::string(kWithNames[i]);
    }
    return s.empty() ? "none" : s;
}

} // namespace

uint32_t with_bits(const char* names) {
    uint32_t bits = 0;
    std::string s = names ? names : "";
    size_t start = 0;
    while (start <= s.size()) {
        const size_t end = s.find('+', start);
        const std::string word = key_of(s.substr(start, end == std::string::npos ? std::string::npos : end - start).c_str());
        bool known = word.empty() || word == "none";
        for (int i = 0; i < (int)(sizeof kWithNames / sizeof *kWithNames); ++i) {
            if (word == kWithNames[i]) {
                bits |= 1u << i;
                known = true;
            }
        }
        if (!known) spdlog::warn("Bindings: unknown with= action '{}'", word);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return bits;
}

int action_count(int character) {
    const std::vector<Action>* a = actions_of(character);
    return a ? (int)a->size() : 0;
}

const Action* action(int character, int index) {
    const std::vector<Action>* a = actions_of(character);
    return a && index >= 0 && index < (int)a->size() ? &(*a)[index] : nullptr;
}

int action_index(int character, const char* id) {
    const std::vector<Action>* a = actions_of(character);
    if (!a || !id) return -1;
    for (size_t i = 0; i < a->size(); ++i) {
        if (!std::strcmp((*a)[i].id, id)) return (int)i;
    }
    return -1;
}

bool set_action(int character, int index, uint32_t pad, uint32_t key, uint32_t with) {
    std::vector<Action>* a = actions_of(character);
    if (!a || index < 0 || index >= (int)a->size() || !(*a)[index].bindable) return false;
    (*a)[index].pad = pad;
    (*a)[index].key = key;
    (*a)[index].with = with;
    return true;
}

bool action_on(uintptr_t player, int index) {
    const auto w = g_words.find(player);
    return w != g_words.end() && index >= 0 && index < kMaxActions && ((w->second.on >> index) & 1);
}

bool action_trg(uintptr_t player, int index) {
    const auto w = g_words.find(player);
    return w != g_words.end() && index >= 0 && index < kMaxActions && ((w->second.trg >> index) & 1);
}

bool install() {
    if (g_installed) return true;
    InitializeCriticalSection(&g_lock);
    if (!g_loaded) load_file();
    // the builder first: from then on a save waits for a swap to end
    bool ok = hook(g_build, kBuildBlock, (void*)&build_detour, g_build_fn, "save block builder");
    ok = ok && hook(g_set_interface, kSetInterface, (void*)&set_interface, g_set_interface_fn, "setInterface");
    ok = ok && hook(g_cam_x, kCamX, (void*)&cam_x_detour, g_cam_x_fn, "camera X");
    ok = ok && hook(g_cam_y, kCamY, (void*)&cam_y_detour, g_cam_y_fn, "camera Y");
    ok = ok && hook(g_boss_cam_y, kBossCamY, (void*)&boss_cam_y_detour, g_boss_cam_y_fn, "boss camera Y");
    // R2: the characters' own actions, from each player's inputs right after his interface is built
    ok = ok && clones::add_input_tick(&action_tick, nullptr);
    g_installed = ok;
    return ok;
}

bool installed() { return g_installed; }

Set* of_character(int character) {
    const char* name = player_types::name(character);
    if (!name) return nullptr;
    sSave* save = sSave::instance();
    if (character == player_types::kDante) return save ? &block_set(save->mDante.mBtn) : nullptr;
    if (character == player_types::kNero) return save ? &block_set(save->mNero.mBtn) : nullptr;
    if (!g_loaded) load_file();
    Stored& st = g_store[key_of(name)];
    if (!st.made) make_defaults(character, st);
    if (!st.settled) {
        ensure_actions(character, st);
        settle_actions(st);
    }
    return st.made ? &st.set : nullptr;
}

bool effective(uintptr_t player, Set& out) {
    sSave* save = sSave::instance();
    if (!save || !player) return false;
    const int c = player_types::of(player);
    if (c == player_types::kDante || c == player_types::kNero) {
        const bool dante = c == player_types::kDante;
        const Set& own = block_set(dante ? save->mDante.mBtn : save->mNero.mBtn);
        const Set& other = block_set(dante ? save->mNero.mBtn : save->mDante.mBtn);
        // the slots the game reads from the other block: own when bound, else the other block's (stock)
        const int first = dante ? kGrabFirst : kStyleFirst, last = dante ? kGrabLast : kStyleLast;
        bool own_bound = false;
        for (int i = first; i <= last; ++i) own_bound = own_bound || own.pad[i] || own.keys[i];
        if (!own_bound) return false;   // stock reading is exactly this set: no swap
        out = own;
        for (int i = first; i <= last; ++i) {
            if (!out.pad[i]) out.pad[i] = other.pad[i];
            if (!out.keys[i]) out.keys[i] = other.keys[i];
        }
        // and the other block's own slots stay the character's (they're read from the own block anyway)
        return true;
    }
    const Set* s = of_character(c);
    if (!s) return false;
    out = *s;
    return true;
}

void reset(int character) {
    Stored* st = stored_for(character);
    if (!st) return;
    ensure_actions(character, *st);
    st->actions = st->defaults;   // the actions to the character file's
    for (const Action& a : st->defaults) st->overrides.erase(a.id);
    if (character == player_types::kDante || character == player_types::kNero) return;   // the screens' Default
    st->made = false;
    st->settled = false;
    make_defaults(character, *st);
    settle_actions(*st);
}

bool save() {
    if (!config_file::writable()) return false;
    std::ofstream out(kFile, std::ios::trunc);
    if (!out) {
        spdlog::warn("Bindings: can't write {}", kFile);
        return false;
    }
    out << "; dmc4_hook: button sets of the characters the game's save has no slot for (Vibed/Rebinding/README.md).\n"
           "; pad = 17 pad button masks (sSave mActBtn), keys = 25 Windows key codes (mActBtnKB), 0 = none.\n";
    for (const auto& [name, st] : g_store) {
        // actions that differ from the character file's defaults, and overrides of actions it doesn't have (kept)
        std::map<std::string, Binding> lines = st.overrides;
        for (size_t i = 0; i < st.actions.size(); ++i) {
            const Action& a = st.actions[i];
            const Action& d = st.defaults[i];
            if (a.pad != d.pad || a.key != d.key || a.with != d.with) lines[a.id] = Binding{a.pad, a.key, a.with};
            else lines.erase(a.id);
        }
        if (!st.made && lines.empty()) continue;
        out << "\n[" << name << "]\n";
        if (st.made) {
            out << "pad =";
            for (const uint32_t v : st.set.pad) out << " 0x" << std::hex << v;
            out << std::dec << "\nkeys =";
            for (const uint32_t v : st.set.keys) out << ' ' << v;
            out << '\n';
        }
        for (const auto& [id, b] : lines) {
            out << "action." << id << " = 0x" << std::hex << b.pad << std::dec << ' ' << b.key << ' ' << with_names(b.with)
                << '\n';
        }
    }
    return true;
}

} // namespace bindings
