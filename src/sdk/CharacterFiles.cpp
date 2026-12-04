#include "CharacterFiles.hpp"
#include "LoadedFiles.hpp"
#include "PlayerTypes.hpp"
#include "ResourceHooks.hpp"
#include <Windows.h>
#include <pugixml.hpp>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <unordered_map>

extern std::unordered_map<std::string, std::string> extensionMap;   // misc/extension.cpp: resource class -> loose extension

namespace character_files {
namespace {

// What a base's setup loads, by field (Vibed/RE/player_setup_resources.md A.3-A.7; paths as the game requests them).
// nullptr = the base has no such file (Nero has no DT model; Dante no Exceed collision and no DT sound set but its foot).
struct Field {
    const char* element;
    const char* attribute;
    const char* cls;
    const char* dante;
    const char* nero;
};
const Field kFields[] = {
    {"model", "body", "rModel", "model\\game\\pl006\\pl006", "model\\game\\pl000\\pl000"},
    {"model", "head", "rModel", "model\\game\\pl006\\pl006_01", "model\\game\\pl000\\pl000_01"},
    {"model", "hair", "rModel", "model\\game\\pl006\\pl006_02", "model\\game\\pl000\\pl000_02"},
    {"model", "coat", "rModel", "model\\game\\pl006\\pl006_03", "model\\game\\pl000\\pl000_03"},
    {"model", "dt_body", "rModel", "model\\game\\pl006\\pl009", nullptr},
    {"model", "dt_coat", "rModel", "model\\game\\pl006\\pl009_01", nullptr},
    {"coat_chains", "collision", "rCollisionShape", "model\\game\\pl006\\pl006_03", "model\\game\\pl000\\pl000_03"},
    {"chartbl", "path", "rCharTbl", "chartbl\\pl006", "chartbl\\pl000"},
    {"params", "character", "rPlParamTbl", "chartbl\\pl006_param", "chartbl\\pl000_param"},
    {"params", "jump", "rPlParamTbl", "chartbl\\pl006_jump", "chartbl\\pl000_jump"},
    {"collision", "atk", "rAttackStatusData", "Collision\\pl006", "Collision\\pl000"},
    {"collision", "col", "rCollisionShape", "Collision\\pl006", "Collision\\pl000"},
    {"collision", "idx", "rCollisionIdxData", "Collision\\pl006", "Collision\\pl000"},
    {"collision", "dfd", "rDefendStatusData", "Collision\\pl006", "Collision\\pl000"},
    {"collision", "exceed_atk", "rAttackStatusData", nullptr, "Collision\\pl000_exceed"},
    {"sound", "mtn", "rMotionSe", "sound\\se\\player\\pl006\\pl006", "sound\\se\\player\\pl000\\pl000"},
    {"sound", "attr", "rAttributeSe", "sound\\se\\player\\common\\Foot", "sound\\se\\player\\common\\Foot"},
    {"sound", "common", "rSoundRequest", "sound\\se\\player\\pl006\\pl006_core", "sound\\se\\player\\pl000\\pl000_core"},
    {"sound", "proper", "rSoundRequest", "sound\\se\\player\\pl006\\pl006_style00", "sound\\se\\player\\pl000\\pl000_style00"},
    {"sound", "seif", "rSndIf", "sound\\se\\player\\pl006\\pl006", "sound\\se\\player\\pl000\\pl000"},
    {"sound", "attr_wp", "rAttributeSe", "sound\\se\\player\\pl006\\pl006_ricochet", "sound\\se\\player\\pl000\\pl000_ricochet"},
    {"sound_dt", "mtn", "rMotionSe", nullptr, "sound\\se\\player\\pl000\\pl000_majin"},
    {"sound_dt", "attr", "rAttributeSe", "sound\\se\\player\\pl006\\pl006_majin_foot", nullptr},
    {"sound_dt", "common", "rSoundRequest", nullptr, "sound\\se\\player\\pl000\\pl000_majin_core"},
    {"sound_dt", "proper", "rSoundRequest", nullptr, "sound\\se\\player\\pl000\\pl000_majin_style00"},
};
constexpr int kCoatChains = 6;   // both bases load six: model\game\pl00X\pl00X_03_00..05 (tables 0xE159F8 / 0xE15E58)

const Files* volatile g_active = nullptr;
DWORD g_thread = 0;
int g_seen = 0;      // requests during the active setup (for the log)
int g_swapped = 0;

std::string game_path(const char* text)
{
    std::string s = text ? text : "";
    while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
    size_t start = 0;
    while (start < s.size() && std::isspace((unsigned char)s[start])) ++start;
    s = s.substr(start);
    std::replace(s.begin(), s.end(), '/', '\\');
    const size_t slash = s.find_last_of('\\');
    const size_t dot = s.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) s.erase(dot);   // paths go without extension
    return s;
}

// before every sResource::create (the shared hook, sdk/ResourceHooks), with its stack arguments (DTI, path, flags)
void redirect(uintptr_t* args)
{
    const Files* f = g_active;
    if (!f || GetCurrentThreadId() != g_thread) {
        return;
    }
    ++g_seen;
    const uintptr_t dti = args[0];
    const char* path = (const char*)args[1];
    if (!dti || (uintptr_t)path < 0x10000) {   // a create by id, not by path
        return;
    }
    const char* cls = *(const char* const*)(dti + 4);   // MtDTI::m_name
    if (!cls) {
        return;
    }
    for (const Redirect& r : f->redirects) {
        if (_stricmp(r.from.c_str(), path) == 0 && _stricmp(r.cls.c_str(), cls) == 0) {
            args[1] = (uintptr_t)r.to.c_str();
            ++g_swapped;
            spdlog::info("CharacterFiles: {} {} -> {}", r.field, r.from, r.to);
            return;
        }
    }
}

} // namespace

