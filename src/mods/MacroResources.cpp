#include "MacroResources.hpp"
#include "Macro.hpp"
#include "sdk/PlayerTypes.hpp"
#include "sdk/uPlayer.hpp"

#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstring>
#include <ostream>

namespace macro_hook {
namespace {
// PlayerTracker's Dante gauge ranges; unlike HP and DT these have no per-player maximum.
constexpr float RG_MAX = 30000.0f;
constexpr float DISASTER_MAX = 10000.0f;

using ExceedGauge = uPlayerNero::cOverDriveGuage;
static_assert(offsetof(uPlayerNero, mOdGaugeCtrl) + offsetof(ExceedGauge, mStock) == offsetof(uPlayer_old, exceedLevel));

ExceedGauge& exceed_gauge(uPlayer_old* player) {
    return reinterpret_cast<uPlayerNero*>(player)->mOdGaugeCtrl;
}

uint32_t player_role(const uPlayer_old& player) {
    if (player.controllerID == 1) return MACRO_CHARACTER_NERO;
    if (player.controllerID == 0) return MACRO_CHARACTER_DANTE;
    return MACRO_CHARACTER_INVALID;
}

// An own-object player shares the role and common HP/DT fields, but not the base character's gauges.
bool has_base_gauges(const uPlayer_old* p) {
    return p && player_types::has_base_object(reinterpret_cast<uintptr_t>(p));
}

struct Values {
    float hp{}, dt{}, rg{}, disaster{};
};

const char* resolve_resources(const Resources& r, uint32_t role, const uPlayer_old* p, Values& v) {
    if (!r.any()) return nullptr;
    if (!p || role >= MACRO_CHARACTER_ROLE_COUNT || role != player_role(*p) || p->damageStruct.isDead) {
        return "Setup resources require a live player of the expected character";
    }
    if (const char* error = validate_resource_role(r, role)) return error;
    if (const char* error = validate_resource_layout(r, p)) return error;
    if (r.hp.set && (!resolve_amount(r.hp, p->damageStruct.HPMax, v.hp) || v.hp <= 0.0f)) {
        return "Setup PlayerHP must be positive and within the current HP maximum";
    }
    if (r.dt.set && !resolve_amount(r.dt, p->maxDT, v.dt)) {
        return "Setup PlayerDT must be within the current DT maximum";
    }
    if (r.exceed && *r.exceed > 3) return "Setup Exceed must be 0..3";
    if (r.rg.set && !resolve_amount(r.rg, RG_MAX, v.rg)) return "Setup RG must be 0..30000 or 0..100%";
    if (r.disaster.set && !resolve_amount(r.disaster, DISASTER_MAX, v.disaster)) {
        return "Setup Disaster must be 0..10000 or 0..100%";
    }
    return nullptr;
}

void export_amount(std::ostream& stream, const char* key, float value, float maximum, const char* suffix = "\n") {
    if (!std::isfinite(value) || !std::isfinite(maximum) || maximum <= 0 || value < 0 || value > maximum) return;
    // Match the parser's precision even at a fractional maximum, independent of stream formatting.
    char buffer[48];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value == 0 ? 0.0 : double(value));
    if (result.ec == std::errc{}) {
        stream << key << ' ';
        stream.write(buffer, result.ptr - buffer) << suffix;
    }
}
} // namespace

bool parse_amount(const std::string& token, Amount& out, bool allow_zero) {
    if (out.set || token.empty() || token.front() == '-') return false;
    const bool percent = token.back() == '%';
    const char* end = token.data() + token.size() - (percent ? 1 : 0);
    double value{};
    const auto parsed = std::from_chars(token.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(value) ||
        value < 0 || value > (percent ? 100.0 : FLT_MAX) ||
        (value == 0 ? !allow_zero : static_cast<float>(value) == 0)) {
        return false;
    }
    out = {true, percent, value};
    return true;
}

bool resolve_amount(const Amount& a, float maximum, float& out) {
    if (!a.set || !std::isfinite(maximum) || maximum <= 0 || !std::isfinite(a.value) ||
        a.value < 0 || a.value > (a.percent ? 100.0 : FLT_MAX)) {
        return false;
    }
    // A copied 9-digit HP can be just above its binary maximum but represent the same float.
    const float value = static_cast<float>(a.percent ? maximum * a.value / 100.0 : a.value);
    if (value > maximum || (a.value > 0 && value == 0)) return false;
    out = value;
    return true;
}

