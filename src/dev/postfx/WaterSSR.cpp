#include "WaterSSR.hpp"
#include "PostFX.hpp"
#include "../../ModFramework.hpp"
#include "../ps_bind.hpp"
#include "../shader_file.hpp"
#include "sdk/Devil4.hpp"
#include <spdlog/spdlog.h>
#include <d3d9.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

namespace water_ssr {
namespace {

constexpr uintptr_t kShaderInstance = 0x00E55700;  // sShader::mpInstance
constexpr uintptr_t kTechniqueNum   = 0x603C;
constexpr uintptr_t kTechniques     = 0x4838;      // mpTechnique[]
constexpr uintptr_t kTechInfo       = 0x10;
constexpr uintptr_t kTechniqueDesc  = 0x3038;      // 12 bytes each: +4 name
enum InfoField { kPsCount = 3, kPsRecords = 8 };
constexpr char kSourcePath[] = "nativePC\\shader\\postfx\\water.hlsl";
constexpr char kCacheDir[] = "nativePC\\shader\\postfx\\cache_water";
constexpr char kCacheTag[] = "water1 ps_3_0 O3";

// The game's water surface pixel shaders, by the FNV-1a 32 hash of their bytecode (header to end token) and size:
// XfWater.bfx ps 0 (0x11E4) and ps 1 (0x1CBC), XfFlowingWater.bfx (0xA74), XfInteractiveWater.bfx's surface (0x1A58; no
// reflections of ours, a fix for stretched units: always on). WATER_KIND = the index.
struct Known { uint32_t hash; uint32_t size; const char* name; };
constexpr Known kKnown[] = { { 0xB21C2CECu, 2776, "XfWater plain" }, { 0xF2887B86u, 5164, "XfWater sea" },
                             { 0x06CD1D07u, 2496, "XfFlowingWater" }, { 0x8EEE2A27u, 2204, "XfInteractiveWater" } };
constexpr int  kInteractive = 3;
constexpr char kInteractiveTech[] = "tXfInteractiveWaterGeometory";    // (the game's spelling)
constexpr UINT kTimeRegister = 168;                 // water.inc gMirrorTime

const char kEmbedded[] =
#include "water.inc"
    ;

template <class T> inline T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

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

using Defines = std::vector<std::pair<std::string, std::string>>;

// The original's constant table: HAS_<name> / REG_<name> per parameter (the reader PbrMaterials / ToneMap use)
bool read_registers(const uint32_t* code, Defines& out) {
    if (!code || (code[0] & 0xFFFF0000u) != 0xFFFF0000u) return false;
    for (size_t i = 1; i < 0x4000;) {
        const uint32_t tok = code[i];
        if ((tok & 0xFFFF) != 0xFFFE) break;
        const uint32_t n = (tok >> 16) & 0x7FFF;
        if (n >= 8 && code[i + 1] == 0x42415443u) {                      // 'CTAB'
            const auto* base = reinterpret_cast<const uint8_t*>(&code[i + 2]);
            const uint32_t count = *reinterpret_cast<const uint32_t*>(base + 12);
            const uint32_t info = *reinterpret_cast<const uint32_t*>(base + 16);
            for (uint32_t k = 0; k < count && k < 64; ++k) {
                const uint8_t* c = base + info + 20 * k;
                const uint32_t name = *reinterpret_cast<const uint32_t*>(c);
                const uint16_t set = *reinterpret_cast<const uint16_t*>(c + 4);
                const uint16_t index = *reinterpret_cast<const uint16_t*>(c + 6);
                if (set > 3) return false;
                std::string s;
                for (uint32_t p = name; base[p] && s.size() < 64; ++p) {
                    const char ch = (char)base[p];
                    if (!(isalnum((unsigned char)ch) || ch == '_')) return false;
                    s += ch;
                }
                if (s.empty()) return false;
                out.emplace_back("HAS_" + s, "1");
                out.emplace_back("REG_" + s, std::string(1, "bics"[set]) + std::to_string(index));
            }
            return true;
        }
        i += 1 + n;
    }
    return false;
}

// The bytecode's size (header to end token) and FNV-1a 32 hash, 0 / 0 when it isn't a ps_3_0 shader. Guarded: read
// straight from the game's records.
void hash_code(const uint32_t* code, uint32_t& size, uint32_t& hash) {
    size = hash = 0;
    __try {
        if (!code || code[0] != 0xFFFF0300u) return;
        size_t i = 1;
        for (; i < 0x10000; ) {
            const uint32_t tok = code[i];
            if (tok == 0x0000FFFFu) break;
            if ((tok & 0xFFFF) == 0xFFFE) { i += 1 + ((tok >> 16) & 0x7FFF); continue; }
            i += 1 + ((tok >> 24) & 0xF);
        }
        if (i >= 0x10000) return;
        const uint32_t bytes = (uint32_t)(i + 1) * 4;
        const auto* p = reinterpret_cast<const uint8_t*>(code);
        uint32_t h = 2166136261u;
        for (uint32_t k = 0; k < bytes; ++k) { h ^= p[k]; h *= 16777619u; }
        size = bytes;
        hash = h;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        size = hash = 0;
    }
}

struct Target {
    int       kind = -1;
    uintptr_t rec = 0;                      // +0 handle, +4 bytecode
    Defines   regs;
    IDirect3DPixelShader9* orig_handle = nullptr;
    const void*            orig_code = nullptr;
    IDirect3DPixelShader9* ours = nullptr;
    std::vector<uint8_t>   code;
};
struct Result { size_t index; std::vector<uint8_t> code; std::string error; };

std::vector<std::pair<int, uintptr_t>> g_techs;     // (slot, technique) the targets came from
std::vector<Target> g_targets;
bool                g_from_file = false;
int                 g_failed = 0;
std::string         g_error;
std::string         g_waiting = "not looked yet";
int                 g_retry = 0;                    // frames to the next search while none are found

constexpr int                   kMaxOurs = 16;
IDirect3DPixelShader9* volatile g_bind_ours[kMaxOurs] = {};
volatile bool                   g_bind_interactive[kMaxOurs] = {};
volatile int                    g_bind_count = 0;
uintptr_t                       g_interactive_tech = 0;     // the technique last searched for its shader
int                             g_interactive_wait = 0;
uint32_t                        g_ticks = 0;                // game frames, stopped on pause

std::mutex          g_mutex;
std::vector<Result> g_results;
bool                g_results_ready = false;
int                 g_results_generation = 0;
int                 g_generation = 0;
std::atomic<bool>   g_compiling{ false };
std::atomic<bool>   g_want_compile{ true };

IDirect3DPixelShader9*& handle_of(const Target& t) { return at<IDirect3DPixelShader9*>(t.rec, 0); }
const void*&            code_of(const Target& t) { return at<const void*>(t.rec, 4); }

void install(Target& t) {
    if (!t.ours) return;
    IDirect3DPixelShader9*& h = handle_of(t);
    const void*& c = code_of(t);
    if (h == t.ours && c == t.code.data()) return;
    if (h != t.ours) t.orig_handle = h;
    if (c != t.code.data()) t.orig_code = c;
    c = t.code.data();
    h = t.ours;
}

void restore(Target& t) {
    IDirect3DPixelShader9*& h = handle_of(t);
    if (h != t.ours || !t.ours) return;
    code_of(t) = t.orig_code;
    h = t.orig_handle;                          // 0: the game creates it from its bytecode again
}

void forget() {
    for (Target& t : g_targets) {
        restore(t);
        if (t.ours) t.ours->Release();
    }
    g_targets.clear();
    g_techs.clear();
    ++g_generation;
}

uintptr_t shader_instance() { return *reinterpret_cast<uintptr_t*>(kShaderInstance); }

bool techs_current() {
    const uintptr_t shader = shader_instance();
    if (!shader) return false;
    for (const auto& [slot, tech] : g_techs)
        if (at<uintptr_t>(shader, kTechniques + 4 * slot) != tech) return false;
    return true;
}

// uInteractiveWater's constructor loads its shader, so it comes with a room, after the others were found: its technique
// (0: not loaded), by name
uintptr_t interactive_tech() {
    const uintptr_t shader = shader_instance();
    if (!shader) return 0;
    const uint32_t num = std::min(at<uint32_t>(shader, kTechniqueNum), 512u);
    for (uint32_t i = 0; i < num; ++i) {
        const char* name = at<const char*>(shader, kTechniqueDesc + 12 * i + 4);
        if (name && std::strcmp(name, kInteractiveTech) == 0) return at<uintptr_t>(shader, kTechniques + 4 * i);
    }
    return 0;
}

// Every technique's pixel shader records, matched against the known water shaders' bytecode
bool locate() {
    const uintptr_t shader = shader_instance();
    if (!shader) { g_waiting = "no sShader yet"; return false; }
    const uint32_t num = at<uint32_t>(shader, kTechniqueNum);
    if (num == 0 || num > 512) { g_waiting = "no techniques yet"; return false; }
    std::vector<Target> targets;
    std::vector<std::pair<int, uintptr_t>> techs;
    for (uint32_t i = 0; i < num; ++i) {
        const uintptr_t tech = at<uintptr_t>(shader, kTechniques + 4 * i);
        if (!tech) continue;
        const auto* info = at<const uint32_t*>(tech, kTechInfo);
        if (!info || !info[kPsRecords] || info[kPsCount] == 0 || info[kPsCount] > 8192) continue;
        bool any = false;
        for (uint32_t ps = 0; ps < info[kPsCount]; ++ps) {
            const uintptr_t rec = at<uintptr_t>(info[kPsRecords], 4 * ps);
            if (!rec) continue;
            const auto* code = at<const uint32_t*>(rec, 4);
            uint32_t size = 0, hash = 0;
            hash_code(code, size, hash);
            int kind = -1;
            for (int k = 0; k < (int)std::size(kKnown); ++k)
                if (kKnown[k].hash == hash && kKnown[k].size == size) kind = k;
            if (kind < 0) continue;
            Target t;
            if (!read_registers(code, t.regs)) continue;
            t.kind = kind;
            t.regs.emplace_back("WATER_KIND", std::to_string(kind));
            t.rec = rec;
            t.orig_handle = handle_of(t);
            t.orig_code = code_of(t);
            targets.push_back(std::move(t));
            any = true;
        }
        if (any) techs.emplace_back((int)i, tech);
    }
    if (targets.empty()) { g_waiting = "the game's water shaders aren't loaded"; return false; }
    g_targets = std::move(targets);
    g_techs = std::move(techs);
    g_waiting.clear();
    spdlog::info("[PostFX] water reflections: {} water pixel shaders to replace", g_targets.size());
    return true;
}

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

// Worker threads: every target compiled (from the cache when its source + defines were compiled before)
void start_compile() {
    D3DCompileFn fn = compiler();
    if (!fn) {
        g_error = "d3dcompiler_47.dll not found";
        g_want_compile = false;
        return;
    }
    auto source = std::make_shared<std::string>(read_source(g_from_file));
    auto jobs = std::make_shared<std::vector<Defines>>();
    for (const Target& t : g_targets) jobs->push_back(t.regs);
    g_want_compile = false;
    g_compiling = true;
    const int generation = g_generation;
    std::thread([fn, source, jobs, generation] {
        std::vector<Result> out(jobs->size());
        std::error_code ec;
        std::filesystem::create_directories(kCacheDir, ec);
        for (size_t i = 0; i < jobs->size(); ++i) {
            Result& r = out[i];
            r.index = i;
            uint64_t h = 1469598103934665603ull;     // FNV-1a 64 over the tag, the source and the defines
            auto mix = [&h](const std::string& s) {
                for (unsigned char ch : s) { h ^= ch; h *= 1099511628211ull; }
                h ^= 0xFF;
                h *= 1099511628211ull;
            };
            mix(kCacheTag);
            mix(*source);
            for (const auto& [name, value] : (*jobs)[i]) { mix(name); mix(value); }
            char file[160];
            snprintf(file, sizeof file, "%s\\%016llx.cso", kCacheDir, (unsigned long long)h);
            {
                std::ifstream f(file, std::ios::binary);
                if (f) {
                    r.code.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
                    if (r.code.size() >= 8 && r.code.size() % 4 == 0 && r.code[2] == 0xFF && r.code[3] == 0xFF) continue;
                    r.code.clear();
                }
            }
            std::vector<Macro> macros;
            for (const auto& [name, value] : (*jobs)[i]) macros.push_back({ name.c_str(), value.c_str() });
            macros.push_back({ nullptr, nullptr });
            Blob* code = nullptr;
            Blob* errors = nullptr;
            const HRESULT hr = fn(source->data(), source->size(), "water.hlsl", macros.data(), nullptr, "main", "ps_3_0",
                                  kOptimize3, 0, &code, &errors);
            if (SUCCEEDED(hr) && code) {
                const auto* p = static_cast<const uint8_t*>(code->GetBufferPointer());
                r.code.assign(p, p + code->GetBufferSize());
            }
            if (errors) {
                if (FAILED(hr)) r.error.assign(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
                errors->Release();
            }
            if (code) code->Release();
            if (r.code.empty() && r.error.empty()) r.error = "compile failed";
            if (!r.code.empty()) {
                std::ofstream f(file, std::ios::binary | std::ios::trunc);
                f.write(reinterpret_cast<const char*>(r.code.data()), (std::streamsize)r.code.size());
            }
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_results = std::move(out);
        g_results_generation = generation;
        g_results_ready = true;
        g_compiling = false;
    }).detach();
}

void take_results(IDirect3DDevice9* device) {
    std::vector<Result> results;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_results_ready) return;
        results = std::move(g_results);
        g_results_ready = false;
        if (g_results_generation != g_generation) return;
    }
    g_failed = 0;
    g_error.clear();
    for (Result& r : results) {
        if (r.index >= g_targets.size()) continue;
        Target& t = g_targets[r.index];
        IDirect3DPixelShader9* shader = nullptr;
        if (!r.code.empty() && FAILED(device->CreatePixelShader(reinterpret_cast<const DWORD*>(r.code.data()), &shader))) {
            r.error = "CreatePixelShader failed";
            shader = nullptr;
        }
        if (!shader) {
            ++g_failed;
            if (g_error.empty()) g_error = std::string(kKnown[t.kind].name) + ": " + r.error;
            continue;
        }
        const bool installed = handle_of(t) == t.ours && t.ours;
        IDirect3DPixelShader9* old = t.ours;
        if (installed) {
            code_of(t) = r.code.data();
            handle_of(t) = shader;
        }
        t.ours = shader;
        t.code = std::move(r.code);
        if (old) old->Release();
    }
    if (g_failed) spdlog::warn("[PostFX] water reflections: {} shaders failed: {}", g_failed, g_error);
    else spdlog::info("[PostFX] water reflections: compiled {} shaders", results.size());
}

// sRender's thread, on every pixel shader change: ours get what the trace reads (or the trace off outside its window)
void __stdcall on_bind(IDirect3DDevice9* device, IDirect3DPixelShader9* ps) {
    const int n = g_bind_count;
    for (int i = 0; i < n; ++i)
        if (g_bind_ours[i] == ps) {
            if (g_bind_interactive[i]) {
                const float time[4] = { static_cast<float>(g_ticks % 216000u) / 60.0f, 0.0f, 0.0f, 0.0f };   // (an hour)
                device->SetPixelShaderConstantF(kTimeRegister, time, 1);
            } else {
                post_fx::ssr::on_bind(device);
            }
            return;
        }
}

const bool g_source_listed = shader_file::add({ "Water reflections", kSourcePath, kEmbedded, [] { g_want_compile = true; }, 5 });

} // namespace

void init() { ps_bind::add(&on_bind); }

void update(bool reflections, bool game_renderer) {
    if (!devil4_sdk::is_paused()) ++g_ticks;
    if (!g_targets.empty() && !techs_current()) forget();
    if (!g_compiling && g_interactive_wait-- <= 0) {
        g_interactive_wait = 30;
        const uintptr_t tech = interactive_tech();
        if (tech && tech != g_interactive_tech) {   // new: search again (once per technique)
            forget();
            g_retry = 0;
        }
        g_interactive_tech = tech;
    }
    if (!game_renderer) {
        for (Target& t : g_targets) restore(t);
        g_bind_count = 0;
        return;
    }
    IDirect3DDevice9* device = g_framework->get_d3d9_device();
    if (!device) return;
    if (g_targets.empty()) {
        if (g_compiling || g_retry-- > 0) return;
        g_retry = 120;                          // the water shaders may load with a room: look again every 2 s
        if (!locate()) return;
        g_want_compile = true;
    }
    take_results(device);
    if (g_want_compile && !g_compiling && !g_targets.empty()) start_compile();
    int n = 0;
    for (Target& t : g_targets) {
        const bool interactive = t.kind == kInteractive;
        if (!reflections && !interactive) { restore(t); continue; }
        install(t);
        if (t.ours && n < kMaxOurs) {
            g_bind_interactive[n] = interactive;
            g_bind_ours[n++] = t.ours;
        }
    }
    g_bind_count = n;
}

Status status() {
    Status s;
    s.found = !g_targets.empty();
    s.waiting = g_waiting;
    s.targets = (int)g_targets.size();
    s.failed = g_failed;
    s.compiling = g_compiling;
    s.from_file = g_from_file;
    s.error = g_error;
    for (const Target& t : g_targets)
        if (t.ours && handle_of(t) == t.ours) ++s.replaced;
    return s;
}

} // namespace water_ssr
