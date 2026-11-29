#include "LoadedFiles.hpp"
#include "TestSwitch.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

namespace loaded_files {
namespace {

namespace fs = std::filesystem;

// The classes that change the simulation, by extension (misc/extension.cpp): collision (.sbc), its index (.idx),
// hit shapes (.col), attack / defence tables, the cancel and parameter tables (.bin), chains, motions, placements,
// schedulers, hit events, enemy routes and navigation, and the mods' own lists (.xml).
const char* const kKinds[] = {"sbc", "idx", "col", "atk", "dfd", "bin", "clt", "phs", "lmt", "mot",
                              "pla", "sdl", "evh", "rut", "nav", "xml"};

std::mutex g_lock;
std::set<std::string> g_noted;          // normal paths
std::atomic<uint32_t> g_serial{0};

struct Seen {
    bool exists = false;
    uintmax_t size = 0;
    fs::file_time_type time{};
    uint32_t hash = 0;
};
std::map<std::string, Seen> g_seen;     // what this disk holds at a path (under g_lock)

std::string lower(std::string s)
{
    for (char& c : s) {
        c = c == '/' ? '\\' : (char)std::tolower((unsigned char)c);
    }
    return s;
}

// Relative to the game folder, lower case, backslashes: the same file has the same name on every machine.
std::string normal(const std::string& path)
{
    static const std::string base = lower(fs::current_path().string()) + "\\";
    std::string p = lower(path);
    if (p.compare(0, base.size(), base) == 0) {
        p.erase(0, base.size());
    }
    while (p.compare(0, 2, ".\\") == 0) {
        p.erase(0, 2);
    }
    return p;
}

bool wanted(const std::string& p)
{
    const size_t dot = p.rfind('.');
    if (dot == std::string::npos || p.find(':') != std::string::npos || p.find("..") != std::string::npos ||
        p.compare(0, 1, "\\") == 0) {
        return false;   // no extension, or outside the game folder
    }
    const std::string ext = p.substr(dot + 1);
    for (const char* k : kKinds) {
        if (ext == k) {
            return true;
        }
    }
    return false;
}

uint32_t fnv(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    uint32_t h = 2166136261u;
    char buf[1 << 16];
    while (f) {
        f.read(buf, sizeof buf);
        const std::streamsize n = f.gcount();
        for (std::streamsize i = 0; i < n; ++i) {
            h = (h ^ (uint8_t)buf[i]) * 16777619u;
        }
    }
    return h;
}

// This disk's copy (under g_lock): read again only when its size or write time changed.
const Seen& look(const std::string& p)
{
    Seen& s = g_seen[p];
    std::error_code ec;
    const bool exists = fs::is_regular_file(p, ec);
    if (!exists) {
        s = Seen{};
        return s;
    }
    const uintmax_t size = fs::file_size(p, ec);
    const fs::file_time_type time = fs::last_write_time(p, ec);
    if (!s.exists || s.size != size || s.time != time) {
        s.exists = true;
        s.size = size;
        s.time = time;
        s.hash = fnv(p);
    }
    return s;
}

struct Line {
    bool exists = false;
    uintmax_t size = 0;
    uint32_t hash = 0;
};

std::map<std::string, Line> parse(const std::string& text)
{
    std::map<std::string, Line> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.size() > 2 && line[0] == '-' && line[1] == ' ') {
            out[line.substr(2)] = Line{};
            continue;
        }
        const size_t a = line.find(' ');
        const size_t b = a == std::string::npos ? a : line.find(' ', a + 1);
        if (b == std::string::npos || b + 1 >= line.size()) {
            continue;
        }
        Line l;
        l.exists = true;
        l.size = std::strtoull(line.substr(0, a).c_str(), nullptr, 10);
        l.hash = (uint32_t)std::strtoul(line.substr(a + 1, b - a - 1).c_str(), nullptr, 16);
        out[line.substr(b + 1)] = l;
    }
    return out;
}

} // namespace

void note(const std::string& path)
{
    std::string p = normal(path);
    if (!wanted(p)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_noted.insert(std::move(p)).second) {
        ++g_serial;
    }
}

uint32_t serial()
{
    return g_serial.load();
}

std::string text(const std::vector<std::string>& also)
{
    // test switch DMC4_TEST_FILE_SKEW=<path>: this machine names that file with another hash (the others list it as
    // differing)
    static const char* const skew_switch = test_switch("DMC4_TEST_FILE_SKEW");
    static const std::string skew = skew_switch ? normal(skew_switch) : std::string();
    std::lock_guard<std::mutex> lock(g_lock);
    std::set<std::string> all = g_noted;
    if (!skew.empty()) {
        all.insert(skew);
    }
    for (const std::string& a : also) {
        const std::string p = normal(a);
        if (wanted(p)) {
            all.insert(p);
        }
    }
    std::string out;
    char head[40];
    for (const std::string& p : all) {
        const Seen& s = look(p);
        if (s.exists) {
            snprintf(head, sizeof head, "%llu %08X ", (unsigned long long)s.size, p == skew ? s.hash ^ 1u : s.hash);
            out += head;
        } else {
            out += "- ";
        }
        out += p;
        out += '\n';
    }
    return out;
}

std::vector<std::string> paths(const std::string& text)
{
    std::vector<std::string> out;
    for (const auto& [p, l] : parse(text)) {
        out.push_back(p);
    }
    return out;
}

std::vector<std::string> differences(const std::string& theirs, const char* them)
{
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(g_lock);
    for (const auto& [p, l] : parse(theirs)) {
        if (!wanted(p)) {
            continue;
        }
        const Seen& s = look(p);
        if (s.exists && !l.exists) {
            out.push_back(p + " (missing on " + them + ")");
        } else if (!s.exists && l.exists) {
            out.push_back(p + " (missing here)");
        } else if (s.exists && (s.size != l.size || s.hash != l.hash)) {
            out.push_back(p + " (differs)");
        }
    }
    return out;
}

} // namespace loaded_files
