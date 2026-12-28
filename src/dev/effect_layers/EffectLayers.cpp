#include "EffectLayers.hpp"
#include "../../ModFramework.hpp"
#include "../ps_bind.hpp"
#include "../shader_file.hpp"
#include "../../sdk/Devil4.hpp"
#include "../../sdk/FrameHooks.hpp"
#include <spdlog/spdlog.h>
#include <d3d9.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// Notes and addresses: EffectLayers.hpp, Vibed\RE\efl_layered_shader.md (DX9 exe).

bool EffectLayers::mod_enabled = true;

namespace effect_layers {
namespace {

constexpr uintptr_t kLoadSite      = 0xA3DD10;   // rEffectList::create_resource_infos entry (8 bytes replaced)
constexpr uintptr_t kGeneratorSite = 0x96B655;   // uEffectVFR::initGeneratorParam after the attribute bits (7 bytes)
constexpr uintptr_t kSetTechnique  = 0xA35670;   // sPrim::setPrimitiveTechnique (wrapped)
constexpr uintptr_t kSPrimInstance = 0xE559D4;   // sPrim::mpInstance
constexpr uintptr_t kShaderInstance = 0xE55700;  // sShader::mpInstance
constexpr uintptr_t kTechniques    = 0x4838;     // sShader: mpTechnique[]
constexpr uintptr_t kTechInfo      = 0x10;       // technique: permutation info
constexpr uint32_t  kPrimSlotIndex = 1962;       // sPrim[1962]: XfPrim's technique slot
enum InfoField { kTableLength = 0, kPermutations = 2, kPsCount = 3, kTable = 6, kPsRecords = 8 };

constexpr uintptr_t kListContent   = 0x64;       // rEffectList: ContentPtr
constexpr uintptr_t kListSize      = 0x68;       //              contentSize
constexpr uintptr_t kRootGenerators = 0x1BC;     // uEffectVFR: Generator array
constexpr uintptr_t kGeneratorSize = 0x220;
constexpr uintptr_t kGenBlock      = 0xB0;       // Generator: the record's generator block in the content
constexpr uintptr_t kGenAttribute  = 0xDC;       // Generator: prim attribute word
constexpr uintptr_t kTransTechSlot = 0x2AA0;     // cTrans::mTechniqueSlot
constexpr uintptr_t kTransState    = 0x2AA4;     // cTrans::mStateDirty (permutation in bits 8-28)

constexpr uint32_t kTag = 0x52594C58u;           // "XLYR"
constexpr uint32_t kEntrySize = 0x90;
constexpr int      kSlots = 4096;                // slot 0 = none; bits 20-31 of the attribute word
constexpr int      kSlotShift = 20;
constexpr uint32_t kMaxExt = 16384;              // extra permutations / pixel shader records
constexpr UINT     kFirstRegister = 176;
constexpr UINT     kRegisterCount = 12;
constexpr DWORD    kNoiseSampler = 9;           // a record's own noise texture (noise_path); s9 is used by nothing else
constexpr uintptr_t kTextureDti = 0xEAD680;      // rTexture::DTI
constexpr uintptr_t kTextureTrans = 0xCC;        // rTexture: cTrans::Texture
constexpr uintptr_t kTransTexture = 0x10;        // cTrans::Texture: the D3D9 texture
constexpr uint64_t kSlotQuarantine = 600;        // frames a freed slot rests before reuse (prims in flight)

enum Feature : uint16_t { MASK = 1, LAYER2 = 2, NOISE = 4, DISSOLVE = 8, CARD_UV = 0x10, REFRACT_MASK = 0x20, HIDE_STOCK = 0x40 };

constexpr char kSourcePath[] = "nativePC\\shader\\effect_layers\\effect_layers.hlsl";
constexpr char kCacheDir[] = "nativePC\\shader\\effect_layers\\cache";
constexpr char kCacheTag[] = "layers3 ps_3_0 O3";

const char kEmbedded[] =
#include "effect_layers.inc"
    ;

template <class T> inline T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

// HIDE_STOCK's stand-in when a record can't be drawn layered: ps_3_0 { def c0, -1, 0, 0, 0; mov r0, c0.x; texkill r0;
// mov oC0, c0.y } (d3dcompiler_47 from clip(-1), comments stripped)
const uint32_t kHideCode[] = { 0xFFFF0300u, 0x05000051u, 0xA00F0000u, 0xBF800000u, 0x00000000u, 0x00000000u, 0x00000000u,
                               0x02000001u, 0x800F0000u, 0xA0000000u, 0x01000041u, 0x800F0000u, 0x02000001u, 0x800F0800u,
                               0xA0550000u, 0x0000FFFFu };

#pragma pack(push, 1)
struct Settings {                                 // one XLYR entry, as the file has it
    uint16_t record;
    uint16_t features;
    uint8_t  layer2_mode;
    uint8_t  noise_targets;
    uint8_t  mask_channel;
    uint8_t  clock;
    float    layer1[4];                           // scroll u, v, tile u, v
    float    mask[4];
    float    layer2[4];
    float    noise[4];
    float    noise_strength, layer2_strength, mask_contrast, mask_bias;
    float    edge_width, softness, edge_intensity, alpha_full;
    float    edge_colour[4];
    float    grid[4];                             // origin u, v, cell u, v
    uint32_t noise_path;
    uint32_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(Settings) == kEntrySize, "XLYR entry layout");

Settings neutral() {
    Settings s{};
    for (float* layer : { s.layer1, s.mask, s.layer2, s.noise }) { layer[2] = 1.0f; layer[3] = 1.0f; }
    s.layer2_strength = 1.0f;
    s.mask_contrast = 1.0f;
    s.softness = 0.05f;
    s.edge_intensity = 1.0f;
    s.alpha_full = 1.0f;
    for (float& c : s.edge_colour) c = 1.0f;
    s.grid[2] = s.grid[3] = 1.0f;
    return s;
}

struct ListInfo {
    uintptr_t list = 0;
    uintptr_t content = 0;
    uint32_t  size = 0;
    std::vector<Settings> entries;                // sorted by record
    std::vector<uint16_t> slots;                  // per entry
    std::vector<uintptr_t> noise;                 // per entry: its noise_path's rTexture, 0 = none
};

struct Slot {
    Settings settings{};
    uintptr_t noise = 0;                          // rTexture of noise_path (held for good), 0 = none
    bool     used = false;
    uint64_t freed_at = 0;
    std::atomic<bool> logged{ false };
};

std::mutex            g_lists_mutex;
std::vector<ListInfo> g_lists;
std::atomic<int>      g_list_count{ 0 };
Slot                  g_slots[kSlots];
std::atomic<uint64_t> g_clock{ 0 };               // game frames, stopped on pause

// ---- counters for the panel / log
std::atomic<uint32_t> g_layered_draws{ 0 }, g_stock_draws{ 0 }, g_hidden_draws{ 0 };
uint32_t              g_shown_layered = 0, g_shown_stock = 0, g_shown_hidden = 0;
std::atomic<int>      g_mapping_logged{ 0 };
std::atomic<int>      g_mapping_mismatch{ 0 };
std::string           g_last_error;

uint64_t frames_now() { return g_clock.load(std::memory_order_relaxed); }

// ---- slots (under g_lists_mutex)
uint16_t take_slot(const Settings& s, uintptr_t noise) {
    const uint64_t now = frames_now();
    for (int i = 1; i < kSlots; ++i) {
        Slot& slot = g_slots[i];
        if (slot.used || (slot.freed_at && now - slot.freed_at < kSlotQuarantine)) continue;
        slot.settings = s;
        slot.noise = noise;
        slot.used = true;
        slot.logged = false;
        return (uint16_t)i;
    }
    return 0;
}

void free_slots(const ListInfo& info) {
    for (uint16_t i : info.slots)
        if (i) { g_slots[i].used = false; g_slots[i].freed_at = std::max<uint64_t>(1, frames_now()); }
}

// ---- the block
// content / size are the list's own buffer, just filled by the loader: every read below stays inside it
bool parse_block(uintptr_t content, uint32_t size, std::vector<Settings>& out, std::vector<std::string>& paths,
                 std::string& why) {
    {
        if (size < 8 + 0x18) return false;
        if (at<uint32_t>(content, size - 4) != kTag) return false;
        const uint32_t block_size = at<uint32_t>(content, size - 8);
        if (block_size < 0x18 + 8 || block_size > size) { why = "block size out of range"; return false; }
        const uintptr_t block = content + size - block_size;
        if (at<uint32_t>(block, 0) != kTag) { why = "no header tag"; return false; }
        const uint16_t version = at<uint16_t>(block, 4);
        const uint16_t count = at<uint16_t>(block, 6);
        const uint32_t entry_size = at<uint32_t>(block, 8);
        if (version < 1) { why = "version 0"; return false; }
        if (entry_size == 0 || 0x18 + (uint64_t)entry_size * count + 8 > block_size) { why = "entries past the block"; return false; }
        const uint32_t take = std::min(entry_size, kEntrySize);
        const uint32_t strings = at<uint32_t>(block, 0x0C);
        const uint32_t strings_size = at<uint32_t>(block, 0x10);
        const bool strings_ok = strings_size && strings >= 0x18 && (uint64_t)strings + strings_size + 8 <= block_size;
        std::vector<std::pair<Settings, std::string>> read;
        for (uint32_t i = 0; i < count; ++i) {
            Settings s = neutral();
            std::memcpy(&s, reinterpret_cast<const void*>(block + 0x18 + (uintptr_t)entry_size * i), take);
            std::string path;
            if (take >= 0x8C && s.noise_path && strings_ok && s.noise_path < strings_size) {
                const char* p = reinterpret_cast<const char*>(block + strings + s.noise_path);
                path.assign(p, strnlen(p, std::min<size_t>(strings_size - s.noise_path, 127)));
            }
            read.emplace_back(s, std::move(path));
        }
        std::stable_sort(read.begin(), read.end(), [](const auto& a, const auto& b) { return a.first.record < b.first.record; });
        for (auto& [s, path] : read) { out.push_back(s); paths.push_back(std::move(path)); }
        return true;
    }
}

// game path (no extension) -> rTexture, loaded once and kept: the render thread may still draw with it
std::mutex                                 g_noise_mutex;
std::unordered_map<std::string, uintptr_t> g_noise_textures;

uintptr_t noise_texture(const std::string& path) {
    {
        std::lock_guard<std::mutex> lock(g_noise_mutex);
        auto it = g_noise_textures.find(path);
        if (it != g_noise_textures.end()) return it->second;
    }
    char buffer[128];
    strncpy_s(buffer, path.c_str(), _TRUNCATE);
    const uintptr_t tex = (uintptr_t)devil4_sdk::get_stuff_from_files((MtDTI*)kTextureDti, buffer, 1);
    if (!tex) spdlog::warn("[EffectLayers] noise texture {} didn't load", path);
    else spdlog::info("[EffectLayers] noise texture {}", path);
    std::lock_guard<std::mutex> lock(g_noise_mutex);
    g_noise_textures.emplace(path, tex);              // a failure too: no retry per list
    return tex;
}

void __stdcall on_load(uintptr_t list) {
    if (!list) return;
    const uintptr_t content = at<uintptr_t>(list, kListContent);
    const uint32_t size = at<uint32_t>(list, kListSize);
    std::vector<Settings> entries;
    std::vector<std::string> paths;
    std::string why;
    const bool layered = content && parse_block(content, size, entries, paths, why);
    // noise_path: loaded here as the list's own textures are (create_particle_resources, just after), held for good
    std::vector<uintptr_t> noise(entries.size(), 0);
    if (layered)
        for (size_t i = 0; i < paths.size(); ++i)
            if (!paths[i].empty()) noise[i] = noise_texture(paths[i]);
    std::lock_guard<std::mutex> lock(g_lists_mutex);
    // a list loaded again, or a new one where a freed one's content was
    for (size_t i = 0; i < g_lists.size();) {
        const ListInfo& old = g_lists[i];
        const bool overlaps = content && old.content < content + size && content < old.content + old.size;
        if (old.list == list || overlaps) {
            free_slots(old);
            g_lists.erase(g_lists.begin() + (ptrdiff_t)i);
        } else {
            ++i;
        }
    }
    if (!why.empty()) {
        g_last_error = why;
        spdlog::warn("[EffectLayers] list {:#x}: XLYR block not read: {}", list, why);
    }
    if (layered) {
        ListInfo info;
        info.list = list;
        info.content = content;
        info.size = size;
        info.entries = std::move(entries);
        info.noise = std::move(noise);
        for (size_t i = 0; i < info.entries.size(); ++i) info.slots.push_back(take_slot(info.entries[i], info.noise[i]));
        spdlog::info("[EffectLayers] list {:#x}: XLYR block, {} entries", list, info.entries.size());
        g_lists.push_back(std::move(info));
    }
    g_list_count = (int)g_lists.size();
}

// generator `gen` of root `root` has its attribute bits: a listed record's gets its slot
void __stdcall on_generator(uintptr_t root, uintptr_t gen) {
    if (g_list_count.load(std::memory_order_relaxed) == 0) return;   // also when off: HIDE_STOCK needs the slot
    const uintptr_t block = at<uintptr_t>(gen, kGenBlock);
    const uintptr_t first = at<uintptr_t>(root, kRootGenerators);
    if (!block || gen < first) return;
    const uint32_t number = (uint32_t)((gen - first) / kGeneratorSize);
    std::lock_guard<std::mutex> lock(g_lists_mutex);
    for (const ListInfo& info : g_lists) {
        if (block < info.content || block >= info.content + info.size) continue;
        // GeneratorNo = record index (inferred): record n's generator offset should name this block
        const uint32_t word = number * 16 + 4 <= info.size ? at<uint32_t>(info.content, number * 16) : 0;
        const bool same = info.content + (word >> 8) == block;
        if (!same) ++g_mapping_mismatch;
        if (g_mapping_logged < 8) {
            ++g_mapping_logged;
            spdlog::info("[EffectLayers] generator {} of list {:#x}: block +{:#x}, record {} names +{:#x} ({})", number,
                         info.list, block - info.content, number, word >> 8, same ? "same" : "DIFFERENT");
        }
        auto it = std::lower_bound(info.entries.begin(), info.entries.end(), number,
                                   [](const Settings& s, uint32_t n) { return s.record < n; });
        if (it == info.entries.end() || it->record != number) return;
        const uint16_t slot = info.slots[(size_t)(it - info.entries.begin())];
        if (!slot) return;
        uint32_t& attribute = at<uint32_t>(gen, kGenAttribute);
        attribute = (attribute & ((1u << kSlotShift) - 1)) | ((uint32_t)slot << kSlotShift);
        return;
    }
}

// ---- shaders: one compile per stock pixel shader record it stands in for
using Defines = std::vector<std::pair<std::string, std::string>>;

struct Blob : IUnknown {
    virtual void* STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
};
struct Macro { const char* name; const char* definition; };
using D3DCompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const Macro*, void*, const char*, const char*, UINT,
                                      UINT, Blob**, Blob**);
constexpr UINT kOptimize3 = 1u << 15;

D3DCompileFn compiler() {
    static D3DCompileFn fn = [] {
        HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
        return dll ? (D3DCompileFn)GetProcAddress(dll, "D3DCompile") : nullptr;
    }();
    return fn;
}

// The constant table (HAS_ / REG_ per parameter, REG_<name>_<k> for the k-th register of a matrix), whether the shader
// reads a COLOR input (the fog), and the texcoord the soft fade's depth comes in (an input declared .z only; -1 = none)
bool read_shader(const uint32_t* code, Defines& out, bool& fog, int& depth_input) {
    fog = false;
    depth_input = -1;
    {   // the game's own record bytecode (XfPrim, loaded): read as it is
        if (!code || code[0] != 0xFFFF0300u) return false;
        bool table = false;
        for (size_t i = 1; i < 0x10000;) {
            const uint32_t tok = code[i];
            if (tok == 0x0000FFFFu) break;
            if ((tok & 0xFFFF) == 0xFFFE) {
                const uint32_t n = (tok >> 16) & 0x7FFF;
                if (!table && n >= 8 && code[i + 1] == 0x42415443u) {            // 'CTAB'
                    const auto* base = reinterpret_cast<const uint8_t*>(&code[i + 2]);
                    const uint32_t count = *reinterpret_cast<const uint32_t*>(base + 12);
                    const uint32_t info = *reinterpret_cast<const uint32_t*>(base + 16);
                    for (uint32_t k = 0; k < count && k < 64; ++k) {
                        const uint8_t* c = base + info + 20 * k;
                        const uint32_t name = *reinterpret_cast<const uint32_t*>(c);
                        const uint16_t set = *reinterpret_cast<const uint16_t*>(c + 4);
                        const uint16_t index = *reinterpret_cast<const uint16_t*>(c + 6);
                        const uint16_t registers = *reinterpret_cast<const uint16_t*>(c + 8);
                        if (set > 3) return false;
                        std::string s;
                        for (uint32_t p = name; base[p] && s.size() < 64; ++p) s += (char)base[p];
                        out.emplace_back("HAS_" + s, "1");
                        out.emplace_back("REG_" + s, std::string(1, "bics"[set]) + std::to_string(index));
                        for (uint16_t r = 1; r < registers && r < 4; ++r)
                            out.emplace_back("REG_" + s + "_" + std::to_string(r),
                                             std::string(1, "bics"[set]) + std::to_string(index + r));
                    }
                    table = true;
                }
                i += 1 + n;
                continue;
            }
            if ((tok & 0xFFFF) == 0x1F) {                                        // dcl: usage token, register token
                const uint32_t usage = code[i + 1] & 0x1F;
                const uint32_t reg = code[i + 2];
                const uint32_t type = ((reg >> 28) & 7) | ((reg >> 8) & 0x18);
                if (usage == 10 && type == 1) fog = true;                        // D3DDECLUSAGE_COLOR on an input
                if (usage == 5 && type == 1 && ((reg >> 16) & 0xF) == 0x4)       // TEXCOORDn.z: the soft fade's depth
                    depth_input = (int)((code[i + 1] >> 16) & 0xF);
            }
            i += 1 + ((tok >> 24) & 0xF);
        }
        return table;
    }
}

enum TemplateState : int { NONE = 0, REQUESTED, READY, FAILED };
struct Template {
    std::atomic<int>     state{ NONE };
    Defines              defines;
    std::vector<uint8_t> code;                    // stable once READY
    std::string          error;
};
constexpr int kMaxStockPs = 512;
Template g_templates[kMaxStockPs];

std::mutex        g_request_mutex;
std::vector<int>  g_requests;                     // stock pixel shader indices to compile
std::atomic<bool> g_compiling{ false };
bool              g_from_file = false;
int               g_compiled = 0, g_failed = 0;

std::string read_source(bool& from_file) {
    std::ifstream f(kSourcePath, std::ios::binary);
    if (f) {
        std::stringstream ss;
        ss << f.rdbuf();
        std::string s = ss.str();
        if (!s.empty()) { from_file = true; return s; }
    }
    from_file = false;
    return kEmbedded;
}

void start_compile() {
    std::vector<int> jobs;
    {
        std::lock_guard<std::mutex> lock(g_request_mutex);
        jobs.swap(g_requests);
    }
    if (jobs.empty()) return;
    D3DCompileFn fn = compiler();
    if (!fn) {
        for (int p : jobs) { g_templates[p].error = "d3dcompiler_47.dll not found"; g_templates[p].state = FAILED; }
        return;
    }
    auto source = std::make_shared<std::string>(read_source(g_from_file));
    g_compiling = true;
    std::thread([fn, source, jobs] {
        std::error_code ec;
        std::filesystem::create_directories(kCacheDir, ec);
        for (int p : jobs) {
            Template& t = g_templates[p];
            uint64_t h = 1469598103934665603ull;
            auto mix = [&h](const std::string& s) {
                for (unsigned char ch : s) { h ^= ch; h *= 1099511628211ull; }
                h ^= 0xFF;
                h *= 1099511628211ull;
            };
            mix(kCacheTag);
            mix(*source);
            for (const auto& [name, value] : t.defines) { mix(name); mix(value); }
            char file[200];
            snprintf(file, sizeof file, "%s\\%016llx.cso", kCacheDir, (unsigned long long)h);
            std::vector<uint8_t> code;
            {
                std::ifstream f(file, std::ios::binary);
                if (f) {
                    code.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
                    if (!(code.size() >= 8 && code.size() % 4 == 0 && code[2] == 0xFF && code[3] == 0xFF)) code.clear();
                }
            }
            if (code.empty()) {
                std::vector<Macro> macros;
                for (const auto& [name, value] : t.defines) macros.push_back({ name.c_str(), value.c_str() });
                macros.push_back({ nullptr, nullptr });
                Blob* blob = nullptr;
                Blob* errors = nullptr;
                const HRESULT hr = fn(source->data(), source->size(), "effect_layers.hlsl", macros.data(), nullptr, "main",
                                      "ps_3_0", kOptimize3, 0, &blob, &errors);
                if (SUCCEEDED(hr) && blob) {
                    const auto* bytes = static_cast<const uint8_t*>(blob->GetBufferPointer());
                    code.assign(bytes, bytes + blob->GetBufferSize());
                }
                if (errors) {
                    if (FAILED(hr)) t.error.assign(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
                    errors->Release();
                }
                if (blob) blob->Release();
                if (!code.empty()) {
                    std::ofstream f(file, std::ios::binary | std::ios::trunc);
                    f.write(reinterpret_cast<const char*>(code.data()), (std::streamsize)code.size());
                }
            }
            if (code.empty()) {
                if (t.error.empty()) t.error = "compile failed";
                spdlog::warn("[EffectLayers] stock pixel shader {}: {}", p, t.error);
                t.state.store(FAILED, std::memory_order_release);
                continue;
            }
            t.code = std::move(code);
            t.state.store(READY, std::memory_order_release);
        }
        g_compiling = false;
    }).detach();
}

// ---- XfPrim's table, made bigger once (build thread, under g_ext_mutex)
std::mutex g_ext_mutex;
uint32_t*  g_info = nullptr;                      // the technique info the copies were made for
uint32_t   g_base_length = 0;                     // stock table length: extra permutations start here
uint32_t   g_stock_ps = 0;
uint32_t*  g_table = nullptr;
uintptr_t* g_ps_array = nullptr;
uint32_t   g_next = 0;                            // extra permutations / records made
std::unordered_map<uint32_t, uint32_t> g_ext;     // (slot << 16 | stock permutation) -> extra permutation, 0 = stock

struct Record { uintptr_t rec; uint16_t slot; };
std::mutex          g_records_mutex;
std::vector<Record> g_new_records;                // made on the build thread, taken by the render thread

uint32_t* prim_info() {
    const uintptr_t sprim = at<uintptr_t>(kSPrimInstance, 0);
    const uintptr_t shader = at<uintptr_t>(kShaderInstance, 0);
    if (!sprim || !shader) return nullptr;
    const uint32_t slot = at<uint32_t>(sprim, 4 * kPrimSlotIndex);
    if (slot > 511) return nullptr;
    const uintptr_t tech = at<uintptr_t>(shader, kTechniques + 4 * slot);
    return tech ? at<uint32_t*>(tech, kTechInfo) : nullptr;
}

bool ensure_tables(uint32_t* info) {
    if (g_info == info && g_table) return true;
    if (!info || !info[kTable] || !info[kPsRecords]) return false;
    const uint32_t length = std::max(info[kTableLength], info[kPermutations]);
    const uint32_t ps_count = info[kPsCount];
    if (length == 0 || length > 0x10000 || ps_count == 0 || ps_count > kMaxStockPs) return false;
    auto* table = new uint32_t[length + kMaxExt];
    auto* ps = new uintptr_t[ps_count + kMaxExt];
    std::memcpy(table, reinterpret_cast<const void*>(info[kTable]), sizeof(uint32_t) * length);
    std::memcpy(ps, reinterpret_cast<const void*>(info[kPsRecords]), sizeof(uintptr_t) * ps_count);
    std::fill(table + length, table + length + kMaxExt, 0u);
    std::fill(ps + ps_count, ps + ps_count + kMaxExt, (uintptr_t)0);
    g_base_length = length;
    g_stock_ps = ps_count;
    g_table = table;
    g_ps_array = ps;
    g_next = 0;
    g_ext.clear();
    MemoryBarrier();
    info[kTable] = (uint32_t)(uintptr_t)table;    // the old arrays stay (the game may hold their pointers)
    info[kPsRecords] = (uint32_t)(uintptr_t)ps;
    g_info = info;
    spdlog::info("[EffectLayers] XfPrim: {} permutations, {} pixel shaders; room for {} layered", length, ps_count, kMaxExt);
    return true;
}

// the extra permutation for a layered prim of `slot` whose stock permutation is `perm`; 0 = draw stock (for now).
// volume: the stock's soft fade, 0 none, 1 VOLUME (attribute 0x200), 2 DEPTH_VOLUME (0x400); a stock pixel shader always
// comes with the same one
uint32_t extra_permutation(uint16_t slot, uint32_t perm, int volume) {
    std::lock_guard<std::mutex> lock(g_ext_mutex);
    uint32_t* info = prim_info();
    if (!ensure_tables(info) || perm >= g_base_length) return 0;
    const uint32_t key = ((uint32_t)slot << 16) | perm;
    auto found = g_ext.find(key);
    if (found != g_ext.end() && found->second) return found->second;
    const uint32_t entry = g_table[perm];
    const uint32_t ps_index = entry & 0xFFFF;
    if (ps_index >= g_stock_ps) return 0;
    Template& t = g_templates[ps_index];
    const int state = t.state.load(std::memory_order_acquire);
    if (state == NONE) {
        const uintptr_t stock = g_ps_array[ps_index];
        bool fog = false;
        int depth_input = -1;
        Defines defines;
        if (!stock || !read_shader(at<const uint32_t*>(stock, 4), defines, fog, depth_input)) {
            t.error = "the stock shader's constant table wasn't readable";
            t.state = FAILED;
            return 0;
        }
        if (volume && depth_input < 0) {
            t.error = "a soft fade permutation without a depth input";
            spdlog::warn("[EffectLayers] stock pixel shader {}: {}", ps_index, t.error);
            t.state = FAILED;
            return 0;
        }
        defines.emplace_back("LAYERS_FOG", fog ? "1" : "0");
        defines.emplace_back("LAYERS_VOLUME", std::to_string(volume));
        if (volume) defines.emplace_back("LAYERS_DEPTH_INPUT", "TEXCOORD" + std::to_string(depth_input));
        t.defines = std::move(defines);
        t.state = REQUESTED;
        std::lock_guard<std::mutex> request(g_request_mutex);
        g_requests.push_back((int)ps_index);
        return 0;
    }
    if (state != READY) return 0;
    if (g_next >= kMaxExt) return 0;
    const uintptr_t stock = g_ps_array[ps_index];
    const uint32_t params = at<uint32_t>(stock, 12) >> 25;
    const size_t bytes = 16 + 4 * (size_t)params;
    auto* rec = new uint8_t[bytes];
    std::memcpy(rec, reinterpret_cast<const void*>(stock), bytes);
    at<uintptr_t>((uintptr_t)rec, 0) = 0;                                  // the game creates the shader on first use
    at<const void*>((uintptr_t)rec, 4) = t.code.data();
    at<uint32_t>((uintptr_t)rec, 8) = (uint32_t)t.code.size();
    const uint32_t ours = g_stock_ps + g_next;
    const uint32_t extra = g_base_length + g_next;
    g_ps_array[ours] = (uintptr_t)rec;
    g_table[extra] = (entry & 0xFFFF0000u) | ours;                         // the stock vertex shader
    ++g_next;
    MemoryBarrier();
    info[kPsCount] = ours + 1;
    g_ext[key] = extra;
    {
        std::lock_guard<std::mutex> records(g_records_mutex);
        g_new_records.push_back({ (uintptr_t)rec, slot });
    }
    return extra;
}

// HIDE_STOCK: the stock permutation's record with the draw-nothing shader; 0 = can't (draw stock)
uint32_t hide_permutation(uint32_t perm) {
    std::lock_guard<std::mutex> lock(g_ext_mutex);
    uint32_t* info = prim_info();
    if (!ensure_tables(info) || perm >= g_base_length) return 0;
    const uint32_t key = 0xFFFF0000u | perm;
    auto found = g_ext.find(key);
    if (found != g_ext.end() && found->second) return found->second;
    const uint32_t entry = g_table[perm];
    const uint32_t ps_index = entry & 0xFFFF;
    if (ps_index >= g_stock_ps || g_next >= kMaxExt) return 0;
    const uintptr_t stock = g_ps_array[ps_index];
    if (!stock) return 0;
    const uint32_t params = at<uint32_t>(stock, 12) >> 25;
    const size_t bytes = 16 + 4 * (size_t)params;
    auto* rec = new uint8_t[bytes];
    std::memcpy(rec, reinterpret_cast<const void*>(stock), bytes);
    at<uintptr_t>((uintptr_t)rec, 0) = 0;
    at<const void*>((uintptr_t)rec, 4) = kHideCode;
    at<uint32_t>((uintptr_t)rec, 8) = (uint32_t)sizeof kHideCode;
    const uint32_t ours = g_stock_ps + g_next;
    const uint32_t extra = g_base_length + g_next;
    g_ps_array[ours] = (uintptr_t)rec;
    g_table[extra] = (entry & 0xFFFF0000u) | ours;
    ++g_next;
    MemoryBarrier();
    info[kPsCount] = ours + 1;
    g_ext[key] = extra;
    return extra;
}

using SetTechniqueFn = uint32_t(__fastcall*)(uintptr_t self, uintptr_t trans, uintptr_t sprim, int a4, int a5, uint32_t word,
                                            uint32_t attribute);
SetTechniqueFn set_technique_original = nullptr;

uint32_t __fastcall set_technique(uintptr_t self, uintptr_t trans, uintptr_t sprim, int a4, int a5, uint32_t word,
                                  uint32_t attribute) {
    uint32_t result = set_technique_original(self, trans, sprim, a4, a5, word, attribute);
    const uint16_t slot = (uint16_t)(attribute >> kSlotShift);
    if (!slot || !g_slots[slot].used) return result;
    // not XfPrim's technique: neither layered nor hidden
    if (sprim && at<uint32_t>(trans, kTransTechSlot) != at<uint32_t>(sprim, 4 * kPrimSlotIndex)) return result;
    uint32_t& state = at<uint32_t>(trans, kTransState);
    const uint32_t perm = (state >> 8) & 0x1FFFFF;
    const bool hide = (g_slots[slot].settings.features & HIDE_STOCK) != 0;
    auto use = [&](uint32_t extra) {
        state = (state & 0xE00000FFu) | (((extra & 0x1FFFFF) | 0x200000) << 8);
        return state;
    };
    // not layered: stock, or nothing for HIDE_STOCK records
    auto stock = [&]() {
        ++g_stock_draws;
        if (!hide) return result;
        const uint32_t nothing = hide_permutation(perm);
        if (!nothing) return result;
        ++g_hidden_draws;
        return use(nothing);
    };
    if (!EffectLayers::mod_enabled) return stock();
    // not layered: refraction (0x1), occlusion (0x20), the PARALLAX soft fade (0x800, crashes even stock)
    if ((attribute & (0x1 | 0x20 | 0x800)) != 0) return stock();
    const int volume = (attribute & 0x200) ? 1 : (attribute & 0x400) ? 2 : 0;   // VolumeBlendRate's soft fade
    // the mask and the dissolve work through alpha: only a source factor of SRCALPHA (the prim word's bits 8-11 =
    // D3DBLEND - 1 = 4; bits 12-15 the destination) is drawn layered; ONE / ZERO / colour-factor passes stay stock
    if (((word >> 8) & 0xF) != 4) {
        if (!g_slots[slot].logged.exchange(true))
            spdlog::info("[EffectLayers] slot {}: source blend {} isn't SRCALPHA (prim word {:#x}): drawn {}", slot,
                         ((word >> 8) & 0xF) + 1, word, hide ? "hidden" : "plain");
        return stock();
    }
    if (!g_slots[slot].logged.exchange(true))
        spdlog::info("[EffectLayers] slot {}: prim word {:#x}, attribute {:#x}, stock permutation {}", slot, word, attribute, perm);
    const uint32_t extra = extra_permutation(slot, perm, volume);   // 0 while its shader compiles, or when it failed
    if (!extra) return stock();
    ++g_layered_draws;
    return use(extra);
}

// ---- constants, bound with our shaders (render thread)
struct Known { IDirect3DPixelShader9* handle; uint16_t slot; };
IDirect3DBaseTexture9* g_noise_handle[kSlots] = {};   // the slot's own noise texture this frame
std::vector<Record> g_records;                    // render thread copy
std::vector<Known>  g_known;                      // sorted by handle
std::vector<size_t> g_pending;                    // records without a handle at the last update
float g_constants[kSlots][kRegisterCount][4];

void fill_constants(uint16_t index, double frames) {
    const Settings& s = g_slots[index].settings;
    float (*c)[4] = g_constants[index];
    auto layer = [&](float* out, const float* in) {
        out[0] = (float)(frames * in[0] - std::floor(frames * in[0]));
        out[1] = (float)(frames * in[1] - std::floor(frames * in[1]));
        out[2] = in[2];
        out[3] = in[3];
    };
    layer(c[0], s.layer1);
    layer(c[1], s.mask);
    layer(c[2], s.layer2);
    layer(c[3], s.noise);
    const bool second = (s.features & LAYER2) != 0;
    IDirect3DBaseTexture9* own = nullptr;
    if (const uintptr_t tex = g_slots[index].noise) {
        const uintptr_t trans = at<uintptr_t>(tex, kTextureTrans);
        own = trans ? at<IDirect3DBaseTexture9*>(trans, kTransTexture) : nullptr;
    }
    g_noise_handle[index] = own;
    // the noise: its own texture (noise_path), else the normal-map slot when layer 2 doesn't use it
    const bool noise = (s.features & NOISE) != 0 && (own || !second);
    c[4][0] = noise ? s.noise_strength : 0.0f;
    c[4][1] = s.layer2_strength;
    c[4][2] = s.mask_contrast;
    c[4][3] = s.mask_bias;
    c[5][0] = s.edge_width;
    c[5][1] = 1.0f / std::max(s.softness, 1e-4f);
    c[5][2] = s.edge_intensity;
    c[5][3] = s.alpha_full;
    std::memcpy(c[6], s.edge_colour, sizeof c[6]);
    c[7][0] = s.grid[0];
    c[7][1] = s.grid[1];
    c[7][2] = 1.0f / (s.grid[2] != 0.0f ? s.grid[2] : 1.0f);
    c[7][3] = 1.0f / (s.grid[3] != 0.0f ? s.grid[3] : 1.0f);
    c[8][0] = (s.features & MASK) ? 1.0f : 0.0f;
    c[8][1] = second ? 1.0f : 0.0f;
    c[8][2] = (float)s.layer2_mode;
    c[8][3] = (s.features & DISSOLVE) ? 1.0f : 0.0f;
    c[9][0] = (s.noise_targets & 1) ? 1.0f : 0.0f;
    c[9][1] = (s.noise_targets & 2) ? 1.0f : 0.0f;
    c[9][2] = (s.noise_targets & 4) ? 1.0f : 0.0f;
    c[9][3] = (s.features & CARD_UV) ? 1.0f : 0.0f;
    for (int k = 0; k < 4; ++k) c[10][k] = (s.mask_channel == (k + 1) % 4) ? 1.0f : 0.0f;   // 0 alpha, 1 r, 2 g, 3 b
    c[11][0] = s.mask_channel == 4 ? 1.0f : 0.0f;
    c[11][1] = noise ? 1.0f : 0.0f;
    c[11][2] = (noise && own) ? 1.0f : 0.0f;
    c[11][3] = 0.0f;
}

void __stdcall on_bind(IDirect3DDevice9* device, IDirect3DPixelShader9* ps) {
    if (g_known.empty() && g_pending.empty()) return;
    auto it = std::lower_bound(g_known.begin(), g_known.end(), ps,
                               [](const Known& k, IDirect3DPixelShader9* p) { return k.handle < p; });
    int slot = 0;
    if (it != g_known.end() && it->handle == ps) {
        slot = it->slot;
    } else {
        for (size_t index : g_pending)
            if (at<IDirect3DPixelShader9*>(g_records[index].rec, 0) == ps) { slot = g_records[index].slot; break; }
    }
    if (!slot) return;
    device->SetPixelShaderConstantF(kFirstRegister, &g_constants[slot][0][0], kRegisterCount);
    if (IDirect3DBaseTexture9* noise = g_noise_handle[slot]) {
        device->SetTexture(kNoiseSampler, noise);
        device->SetSamplerState(kNoiseSampler, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
        device->SetSamplerState(kNoiseSampler, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
        device->SetSamplerState(kNoiseSampler, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        device->SetSamplerState(kNoiseSampler, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        device->SetSamplerState(kNoiseSampler, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
        device->SetSamplerState(kNoiseSampler, D3DSAMP_SRGBTEXTURE, FALSE);
    }
}

void refresh_render_side() {
    {
        std::lock_guard<std::mutex> lock(g_records_mutex);
        g_records.insert(g_records.end(), g_new_records.begin(), g_new_records.end());
        g_new_records.clear();
    }
    g_known.clear();
    g_pending.clear();
    for (size_t i = 0; i < g_records.size(); ++i) {
        auto* handle = at<IDirect3DPixelShader9*>(g_records[i].rec, 0);
        if (handle) g_known.push_back({ handle, g_records[i].slot });
        else g_pending.push_back(i);
    }
    std::sort(g_known.begin(), g_known.end(), [](const Known& a, const Known& b) { return a.handle < b.handle; });
    const double frames = (double)frames_now();
    std::lock_guard<std::mutex> lock(g_lists_mutex);
    for (int i = 1; i < kSlots; ++i)
        if (g_slots[i].used) fill_constants((uint16_t)i, frames);
}

void recompile_all() {
    std::lock_guard<std::mutex> request(g_request_mutex);
    for (int p = 0; p < kMaxStockPs; ++p) {
        Template& t = g_templates[p];
        if (t.state == READY || t.state == FAILED) {
            // the records keep the old bytecode until a restart (the game made their shaders from it)
            t.state = REQUESTED;
            t.error.clear();
            g_requests.push_back(p);
        }
    }
}

const bool g_source_listed = shader_file::add({ "Layered effects", kSourcePath, kEmbedded, [] { recompile_all(); }, 6 });

// ---- hooks
uintptr_t jmp_ret_load = 0, jmp_ret_generator = 0;

// 0xA3DD10, 8 bytes: sub esp, 8 / push ebx / mov ebx, [esp+10h]  ([esp+4] = the rEffectList)
naked void detour_load() {
    _asm {
        pushad
        push dword ptr [esp + 0x24]
        call on_load                // __stdcall
        popad
        sub esp, 8
        push ebx
        mov ebx, [esp + 0x10]
        jmp dword ptr [jmp_ret_load]
    }
}

// 0x96B655, 7 bytes: movzx eax, byte ptr [ecx+1] / cmp eax, 3  (edi = the generator, ebx = the uEffectVFR)
naked void detour_generator() {
    _asm {
        pushad
        push edi
        push ebx
        call on_generator           // __stdcall
        popad
        movzx eax, byte ptr [ecx + 1]
        cmp eax, 3
        jmp dword ptr [jmp_ret_generator]
    }
}

bool sites_match() {
    static const uint8_t load[8] = { 0x83, 0xEC, 0x08, 0x53, 0x8B, 0x5C, 0x24, 0x10 };
    static const uint8_t generator[7] = { 0x0F, 0xB6, 0x41, 0x01, 0x83, 0xF8, 0x03 };
    static const uint8_t technique[9] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC, 0x24 };
    return std::memcmp(reinterpret_cast<const void*>(kLoadSite), load, sizeof load) == 0 &&
           std::memcmp(reinterpret_cast<const void*>(kGeneratorSite), generator, sizeof generator) == 0 &&
           std::memcmp(reinterpret_cast<const void*>(kSetTechnique), technique, sizeof technique) == 0;
}

void on_frame_end(void*) {
    if (!devil4_sdk::is_paused()) g_clock.fetch_add(1, std::memory_order_relaxed);
}

} // namespace
} // namespace effect_layers

using namespace effect_layers;

std::optional<std::string> EffectLayers::on_initialize() {
    if (const char* off = std::getenv("DMC4_EFFECT_LAYERS_OFF"); off && off[0] == '1') {
        spdlog::info("EffectLayers: off for this run (DMC4_EFFECT_LAYERS_OFF)");
        mod_enabled = false;
    }
    if (!sites_match()) {
        spdlog::error("EffectLayers: the effect list loader / generator setup / prim technique isn't the expected code; "
                      "not installed");
        mod_enabled = false;
        return Mod::on_initialize();
    }
    hook_technique = std::make_unique<FunctionHook>(kSetTechnique, (uintptr_t)&set_technique);
    if (!hook_technique->create()) {
        spdlog::error("EffectLayers: failed to hook sPrim::setPrimitiveTechnique; not installed");
        hook_technique.reset();
        mod_enabled = false;
        return Mod::on_initialize();
    }
    set_technique_original = hook_technique->get_original<std::remove_pointer_t<SetTechniqueFn>>();
    if (!install_hook_absolute(kLoadSite, hook_load, &detour_load, &jmp_ret_load, 8) ||
        !install_hook_absolute(kGeneratorSite, hook_generator, &detour_generator, &jmp_ret_generator, 7)) {
        spdlog::error("EffectLayers: failed to hook the effect list loader / generator setup; not installed");
        hook_load.reset();
        hook_generator.reset();
        mod_enabled = false;
        return Mod::on_initialize();
    }
    frame_hooks::install();
    frame_hooks::add(frame_hooks::FRAME_END, &on_frame_end, nullptr, "EffectLayers");
    ps_bind::add(&on_bind);
    return Mod::on_initialize();
}

void EffectLayers::on_frame(fmilliseconds& dt) {
    (void)dt;
    g_shown_layered = g_layered_draws.exchange(0, std::memory_order_relaxed);
    g_shown_stock = g_stock_draws.exchange(0, std::memory_order_relaxed);
    g_shown_hidden = g_hidden_draws.exchange(0, std::memory_order_relaxed);
    if (!hook_technique) return;
    if (!g_compiling) start_compile();
    refresh_render_side();
    g_compiled = g_failed = 0;
    for (const Template& t : g_templates) {
        const int state = t.state.load(std::memory_order_relaxed);
        if (state == READY) ++g_compiled;
        else if (state == FAILED) ++g_failed;
    }
}

void EffectLayers::on_gui_frame(int display) {
    if (display != DISPLAY_SYSTEM_A) return;
    if (!hook_technique) {
        ImGui::TextDisabled(_("Layered effects: not installed (see the log)"));
        return;
    }
    ImGui::TextUnformatted(_("Layered effects"));
    ImGui::SameLine();
    help_marker(_("Effects made with Albam can give a particle more than one texture: a mask that scrolls on its own, a "
                  "second colour layer, a noise that warps them, and a dissolve with a glowing edge. The game's own "
                  "effects don't use this and look the same either way. Always on."));
    if (!mod_enabled) {
        ImGui::TextDisabled(_("Off for this run (DMC4_EFFECT_LAYERS_OFF)"));
    } else {
        ImGui::TextDisabled(_("Effect files with layers: %d. Last frame: %u layered draws, %u drawn plain (%u of them hidden)"),
                            g_list_count.load(), g_shown_layered, g_shown_stock, g_shown_hidden);
        ImGui::TextDisabled(_("Shaders: %d compiled, %d failed%s"), g_compiled, g_failed, g_compiling ? ", compiling" : "");
        if (g_mapping_mismatch) ImGui::TextDisabled(_("Generator / record mismatches: %d (see the log)"), g_mapping_mismatch.load());
    }
}
