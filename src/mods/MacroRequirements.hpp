#pragma once

#include <cstdint>
#include <string>

namespace macro_hook {

struct Requirement {
    uint32_t rule_index = UINT32_MAX;
    uint32_t role = UINT32_MAX; // No explicit Nero/Dante prefix: use the role at playback start.
};

bool parse_requirement(const std::string& line, Requirement& out, std::string& error);
const char* missing_requirement(const Requirement& req, uint32_t role);

} // namespace macro_hook
