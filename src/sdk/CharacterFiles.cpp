#include "CharacterFiles.hpp"
#include "BlownRate.hpp"
#include "LoadedFiles.hpp"
#include "PlayerTypes.hpp"
#include "ResourceHooks.hpp"
#include <Windows.h>
#include <pugixml.hpp>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <cctype>
#include <sstream>
#include <cstdio>
#include <cstdlib>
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

// The motion banks a base's setup loads (uPlayer loadMotionData 0x821150 over {bank << 8, path} tables; body and
// coat): Dante 0x7B3850 tables 0xE15948 / 0xE159A0 (banks 0-9, file NN = bank + 1; the coat table also for the DT
// coat), Nero 0x7E2C10 tables 0xE15E08 / 0xE15E30 (banks 0, 1, 3, 5; his others load at run time, outside setup).
bool setup_bank(bool dante, int bank)
{
    return dante ? bank >= 0 && bank <= 9 : bank == 0 || bank == 1 || bank == 3 || bank == 5;
}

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
    for (const pugi::xml_node m : root.children("motion")) {
        const pugi::xml_attribute b = m.attribute("bank");
        const int bank = b ? b.as_int(-1) : -1;
        if (!setup_bank(dante, bank)) {
            spdlog::warn("CharacterFiles: {}: <motion bank=\"{}\">: the base's setup doesn't load that bank; ignored", path,
                         b ? b.as_string() : "");
            continue;
        }
        const char* pre = dante ? "pl006" : "pl000";
        char body[48], coat[48];
        std::snprintf(body, sizeof body, "motion\\%s\\%s_%02d", pre, pre, bank + 1);
        std::snprintf(coat, sizeof coat, "motion\\%s_03\\%s_03_%02d", pre, pre, bank + 1);
        const std::string to_body = game_path(m.attribute("body").as_string());
        const std::string to_coat = game_path(m.attribute("coat").as_string());
        const std::string field = "motion[" + std::to_string(bank) + "].";
        if (!to_body.empty()) {
            out.redirects.push_back({"rMotionList", body, to_body, field + "body"});
        }
        if (!to_coat.empty()) {
            out.redirects.push_back({"rMotionList", coat, to_coat, field + "coat"});
        }
    }
    for (const pugi::xml_node m : root.children("remap")) {
        char* end_from = nullptr;
        char* end_to = nullptr;
        const char* from_text = m.attribute("from").as_string();
        const char* to_text = m.attribute("to").as_string();
        const unsigned long from = std::strtoul(from_text, &end_from, 0);
        const unsigned long to = std::strtoul(to_text, &end_to, 0);
        if (!*from_text || !*to_text || *end_from || *end_to || from > 0xFFFE || to > 0xFFFE) {
            spdlog::warn("CharacterFiles: {}: <remap from=\"{}\" to=\"{}\">: motion numbers are 0-0xFFFE; ignored", path,
                         from_text, to_text);
            continue;
        }
        out.remaps.push_back({(uint16_t)from, (uint16_t)to});
    }
    // SE-only attack members of its .atk (Albam's convert_se_extras.json): the launch-speed rate (sdk/BlownRate)
    for (const pugi::xml_node a : root.children("attack")) {
        const std::string file = game_path(a.attribute("file").as_string());
        const int entry = a.attribute("entry").as_int(-1);
        const pugi::xml_attribute rate = a.attribute("blown_y_rate");
        if (file.empty() || entry < 0 || !rate || rate.as_float(-1.0f) < 0.0f) {
            spdlog::warn("CharacterFiles: {}: <attack> needs file=, entry= (0 or more) and blown_y_rate= (0 or more); ignored", path);
            continue;
        }
        out.attack_rates.push_back({file, entry, rate.as_float()});
    }
    // an own object's sword and its shells' hit data (read by sdk/OwnObject and sdk/PlayerShells, not redirects)
    if (const pugi::xml_node menu = root.child("menu")) out.menu_portrait = game_path(menu.attribute("portrait").as_string());
    if (const pugi::xml_node w = root.child("weapon")) {
        out.weapon.model = game_path(w.attribute("model").as_string());
        out.weapon.sheath = game_path(w.attribute("sheath").as_string());
        out.weapon.hand_joint = w.attribute("hand_joint").as_int(-1);
        out.weapon.sheath_joint = w.attribute("sheath_joint").as_int(-1);
        out.weapon.blade_hide = (uint32_t)std::strtoul(w.attribute("blade_hide").as_string("0"), nullptr, 0);
    }
    if (const pugi::xml_node ws = root.child("weapons")) {
        for (const pugi::xml_node w : ws.children("weapon")) {
            WeaponDef d;
            d.id = w.attribute("id").as_int(-1);
            d.cls = w.attribute("class").as_string();
            d.long_weapon = w.attribute("long").as_bool(false);
            d.start = w.attribute("start").as_bool(false);
            d.pose = w.attribute("pose").as_bool(false);
            if (d.id < 0 || d.cls.empty()) {
                spdlog::warn("CharacterFiles: {}: <weapons><weapon> needs id= (0 or more) and class=; ignored", path);
                continue;
            }
            for (const pugi::xml_attribute a : w.attributes()) {
                const char* n = a.name();
                if (std::strcmp(n, "id") && std::strcmp(n, "class") && std::strcmp(n, "long") && std::strcmp(n, "start") &&
                    std::strcmp(n, "pose"))
                    spdlog::warn("CharacterFiles: {}: unknown attribute {} on <weapons><weapon>", path, n);
            }
            out.weapons.push_back(d);
        }
    }
    for (const pugi::xml_node d : root.children("dt")) {
        DevilForm f;
        f.form = d.attribute("form").as_int(0);
        f.body = game_path(d.attribute("body").as_string());
        f.head = game_path(d.attribute("head").as_string());
        f.coat = game_path(d.attribute("coat").as_string());
        f.collision = game_path(d.attribute("collision").as_string());
        f.clone_body = game_path(d.attribute("clone_body").as_string());
        f.clone_head = game_path(d.attribute("clone_head").as_string());
        f.clone_coat = game_path(d.attribute("clone_coat").as_string());
        f.face_parts = d.attribute("face_parts").as_int(0);
        f.hide_hair = std::strcmp(d.attribute("hide").as_string(), "hair") == 0;
        if (d.attribute("hide") && !f.hide_hair) {
            spdlog::warn("CharacterFiles: {}: <dt hide=\"{}\">: only \"hair\" can be hidden", path, d.attribute("hide").as_string());
        }
        for (const char* p = d.attribute("coat_joints").as_string(); *p;) {
            char* end = nullptr;
            const long j = std::strtol(p, &end, 0);
            if (end == p) break;
            if (j >= 0 && j < 255 && f.coat_joints.size() < 8) f.coat_joints.push_back((int)j);
            p = end;
        }
        for (const pugi::xml_node c : d.children("chain")) {
            if (f.chains.size() >= (size_t)kCoatChains) {
                spdlog::warn("CharacterFiles: {}: <dt form=\"{}\">: at most {} chains; the rest are ignored", path, f.form, kCoatChains);
                break;
            }
            f.chains.push_back(game_path(c.attribute("path").as_string()));
        }
        if (f.form < 1 || f.form > 2 || f.body.empty()) {
            spdlog::warn("CharacterFiles: {}: <dt> needs form= (1 or 2) and body=; ignored", path);
            continue;
        }
        out.devil.push_back(f);
    }
    if (const pugi::xml_node c = root.child("clone")) {
        out.clone.body = game_path(c.attribute("body").as_string());
        out.clone.head = game_path(c.attribute("head").as_string());
        out.clone.hair = game_path(c.attribute("hair").as_string());
        out.clone.coat = game_path(c.attribute("coat").as_string());
        out.clone.weapon = game_path(c.attribute("weapon").as_string());
        out.clone.sheath = game_path(c.attribute("sheath").as_string());
    }
    if (const pugi::xml_node b = root.child("buttons")) {
        std::istringstream in(b.attribute("unused").as_string());
        int i = 0;
        while (in >> i) out.buttons_unused.push_back(i);
        for (const pugi::xml_node s : b.children("slot")) {
            Files::SlotLabel label;
            label.slot = s.attribute("index").as_int(-1);
            label.label = s.attribute("label").as_string();
            if (label.slot < 0 || label.label.empty()) {
                spdlog::warn("CharacterFiles: {}: <slot> needs index= and label=; ignored", path);
                continue;
            }
            out.button_labels.push_back(label);
        }
        for (const pugi::xml_node a : b.children("action")) {
            Files::ButtonAction act;
            act.id = a.attribute("id").as_string();
            act.label = a.attribute("label").as_string();
            act.with = a.attribute("with").as_string();
            act.bindable = a.attribute("bind").as_bool(true);
            act.pad = (uint32_t)std::strtoul(a.attribute("pad").as_string("0"), nullptr, 0);
            const auto key_code = [](const std::string& key) {
                return key.size() == 1 ? (uint32_t)std::toupper((unsigned char)key[0]) : (uint32_t)std::strtoul(key.c_str(), nullptr, 0);
            };
            act.key = key_code(a.attribute("key").as_string());
            std::string value;
            std::istringstream pad_else(a.attribute("pad_else").as_string());
            while (pad_else >> value) act.pad_else.push_back((uint32_t)std::strtoul(value.c_str(), nullptr, 0));
            std::istringstream key_else(a.attribute("key_else").as_string());
            while (key_else >> value) act.key_else.push_back(key_code(value));
            if (act.id.empty()) {
                spdlog::warn("CharacterFiles: {}: <action> needs id=; ignored", path);
                continue;
            }
            out.button_actions.push_back(act);
        }
    }
    if (const pugi::xml_node cockpit_node = root.child("cockpit")) {
        out.cockpit.present = true;
        std::istringstream hide_list(cockpit_node.attribute("hide").as_string());
        std::string piece;
        while (hide_list >> piece) out.cockpit.hide.push_back(piece);
        for (const pugi::xml_node unit_node : cockpit_node.children("unit")) {
            Files::CockpitUnit unit;
            unit.layout = game_path(unit_node.attribute("layout").as_string());
            unit.anm = game_path(unit_node.attribute("anm").as_string());
            unit.texture = game_path(unit_node.attribute("texture").as_string());
            if (unit.layout.empty() || unit.anm.empty() || unit.texture.empty()) {
                spdlog::warn("CharacterFiles: {}: <cockpit><unit> needs layout=, anm= and texture=; ignored", path);
                continue;
            }
            out.cockpit.units.push_back(unit);
        }
    }
    if (const pugi::xml_node s = root.child("shells")) {
        out.shells.col = game_path(s.attribute("col").as_string());
        out.shells.atk = game_path(s.attribute("atk").as_string());
        if (out.shells.col.empty() != out.shells.atk.empty()) {
            spdlog::warn("CharacterFiles: {}: <shells> needs both col= and atk=; ignored", path);
            out.shells = Shells{};
        }
    }
    // what isn't a field (a typo would otherwise silently keep the base's file)
    struct Own { const char* tag; const char* attrs[11]; };
    static const Own kOwn[] = {
        {"motion", {"bank", "body", "coat"}},
        {"remap", {"from", "to"}},
        {"attack", {"file", "entry", "blown_y_rate"}},
        {"weapon", {"model", "sheath", "hand_joint", "sheath_joint", "blade_hide"}},
        {"shells", {"col", "atk"}},
        {"weapons", {}},
        {"dt", {"form", "body", "head", "coat", "coat_joints", "hide", "face_parts", "collision", "clone_body", "clone_head",
                "clone_coat"}},
        {"clone", {"body", "head", "hair", "coat", "weapon", "sheath"}},
        {"buttons", {"unused"}},
        {"cockpit", {"hide"}},
    };
    for (const pugi::xml_node el : root.children()) {
        if (el.type() != pugi::node_element) {
            continue;
        }
        const std::string tag = el.name();
        const Own* own = nullptr;
        for (const Own& o : kOwn) {
            if (tag == o.tag) own = &o;
        }
        if (own) {
            for (const pugi::xml_attribute at : el.attributes()) {
                bool known = false;
                for (const char* a : own->attrs) {
                    known = known || (a && !std::strcmp(a, at.name()));
                }
                if (!known) {
                    spdlog::warn("CharacterFiles: {}: unknown attribute {} on <{}>", path, at.name(), tag);
                }
            }
            continue;
        }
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
    spdlog::info("CharacterFiles: {}: {} file(s) of its own, {} motion remap(s)", path, out.redirects.size(),
                 out.remaps.size());
    return true;
}

