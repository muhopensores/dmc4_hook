#pragma once

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>

class uPlayer_old;

namespace macro_hook {
struct Amount {
    bool set{};
    bool percent{};
    double value{};
};

struct Resources {
    Amount hp{};
    Amount dt{};
    std::optional<uint8_t> exceed{};
    Amount rg{};
    Amount disaster{};

    bool any() const { return hp.set || dt.set || exceed || rg.set || disaster.set; }
};

bool parse_amount(const std::string& token, Amount& out, bool allow_zero);
bool resolve_amount(const Amount& a, float maximum, float& out);
bool parse_resource(const std::string& key, const std::string& token, Resources& r, std::string& error);
const char* validate_resource_role(const Resources& r, uint32_t role);
const char* validate_resource_layout(const Resources& r, const uPlayer_old* p);
const char* validate_resources(const Resources& r, uint32_t role, uPlayer_old* p);
void apply_resources(const Resources& r, uPlayer_old* p);
void refresh_exceed_effect(uPlayer_old* p, int32_t stock);
void export_resources(std::ostream& stream, uPlayer_old* p, uint32_t role);
void export_enemy_hp(std::ostream& stream, float hp, float maximum);
} // namespace macro_hook
