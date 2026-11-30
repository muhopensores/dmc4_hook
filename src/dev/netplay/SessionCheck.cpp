#include "SessionCheck.hpp"
#include "Lobby.hpp"
#include "../plugins/PluginHost.hpp"
#include "../../sdk/TestSwitch.hpp"

#include <windows.h>
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>

namespace session_check {
namespace {

std::string module_path(HMODULE module)
{
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        return {};
    }
    char out[MAX_PATH * 3] = {};
    WideCharToMultiByte(CP_UTF8, 0, path, -1, out, sizeof out, nullptr, nullptr);
    return out;
}

std::string hex8(uint32_t h)
{
    char hex[16];
    snprintf(hex, sizeof hex, "%08X", h);
    return hex;
}

bool read_file(const std::string& path, std::string& bytes)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        return false;
    }
    bytes.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return true;
}

// the file's content hash as 8 hex digits ("missing" when it can't be read)
std::string file_hash(const std::string& path)
{
    std::string bytes;
    return read_file(path, bytes) ? hex8(lobby::text_hash(bytes)) : "missing";
}

// The exe's sections (the code and data the game runs), without its headers: the 4 GB patch
// (DevilMayCry4_DX9_laa.exe) sets the large-address-aware flag and the checksum there and nothing else, so a patched
// and a plain copy of one exe hash the same. A file that isn't a readable PE hashes whole.
std::string exe_hash(const std::string& path)
{
    std::string bytes;
    if (!read_file(path, bytes)) {
        return "missing";
    }
    const auto* p = reinterpret_cast<const uint8_t*>(bytes.data());
    const size_t n = bytes.size();
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(p);
    if (n < sizeof(IMAGE_DOS_HEADER) || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        (size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS32) > n) {
        return hex8(lobby::text_hash(bytes));
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(p + dos->e_lfanew);
    const size_t first = (size_t)dos->e_lfanew + offsetof(IMAGE_NT_HEADERS32, OptionalHeader) + nt->FileHeader.SizeOfOptionalHeader;
    const size_t count = nt->FileHeader.NumberOfSections;
    if (nt->Signature != IMAGE_NT_SIGNATURE || first + count * sizeof(IMAGE_SECTION_HEADER) > n) {
        return hex8(lobby::text_hash(bytes));
    }
    std::string sections;
    for (size_t i = 0; i < count; ++i) {
        const auto* s = reinterpret_cast<const IMAGE_SECTION_HEADER*>(p + first + i * sizeof(IMAGE_SECTION_HEADER));
        if (s->PointerToRawData < n) {
            const size_t size = std::min<size_t>(s->SizeOfRawData, n - s->PointerToRawData);
            sections.append(bytes, s->PointerToRawData, size);
        }
    }
    return hex8(lobby::text_hash(sections));
}

std::map<std::string, std::string> parse(const std::string& text)
{
    std::map<std::string, std::string> out;
    std::istringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        const size_t space = line.rfind(' ');
        if (space != std::string::npos && space > 0) {
            out[line.substr(0, space)] = line.substr(space + 1);
        }
    }
    return out;
}

std::string display(const std::string& name)
{
    if (name == "exe") {
        return "the game exe";
    }
    if (name == "dll") {
        return "dmc4_hook.dll";
    }
    return name;   // "plugin <file>"
}

} // namespace

const std::string& code_text()
{
    static const std::string text = [] {
        std::vector<std::string> lines;
        lines.push_back("exe " + exe_hash(module_path(nullptr)));
        HMODULE self = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCSTR)&code_text, &self);
        lines.push_back("dll " + file_hash(module_path(self)));
        for (const plugins::Info& p : plugins::list()) {
            if (p.state == "running") {   // switched off or failed: none of its code runs
                lines.push_back("plugin " + p.file + " " + file_hash("plugins\\" + p.file));
            }
        }
        if (test_switch("DMC4_TEST_CODE")) {   // test switch: a plugin only this machine has, for the check's warning
            lines.push_back("plugin test_only_here.dll 00000000");
        }
        std::sort(lines.begin(), lines.end());
        std::string out;
        for (const std::string& l : lines) {
            out += l + "\n";
        }
        return out;
    }();
    return text;
}

std::vector<std::string> differences(const std::string& mine, const std::string& theirs, const char* them)
{
    const auto a = parse(mine), b = parse(theirs);
    std::vector<std::string> out;
    for (const auto& [name, hash] : a) {
        const auto it = b.find(name);
        if (it == b.end()) {
            out.push_back(display(name) + " (only here)");
        } else if (it->second != hash) {
            out.push_back(display(name));
        }
    }
    for (const auto& [name, hash] : b) {
        if (!a.count(name)) {
            out.push_back(display(name) + " (only on " + them + ")");
        }
    }
    return out;
}

} // namespace session_check