void apply(const Files& files, const Files& previous)
{
    for (const Files::AttackRate& rate : previous.attack_rates) {
        blown_rate::set(rate.file.c_str(), rate.entry, 1.0f);   // a line removed from the file goes with the room
    }
    for (const Files::AttackRate& rate : files.attack_rates) {
        blown_rate::set(rate.file.c_str(), rate.entry, rate.rate);
    }
    if (files.path.empty()) {
        return;
    }
    // online, the machines compare the files that decide the simulation (sdk/LoadedFiles; it keeps only those kinds:
    // chains, collision, tables, not models or sounds): the list itself, and each file it puts in as the loose copy
    // the game would take, so they're compared also when LoadOrder (which notes the game's own lookups) is off
    loaded_files::note(files.path);
    for (const Redirect& redirect : files.redirects) {
        const auto extension = extensionMap.find(redirect.cls);
        if (extension != extensionMap.end()) {
            loaded_files::note("nativePC\\" + redirect.to + "." + extension->second);
        }
    }
}

std::string path_of(const Files& f, const std::string& field, bool dante)
{
    for (const Redirect& r : f.redirects) {
        if (r.field == field) {
            return r.to;
        }
    }
    for (const Field& k : kFields) {
        if (field == std::string(k.element) + "." + k.attribute) {
            const char* p = dante ? k.dante : k.nero;
            return p ? p : "";
        }
    }
    const char* pre = dante ? "pl006" : "pl000";
    char buf[64];
    int n = -1;
    if (std::sscanf(field.c_str(), "coat_chains.chain[%d]", &n) == 1 && n >= 0 && n < kCoatChains) {
        std::snprintf(buf, sizeof buf, "model\\game\\%s\\%s_03_%02d", pre, pre, n);
        return buf;
    }
    if (std::sscanf(field.c_str(), "motion[%d]", &n) == 1 && n >= 0 && n < 16 && setup_bank(dante, n)) {
        if (field.find(".body") != std::string::npos) {
            std::snprintf(buf, sizeof buf, "motion\\%s\\%s_%02d", pre, pre, n + 1);
        } else {
            std::snprintf(buf, sizeof buf, "motion\\%s_03\\%s_03_%02d", pre, pre, n + 1);
        }
        return buf;
    }
    return "";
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
