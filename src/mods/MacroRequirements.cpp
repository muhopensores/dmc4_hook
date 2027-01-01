#include "MacroRequirements.hpp"

#include "AerialDrive.hpp"
#include "AerialStinger.hpp"
#include "BackForwardQuickDrive.hpp"
#include "CharSwitcher.hpp"
#include "DanteJdc.hpp"
#include "EasyJc.hpp"
#include "FreeJc.hpp"
#include "GroundedGunCancels.hpp"
#include "InfAirHikes.hpp"
#include "InfCalibur.hpp"
#include "InfSkyStars.hpp"
#include "InfTableHopper.hpp"
#include "InstantTrick.hpp"
#include "LimitAdjust.hpp"
#include "Macro.hpp"
#include "Payline.hpp"
#include "RisingSun.hpp"
#include "SelectiveCancels.hpp"
#include "TrickDown.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <string_view>

namespace macro_hook {
namespace {

struct Rule {
    const char* name;
    bool (*global_or_nero)();
    bool (*dante)() = nullptr; // Only features with separate switches accept a role prefix.
};

// These are live Hook switches, not a guarantee that optional motion/effect files were loaded.
constexpr Rule rules[] = {
    {"Aerial Drive", [] { return AerialDrive::mod_enabled; }},
    {"Judgement Cut", [] { return DanteJdc::mod_enabled; }},
    {"Payline", [] { return Payline::mod_enabled; }},
    {"Aerial Stinger", [] { return AerialStinger::mod_enabled; }},
    {"Aerial Rising Sun", [] { return RisingSun::mod_enabled; }},
    {"Backforward Quickdrive", [] { return BackForwardQuickDrive::mod_enabled; }},
    {"Down Trick", [] { return TrickDown::mod_enabled; }},
    {"Fast Trick", [] { return InstantTrick::mod_enabled; }},
    {"Infinite Calibur", [] { return InfCalibur::mod_enabled; }},
    {"Infinite Sky Stars", [] { return InfSkyStars::mod_enabled; }},
    {"Always Table Hopper", [] { return InfTableHopper::mod_enabled; }},
    {"Grounded Gun Cancels", [] { return GroundedGunCancels::mod_enabled; }},
    {"No Sword & Gun Switch Limit", [] { return LimitAdjust::gun_sword; }},
    {"No Style Switch Limit", [] { return LimitAdjust::style; }},
    {"Same Tick Style Change", [] { return LimitAdjust::same_tick_style_change; }},
    {"Character Switcher", [] { return !CharSwitcher::blocked && CharSwitcher::is_ready(); }},
    {"Infinite Air Hikes",
        [] { return InfAirHikes::infAirHikesDebug || InfAirHikes::mod_enabled_nero; },
        [] { return InfAirHikes::infAirHikesDebug || InfAirHikes::mod_enabled_dante; }},
    {"Easy Enemy Step",
        [] { return EasyJc::mod_enabled_nero; },
        [] { return EasyJc::mod_enabled_dante; }},
    {"Free Enemy Step",
        [] { return FreeJc::mod_enabled_nero; },
        [] { return FreeJc::mod_enabled_dante; }},
    {"Selective Cancels",
        [] { return SelectiveCancels::mod_enabled_nero; },
        [] { return SelectiveCancels::mod_enabled_dante; }},
    {"No Enemy Step Limit",
        [] { return LimitAdjust::enemy_step_enabled_nero; },
        [] { return LimitAdjust::enemy_step_enabled_dante; }},
    // The full removal takes priority if both flags were set in a config.
    {"Lower Enemy Step Limit",
        [] { return !LimitAdjust::enemy_step_enabled_nero && LimitAdjust::whirling_enemy_step_enabled_nero; },
        [] { return !LimitAdjust::enemy_step_enabled_dante && LimitAdjust::whirling_enemy_step_enabled_dante; }},
    {"No Target Switch Limit",
        [] { return LimitAdjust::target_switch_enabled_nero; },
        [] { return LimitAdjust::target_switch_enabled_dante; }},
    {"No DT Cooldown",
        [] { return LimitAdjust::no_dt_cooldown_nero; },
        [] { return LimitAdjust::no_dt_cooldown_dante; }},
};

std::string requirement_key(const std::string& line) {
    std::string key;
    bool space = false;
    for (unsigned char c : line) {
        if (std::isspace(c)) {
            space = !key.empty();
            continue;
        }
        if (space) {
            key += ' ';
            space = false;
        }
        key += c == '_' || c == '-' ? ' ' : static_cast<char>(std::toupper(c));
    }
    return key;
}

bool matches(std::string_view key, std::string_view name) {
    return std::equal(key.begin(), key.end(), name.begin(), name.end(),
        [](char k, unsigned char c) { return k == std::toupper(c); });
}

} // namespace

bool parse_requirement(const std::string& line, Requirement& out, std::string& error) {
    out = {};
    const auto key = requirement_key(line);
    std::string_view name = key;
    uint32_t role = MACRO_CHARACTER_INVALID;
    if (name.starts_with("NERO ")) {
        role = MACRO_CHARACTER_NERO;
        name.remove_prefix(5);
    } else if (name.starts_with("DANTE ")) {
        role = MACRO_CHARACTER_DANTE;
        name.remove_prefix(6);
    }

    for (uint32_t i = 0; i < std::size(rules); ++i) {
        if (!matches(name, rules[i].name)) {
            continue;
        }
        if (role != MACRO_CHARACTER_INVALID && !rules[i].dante) {
            error = std::string(rules[i].name) + " has no separate Nero/Dante switches";
            return false;
        }
        out = {i, role};
        error.clear();
        return true;
    }
    error = "unknown requirement: " + line;
    return false;
}

const char* missing_requirement(const Requirement& req, uint32_t role) {
    if (req.rule_index >= std::size(rules)) {
        return "Invalid requirement";
    }
    const auto& rule = rules[req.rule_index];
    if (!rule.dante) {
        return rule.global_or_nero() ? nullptr : rule.name;
    }
    if (req.role != MACRO_CHARACTER_INVALID) {
        role = req.role;
    }
    if (role == MACRO_CHARACTER_NERO) {
        return rule.global_or_nero() ? nullptr : rule.name;
    }
    if (role == MACRO_CHARACTER_DANTE) {
        return rule.dante() ? nullptr : rule.name;
    }
    return rule.name;
}

} // namespace macro_hook