bool parse_resource(const std::string& key, const std::string& token, Resources& r, std::string& error) {
    if (key == "EXCEED") {
        if (r.exceed) {
            error = "duplicate Setup Exceed";
            return false;
        }
        if (token.size() != 1 || token[0] < '0' || token[0] > '3') {
            error = "Setup Exceed must be an integer from 0 to 3";
            return false;
        }
        r.exceed = static_cast<uint8_t>(token[0] - '0');
        return true;
    }

    auto parse = [&](Amount& dest, bool allow_zero, float limit = FLT_MAX) {
        if (dest.set) {
            error = "duplicate Setup " + key;
            return false;
        }
        Amount amount{};
        if (!parse_amount(token, amount, allow_zero) || (!amount.percent && amount.value > limit)) {
            error = "invalid Setup " + key + " amount";
            return false;
        }
        dest = amount;
        return true;
    };
    if (key == "PLAYERHP") return parse(r.hp, false);
    if (key == "PLAYERDT") return parse(r.dt, true);
    if (key == "RG") return parse(r.rg, true, RG_MAX);
    if (key == "DISASTER") return parse(r.disaster, true, DISASTER_MAX);
    error = "unknown Setup resource";
    return false;
}

const char* validate_resource_role(const Resources& r, uint32_t role) {
    const bool dante = r.rg.set || r.disaster.set;
    if (r.exceed && dante) return "Setup cannot combine Exceed with RG or Disaster";
    if (role == MACRO_CHARACTER_INVALID) return nullptr;
    if (r.exceed && role != MACRO_CHARACTER_NERO) return "Setup Exceed requires Nero";
    if (dante && role != MACRO_CHARACTER_DANTE) return "Setup RG and Disaster require Dante";
    return nullptr;
}

const char* validate_resource_layout(const Resources& r, const uPlayer_old* p) {
    if ((r.exceed || r.rg.set || r.disaster.set) && !has_base_gauges(p)) {
        return r.exceed ? "Setup Exceed requires Nero's gauge layout" : "Setup RG and Disaster require Dante's gauge layout";
    }
    return nullptr;
}

const char* validate_resources(const Resources& r, uint32_t role, uPlayer_old* p) {
    Values v{};
    return resolve_resources(r, role, p, v);
}

void apply_resources(const Resources& r, uPlayer_old* p) {
    if (!p || !r.any()) return;
    Values v{};
    if (resolve_resources(r, player_role(*p), p, v)) return;
    if (r.hp.set) p->damageStruct.HP = v.hp;
    if (r.dt.set) p->DT = v.dt;
    if (r.exceed) exceed_gauge(p).mStock = *r.exceed;
    if (r.rg.set) p->revengeGauge = v.rg;
    if (r.disaster.set) p->disasterGauge = v.disaster;
}

void refresh_exceed_effect(uPlayer_old* p, int32_t stock) {
    if (!p || player_role(*p) != MACRO_CHARACTER_NERO || p->damageStruct.isDead || stock < 0 || stock > 3) return;
    if (!has_base_gauges(p)) return;
    auto* gauge = &exceed_gauge(p);
    if (gauge->mpParent != p || !gauge->mpWeapon || gauge->mStock != stock) return;

    // DX9: the post-spend refresh only rebuilds the blade effect. Unlike addStock it grants no charges or sound.
    const uintptr_t refresh = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + 0x3EA4C0;
    constexpr uint8_t entry[] = {0x83, 0x7E, 0x50, 0x00, 0x74, 0x4E, 0x8B, 0x46, 0x04, 0x3B, 0x46, 0x08, 0x7D, 0x40};
    constexpr uint8_t finish[] = {0x8B, 0x56, 0x04, 0x89, 0x56, 0x08, 0xC3};
    if (std::memcmp(reinterpret_cast<const void*>(refresh), entry, sizeof entry) ||
        std::memcmp(reinterpret_cast<const void*>(refresh + 0x4E), finish, sizeof finish)) return;

    // Like ExceedLock, force the stock-decreased branch even on a reload. The game sets mStockOld back to mStock.
    gauge->mStockOld = stock + 1;
    __asm {
        pushad
        mov esi, gauge
        call refresh
        popad
    }
}

void export_resources(std::ostream& stream, uPlayer_old* p, uint32_t role) {
    if (!p || role >= MACRO_CHARACTER_ROLE_COUNT || role != player_role(*p) || p->damageStruct.isDead) return;
    if (p->damageStruct.HP > 0) export_amount(stream, "PlayerHP", p->damageStruct.HP, p->damageStruct.HPMax);
    export_amount(stream, "PlayerDT", p->DT, p->maxDT);
    if (!has_base_gauges(p)) return;
    if (role == MACRO_CHARACTER_NERO) {
        if (p->exceedLevel <= 3) stream << "Exceed " << char('0' + p->exceedLevel) << '\n';
    } else {
        export_amount(stream, "RG", p->revengeGauge, RG_MAX);
        export_amount(stream, "Disaster", p->disasterGauge, DISASTER_MAX);
    }
}

void export_enemy_hp(std::ostream& stream, float hp, float maximum) {
    if (hp > 0) export_amount(stream, " HP", hp, maximum, "");
}
} // namespace macro_hook
