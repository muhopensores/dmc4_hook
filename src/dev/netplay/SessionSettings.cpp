#include "SessionSettings.hpp"

#include "../../Mod.hpp"
#include "../../ModFramework.hpp"
#include "../../Mods.hpp"
#include "../../sdk/TestSwitch.hpp"

#include <cstring>
#include <map>
#include <unordered_map>

namespace session_settings {
namespace {

using Values = std::map<std::string, std::string>;

// Mods every player keeps their own settings of: they change only what that player sees or hears, or this machine's
// window, devices, tools and network. Every other mod's settings are the host's: a mod missing here costs a guest a
// preference, a mod wrongly here can split the simulations.
const char* const kOwnMods[] = {
    // what the player sees or hears
    "MessageDisplayMod", "HideHud", "HpInOrbsDisplay", "ExceedDisplay", "EnemyStepDisplay", "FlyingStats", "VisualizeHitbox",
    "JointDisplay", "AnimationOverlay", "MutatorSelfAdvertisement", "BrainrotPalace", "LocalizationManager",
    "PbrMaterials", "Shadows", "ToneMap", "PostFX", "LightSwitches", "ViewportWindow",
    // this machine: its window, devices, tools and network
    "BackgroundRendering", "Borderless", "DisableKeyboard", "Macro", "TwitchClient", "DebugServer", "FileTracker",
    "ObjectPicker", "DeterministicSimulation",
    // each player's own buttons (sdk/Bindings): netplay maps pads into the host's layout itself
    "Rebinding",
    // the lobby sends these itself: the players and their characters, the co-op rules, the start (Coop's pads and
    // colours are this machine's)
    "Coop", "CoopOnline", "ArcadeMode",
    // the code check already wants the same running plugins; their settings load with them (on_config_load loads them)
    "Plugins",
};

// Keys of the host's mods that stay each player's own: looks only. Not DisablePropFade: it stops a stage set unit's
// phase step (sub_863000 0x8634D7), so the prop's unit would live on differently on each machine.
const char* const kOwnKeys[] = {
    "shadow_upgrade_enabled", "water_upgrade_enabled", "disable_bloom_enabled", "disable_lightshafts_enabled",
    "provoke_aura_r", "provoke_aura_g", "provoke_aura_b", "provoke_aura_brightness", "provoke_aura_width", "provoke_aura_scale",
};

// Mods the host may change during a run: what in them changes the simulation is registered with sdk/HostRules, which
// switches it on one frame on every machine. On a guest their on_config_save writes its own values of those (HostRules
// own()), so what they took isn't checked.
const char* const kRunMods[] = {"EnemyAI"};

std::map<std::string, Values> g_own;   // a guest: each mod's own values, kept when the host's replaced them
bool g_open = false;
bool g_host = false;
bool g_run = false;

struct Kind {
    bool own = false;
    bool run = false;
};
std::unordered_map<const Mod*, Kind> g_kinds;

template <size_t N> bool listed(const char* const (&list)[N], const std::string& s)
{
    for (const char* x : list) {
        if (s == x) {
            return true;
        }
    }
    return false;
}

bool own_key(const std::string& key)
{
    return listed(kOwnKeys, key);
}

const Kind& kind_of(Mod* m)
{
    auto it = g_kinds.find(m);
    if (it == g_kinds.end()) {
        const std::string name = m->get_mod_name();
        it = g_kinds.emplace(m, Kind{listed(kOwnMods, name), listed(kRunMods, name)}).first;
    }
    return it->second;
}

const std::vector<std::unique_ptr<Mod>>* mods()
{
    if (!g_framework || !g_framework->get_mods()) {
        return nullptr;
    }
    return &g_framework->get_mods()->get_mods();
}

Values values_of(Mod* m)
{
    utility::Config cfg{};
    m->on_config_save(cfg);
    return cfg.get_key_values();
}

void load(Mod* m, const Values& v)
{
    utility::Config cfg{};
    cfg.get_key_values() = v;
    m->on_config_load(cfg);   // as at startup: the mod applies its settings
}

bool parse(const std::string& text, std::map<std::string, Values>& out)
{
    Values* section = nullptr;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) {
            end = text.size();
        }
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        if (line.empty()) {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            section = &out[line.substr(1, line.size() - 2)];
            continue;
        }
        const size_t eq = line.find('=');
        if (!section || eq == std::string::npos || eq == 0) {
            return false;
        }
        (*section)[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return true;
}

} // namespace

std::string host_text()
{
    const auto* list = mods();
    if (!list) {
        return {};
    }
    std::string out;
    for (const auto& m : *list) {
        if (kind_of(m.get()).own) {
            continue;
        }
        std::string body;
        for (const auto& [k, v] : values_of(m.get())) {
            // a line each: what a line can't hold isn't sent (the .cfg can't hold it either)
            if (own_key(k) || k.empty() || k.front() == '[' || k.find_first_of("=\n") != std::string::npos ||
                v.find('\n') != std::string::npos) {
                continue;
            }
            body += k;
            body += '=';
            body += v;
            body += '\n';
        }
        if (!body.empty()) {
            out += '[';
            out += m->get_mod_name();
            out += "]\n";
            out += body;
        }
    }
    return out;
}

bool apply(const std::string& text, Report& report)
{
    std::map<std::string, Values> host;
    const auto* list = mods();
    if (!list || !parse(text, host)) {
        return false;
    }
    for (const auto& m : *list) {
        const Kind& kind = kind_of(m.get());
        if (kind.own) {
            continue;
        }
        const std::string name = m->get_mod_name();
        const auto section = host.find(name);
        if (section == host.end()) {
            continue;
        }
        const Values mine = values_of(m.get());
        Values merged = mine;
        for (const auto& [k, v] : section->second) {
            if (!own_key(k)) {
                merged[k] = v;
            }
        }
        if (merged == mine) {
            continue;
        }
        g_own.try_emplace(name, mine);   // the first time only: its own values, not an earlier host text's
        load(m.get(), merged);
        report.changed.push_back(name);
        if (kind.run) {
            continue;
        }
        const Values now = values_of(m.get());
        for (const auto& [k, v] : section->second) {
            const auto it = now.find(k);
            if (!own_key(k) && (it == now.end() || it->second != v)) {
                report.refused.push_back(name + ": " + k);
            }
        }
    }
    return true;
}

void restore()
{
    const auto* list = mods();
    if (list) {
        for (const auto& [name, own] : g_own) {
            for (const auto& m : *list) {
                if (m->get_mod_name() != name) {
                    continue;
                }
                // its own values, the keys it keeps as they are now (changed during the session or not); a key only the
                // host's had goes, so the mod reads what it read before
                Values back = own;
                for (const auto& [k, v] : values_of(m.get())) {
                    if (own_key(k)) {
                        back[k] = v;
                    }
                }
                load(m.get(), back);
            }
        }
    }
    g_own.clear();
}

bool borrowed()
{
    return !g_own.empty();
}

void keep_own(utility::Config& cfg)
{
    const auto* list = mods();
    if (!list) {
        return;
    }
    auto& kv = cfg.get_key_values();
    for (const auto& [name, own] : g_own) {
        for (const auto& m : *list) {
            if (m->get_mod_name() != name) {
                continue;
            }
            for (const auto& [k, v] : values_of(m.get())) {
                if (!own_key(k) && !own.count(k)) {
                    kv.erase(k);   // only the host's has it
                }
            }
        }
        for (const auto& [k, v] : own) {
            if (!own_key(k)) {
                kv[k] = v;
            }
        }
    }
}

std::vector<std::string> differences(const std::string& before, const std::string& after)
{
    std::map<std::string, Values> a, b;
    std::vector<std::string> out;
    parse(before, a);
    parse(after, b);
    for (const auto* side : {&a, &b}) {
        const auto* other = side == &a ? &b : &a;
        for (const auto& [name, values] : *side) {
            const auto o = other->find(name);
            for (const auto& [k, v] : values) {
                const bool same = o != other->end() && o->second.count(k) && o->second.at(k) == v;
                const bool listed_already = side == &b && o != other->end() && o->second.count(k);
                if (!same && !listed_already) {
                    out.push_back(name + ": " + k);
                }
            }
        }
    }
    return out;
}

void set_state(bool lobby_open, bool host, bool run)
{
    g_open = lobby_open;
    g_host = host;
    g_run = run;
}

bool own_mod(const std::string& name)
{
    return listed(kOwnMods, name);
}

bool fixed(Mod* mod)
{
    if (!g_open || !mod || !enabled()) {
        return false;
    }
    const Kind& kind = kind_of(mod);
    if (kind.own) {
        return false;
    }
    if (!g_host) {
        return true;   // the host's settings: an edit here would only be undone by the next host text
    }
    return g_run && !kind.run;
}

void draw_notice()
{
    if (!g_open || !enabled() || (g_host && !g_run)) {
        return;
    }
    ImGui::PushTextWrapPos(0.0f);
    if (!g_host) {
        ImGui::TextColored(ImVec4(0.6f, 0.8f, 1.0f, 1.0f), borrowed() ? _("Online: you play by the host's settings (greyed)")
                                                                     : _("Online: the host's settings are on their way (greyed)"));
    } else {
        ImGui::TextColored(ImVec4(0.6f, 0.8f, 1.0f, 1.0f), _("Online run: the settings are fixed until everyone is back in "
                                                             "the Mission Menu (greyed)"));
    }
    ImGui::PopTextWrapPos();
    ImGui::SameLine();
    Mod::help_marker(_("Every machine of an online session simulates every player, so every machine plays by the host's "
                       "settings. A guest's greyed settings are the host's: its own come back when it leaves, and Save "
                       "Config keeps writing its own. What only changes what you see or hear (graphics, displays, the HUD, "
                       "the window, tools, pads) stays yours. During a run the host's settings can't change either, except "
                       "Provoke and the anti-air: change them in the Mission Menu"));
}

bool enabled()
{
    static const bool off = test_switch("DMC4_NO_HOST_SETTINGS") != nullptr;
    return !off;
}

void apply_test_switch()
{
    const char* v = test_switch("DMC4_TEST_OWN_SETTING");
    const auto* list = mods();
    if (!v || !list) {
        return;
    }
    const std::string all = v;
    size_t at = 0;
    while (at < all.size()) {
        size_t end = all.find(';', at);
        if (end == std::string::npos) {
            end = all.size();
        }
        const std::string pair = all.substr(at, end - at);
        at = end + 1;
        const size_t eq = pair.find('=');
        if (eq == std::string::npos || eq == 0) {
            continue;
        }
        const std::string key = pair.substr(0, eq);
        for (const auto& m : *list) {
            Values cur = values_of(m.get());
            if (cur.count(key)) {
                cur[key] = pair.substr(eq + 1);
                load(m.get(), cur);
                spdlog::info("session settings test: {} {} = {}", m->get_mod_name(), key, pair.substr(eq + 1));
            }
        }
    }
}

} // namespace session_settings