bool load(const char* name, int base, Files& out)
{
    out = Files{};
    std::string lower = name ? name : "";
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    const std::string path = "nativePC\\character\\" + lower + ".xml";
    if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return true;   // no file: the base's files
    }
    pugi::xml_document doc;
    const pugi::xml_parse_result res = doc.load_file(path.c_str());
    if (!res) {
        spdlog::error("CharacterFiles: {}: {} (offset {}); the base's files are used", path, res.description(), res.offset);
        return false;
    }
    const pugi::xml_node root = doc.child("character");
    if (!root) {
        spdlog::error("CharacterFiles: {}: no <character> element; the base's files are used", path);
        return false;
    }
    const bool dante = base == player_types::kDante;
    for (const Field& f : kFields) {
        const pugi::xml_attribute at = root.child(f.element).attribute(f.attribute);
        if (!at) {
            continue;
        }
        const std::string to = game_path(at.as_string());
        const char* from = dante ? f.dante : f.nero;
        if (!from) {
            spdlog::warn("CharacterFiles: {}: {}.{}: the base ({}) has no such file; ignored", path, f.element, f.attribute,
                         dante ? "Dante" : "Nero");
            continue;
        }
        if (!to.empty()) {
            out.redirects.push_back({f.cls, from, to, std::string(f.element) + "." + f.attribute});
        }
    }
    int chain = 0;
    for (const pugi::xml_node c : root.child("coat_chains").children("chain")) {
        if (chain >= kCoatChains) {
            spdlog::warn("CharacterFiles: {}: the base loads {} coat chains; the rest are ignored", path, kCoatChains);
            break;
        }
        char from[48];
        std::snprintf(from, sizeof from, dante ? "model\\game\\pl006\\pl006_03_%02d" : "model\\game\\pl000\\pl000_03_%02d", chain);
        const std::string to = game_path(c.attribute("path").as_string());
        if (!to.empty()) {
            out.redirects.push_back({"rCnsChain", from, to, "coat_chains.chain[" + std::to_string(chain) + "]"});
        }
        ++chain;
    }
    // what isn't a field (a typo would otherwise silently keep the base's file)
    for (const pugi::xml_node el : root.children()) {
        if (el.type() != pugi::node_element) {
            continue;
        }
        const std::string tag = el.name();
        bool known_tag = tag == "coat_chains";
        for (const Field& f : kFields) {
            known_tag = known_tag || tag == f.element;
        }
        if (!known_tag) {
            spdlog::warn("CharacterFiles: {}: unknown element <{}>", path, tag);
            continue;
        }
        for (const pugi::xml_attribute at : el.attributes()) {
            bool known = false;
            for (const Field& f : kFields) {
                known = known || (tag == f.element && std::strcmp(at.name(), f.attribute) == 0);
            }
            if (!known) {
                spdlog::warn("CharacterFiles: {}: unknown attribute {} on <{}>", path, at.name(), tag);
            }
        }
    }
    out.path = path;
    // online, the machines compare the files that decide the simulation (sdk/LoadedFiles; it keeps only those kinds:
    // chains, collision, tables, not models or sounds): the list itself, and each file it puts in as the loose copy
    // the game would take, so they're compared also when LoadOrder (which notes the game's own lookups) is off
    loaded_files::note(path);
    for (const Redirect& r : out.redirects) {
        const auto ext = extensionMap.find(r.cls);
        if (ext != extensionMap.end()) {
            loaded_files::note("nativePC\\" + r.to + "." + ext->second);
        }
    }
    spdlog::info("CharacterFiles: {}: {} file(s) of its own", path, out.redirects.size());
    return true;
}

void begin(const Files* files)
{
    g_thread = GetCurrentThreadId();
    g_seen = g_swapped = 0;
    g_active = files && !files->redirects.empty() ? files : nullptr;
}

void end()
{
    if (g_active) {
        spdlog::info("CharacterFiles: {}: setup made {} resource request(s), {} from the character's file", g_active->path,
                     g_seen, g_swapped);
    }
    g_active = nullptr;
}

bool install()
{
    static bool added = false;
    if (!added) {
        added = resource_hooks::add_before(redirect);
    }
    if (!added || !resource_hooks::install()) {
        spdlog::error("CharacterFiles: no hook on sResource::create: character files are ignored");
        return false;
    }
    return true;
}

} // namespace character_files
