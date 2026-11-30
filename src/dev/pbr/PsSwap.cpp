#include "PsSwap.hpp"
#include <spdlog/spdlog.h>
#include <d3d9.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <thread>

namespace ps_swap {

namespace {

constexpr uintptr_t kShaderInstance = 0x00E55700;  // sShader::mpInstance
constexpr uintptr_t kTechniques     = 0x4838;      // sShader: mpTechnique[]
constexpr uintptr_t kStandardSlot   = 0x00E55678;  // tXfMaterialStandard's slot (sShader::InitTechniques 0x8FFA00)
constexpr uintptr_t kTechInfo       = 0x10;        // technique: its permutation info
enum InfoField { kComponents = 1, kPermutations = 2, kPsCount = 3, kComponentRecs = 5, kTable = 6, kPsRecords = 8 };
// skin, lighting, normal map, specular, lightmap, multitexture: a component record (12 bytes) holds its place value in
// bits 0-23 of +4 and its value count in the byte at +7 (XfMaterialStandard.bfx 0x1F8)
constexpr uint32_t kRadix[6] = { 7, 5, 4, 5, 8, 7 };
constexpr uint32_t kStride[6] = { 1, 7, 35, 140, 700, 5600 };

template <class T> inline T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

// d3dcompiler_47's D3DCompile, loaded at run time (no link dependency): ID3DBlob and D3D_SHADER_MACRO as it declares them
struct Blob : IUnknown {
    virtual void* STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
};
struct Macro { const char* name; const char* definition; };
using D3DCompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const Macro*, void*, const char*, const char*, UINT,
                                      UINT, Blob**, Blob**);
constexpr UINT kOptimize3 = 1u << 15;               // D3DCOMPILE_OPTIMIZATION_LEVEL3

D3DCompileFn compiler() {
    static D3DCompileFn fn = [] {
        HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
        return dll ? (D3DCompileFn)GetProcAddress(dll, "D3DCompile") : nullptr;
    }();
    return fn;
}

// The original's constant table (the 'CTAB' comment after the version token): HAS_<name> / REG_<name> per parameter
bool read_registers(const uint32_t* code, Defines& out) {
    if (!code || (code[0] & 0xFFFF0000u) != 0xFFFF0000u) return false;   // a pixel shader version token
    for (size_t i = 1; i < 0x4000;) {
        const uint32_t tok = code[i];
        if ((tok & 0xFFFF) != 0xFFFE) break;                             // past the comments
        const uint32_t n = (tok >> 16) & 0x7FFF;
        if (n >= 8 && code[i + 1] == 0x42415443u) {                      // 'CTAB'
            const auto* base = reinterpret_cast<const uint8_t*>(&code[i + 2]);
            const uint32_t size = (n - 1) * 4;
            const uint32_t count = *reinterpret_cast<const uint32_t*>(base + 12);
            const uint32_t info = *reinterpret_cast<const uint32_t*>(base + 16);
            if (info + 20ull * count > size) return false;
            for (uint32_t k = 0; k < count; ++k) {
                const uint8_t* c = base + info + 20 * k;
                const uint32_t name = *reinterpret_cast<const uint32_t*>(c);
                const uint16_t set = *reinterpret_cast<const uint16_t*>(c + 4);
                const uint16_t index = *reinterpret_cast<const uint16_t*>(c + 6);
                if (name >= size || set > 3) return false;
                std::string s;
                for (uint32_t p = name; p < size && base[p]; ++p) {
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

// The technique's permutation info, checked against the radices XfMaterialStandard.bfx has
const uint32_t* standard_info(uintptr_t& tech, std::string& waiting) {
    char why[160];
    const uintptr_t shader = *reinterpret_cast<uintptr_t*>(kShaderInstance);
    if (!shader) { waiting = "no sShader yet"; return nullptr; }
    const uint32_t slot = *reinterpret_cast<uint32_t*>(kStandardSlot);
    if (slot > 255) {
        snprintf(why, sizeof why, "technique slot %u (0xE55678) not set", slot);
        waiting = why;
        return nullptr;
    }
    tech = at<uintptr_t>(shader, kTechniques + 4 * slot);
    if (!tech) {
        snprintf(why, sizeof why, "tXfMaterialStandard (slot %u) not loaded", slot);
        waiting = why;
        return nullptr;
    }
    const auto* info = at<const uint32_t*>(tech, kTechInfo);
    if (!info || info[kComponents] != 6 || info[kPermutations] != 39200 || !info[kTable] || !info[kPsRecords] ||
        !info[kComponentRecs]) {
        snprintf(why, sizeof why, "slot %u: technique info %p: components %u, permutations %u (want 6, 39200)", slot,
                 (const void*)info, info ? info[kComponents] : 0, info ? info[kPermutations] : 0);
        waiting = why;
        return nullptr;
    }
    for (int i = 0; i < 6; ++i) {
        const uint32_t word = at<uint32_t>(info[kComponentRecs], 12 * i + 4);
        if ((word & 0xFFFFFF) != kStride[i] || (word >> 24) != kRadix[i]) {
            snprintf(why, sizeof why, "component %d: place value %u radix %u (want %u, %u)", i, word & 0xFFFFFF, word >> 24,
                     kStride[i], kRadix[i]);
            waiting = why;
            return nullptr;
        }
    }
    waiting.clear();
    return info;
}

IDirect3DPixelShader9*& handle_of(uintptr_t rec) { return at<IDirect3DPixelShader9*>(rec, 0); }
const void*&            code_of(uintptr_t rec) { return at<const void*>(rec, 4); }

} // namespace

void Set::install(Target& t) {
    if (!t.ours) return;
    IDirect3DPixelShader9*& h = handle_of(t.rec);
    const void*& c = code_of(t.rec);
    if (h == t.ours && c == t.code.data()) return;
    if (h != t.ours) t.orig_handle = h;         // the game's (0 until it first drew with it; it may have made one since)
    if (c != t.code.data()) t.orig_code = c;
    c = t.code.data();
    h = t.ours;
}

void Set::restore(Target& t) {
    IDirect3DPixelShader9*& h = handle_of(t.rec);
    if (h != t.ours || !t.ours) return;
    code_of(t.rec) = t.orig_code;
    h = t.orig_handle;                          // 0: the game creates it from its bytecode again
}

void Set::forget() {
    for (Target& t : m_targets)
        if (t.ours) t.ours->Release();
    m_targets.clear();
    m_bind_count = 0;
    m_tech = 0;
    ++m_generation;                             // a compile still running was for the old records
}

// The pixel shaders whose every key gives one variant
bool Set::locate() {
    uintptr_t tech = 0;
    const uint32_t* info = standard_info(tech, m_waiting);
    if (!info) return false;
    const uint32_t perms = info[kPermutations], ps_count = info[kPsCount];
    const auto* table = reinterpret_cast<const uint32_t*>(info[kTable]);
    constexpr int kUnseen = -2, kNo = -1;
    std::vector<int> variant(ps_count, kUnseen);
    std::vector<uint32_t> first(ps_count, 0);
    for (uint32_t key = 0; key < perms; ++key) {
        const uint32_t ps = table[key] & 0xFFFF;
        if (ps >= ps_count) continue;
        uint8_t sel[6];
        uint32_t k = key;
        for (int i = 0; i < 6; ++i) { sel[i] = (uint8_t)(k % kRadix[i]); k /= kRadix[i]; }
        const int v = m_cfg.classify(sel);
        if (variant[ps] == kUnseen) { variant[ps] = v < 0 ? kNo : v; first[ps] = key; }
        else if (variant[ps] != v) variant[ps] = kNo;
    }
    std::vector<Target> targets;
    int unread = 0;
    for (uint32_t ps = 0; ps < ps_count; ++ps) {
        if (variant[ps] < 0) continue;
        Target t;
        t.ps = (int)ps;
        uint32_t k = first[ps];
        for (int i = 0; i < 6; ++i) { t.sel[i] = (uint8_t)(k % kRadix[i]); k /= kRadix[i]; }
        t.rec = at<uintptr_t>(info[kPsRecords], 4 * ps);
        if (!t.rec || !read_registers(at<const uint32_t*>(t.rec, 4), t.regs)) { ++unread; continue; }
        t.orig_handle = handle_of(t.rec);
        t.orig_code = code_of(t.rec);
        targets.push_back(std::move(t));
    }
    m_targets = std::move(targets);
    m_tech = tech;
    spdlog::info("[{}] {} pixel shaders to replace ({} without a readable constant table left stock)", m_cfg.name,
                 m_targets.size(), unread);
    return true;
}

// Worker threads: compile every target's variant of the source
void Set::start_compile() {
    D3DCompileFn fn = compiler();
    if (!fn) {
        m_error = "d3dcompiler_47.dll not found";
        m_want_compile = false;
        return;
    }
    {
        std::ifstream f(m_cfg.source_path, std::ios::binary);
        std::stringstream ss;
        if (f) ss << f.rdbuf();
        m_source = ss.str();
        m_from_file = !m_source.empty();
        if (!m_from_file) m_source = m_cfg.embedded;
    }
    auto source = std::make_shared<std::string>(m_source);
    Defines common;
    m_cfg.setting_defines(common);
    auto jobs = std::make_shared<std::vector<Defines>>();
    for (const Target& t : m_targets) {
        Defines d = common;
        m_cfg.variant_defines(t.sel, d);
        d.insert(d.end(), t.regs.begin(), t.regs.end());
        jobs->push_back(std::move(d));
    }
    m_want_compile = false;
    m_compiling = true;
    const int generation = m_generation;
    const std::string cache_dir = m_cfg.cache_dir, cache_tag = m_cfg.cache_tag;
    std::thread([this, fn, source, jobs, generation, cache_dir, cache_tag] {
        // Each variant: from the cache when its source + defines were compiled before, else compiled on one of several
        // threads (D3DCompile calls are independent) and written to the cache.
        std::vector<Result> out(jobs->size());
        std::error_code ec;
        std::filesystem::create_directories(cache_dir, ec);
        std::atomic<size_t> next{ 0 };
        auto work = [&] {
            for (size_t i; (i = next++) < jobs->size();) {
                Result& r = out[i];
                r.index = i;
                uint64_t h = 1469598103934665603ull;            // FNV-1a 64 over the tag, the source and the defines
                auto mix = [&h](const std::string& s) {
                    for (unsigned char ch : s) { h ^= ch; h *= 1099511628211ull; }
                    h ^= 0xFF;
                    h *= 1099511628211ull;
                };
                mix(cache_tag);
                mix(*source);
                for (const auto& [name, value] : (*jobs)[i]) { mix(name); mix(value); }
                char file[260];
                snprintf(file, sizeof file, "%s\\%016llx.cso", cache_dir.c_str(), (unsigned long long)h);
                {
                    std::ifstream f(file, std::ios::binary);
                    if (f) {
                        r.code.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
                        if (r.code.size() >= 8 && r.code.size() % 4 == 0 && r.code[2] == 0xFF && r.code[3] == 0xFF) continue;
                        r.code.clear();         // damaged: compile again
                    }
                }
                std::vector<Macro> macros;
                for (const auto& [name, value] : (*jobs)[i]) macros.push_back({ name.c_str(), value.c_str() });
                macros.push_back({ nullptr, nullptr });
                Blob* code = nullptr;
                Blob* errors = nullptr;
                const HRESULT hr = fn(source->data(), source->size(), "material.hlsl", macros.data(), nullptr, "main",
                                      "ps_3_0", kOptimize3, 0, &code, &errors);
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
        };
        const unsigned threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
        std::vector<std::thread> pool;
        for (unsigned k = 1; k < threads && k < jobs->size(); ++k) pool.emplace_back(work);
        work();
        for (std::thread& th : pool) th.join();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_results = std::move(out);
        m_results_generation = generation;
        m_results_ready = true;
        m_compiling = false;
    }).detach();
}

// Render thread: create the compiled shaders and put them in place of the old ones
void Set::take_results(IDirect3DDevice9* device) {
    std::vector<Result> results;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_results_ready) return;
        results = std::move(m_results);
        m_results_ready = false;
        if (m_results_generation != m_generation) return;
    }
    m_failed = 0;
    m_error.clear();
    for (Result& r : results) {
        if (r.index >= m_targets.size()) continue;
        Target& t = m_targets[r.index];
        IDirect3DPixelShader9* shader = nullptr;
        if (!r.code.empty() &&
            FAILED(device->CreatePixelShader(reinterpret_cast<const DWORD*>(r.code.data()), &shader))) {
            r.error = "CreatePixelShader failed (" + std::to_string(r.code.size() / 4) +
                      " tokens; the device allows " + std::to_string(m_max_slots) + " ps_3_0 instruction slots)";
            shader = nullptr;
        }
        if (!shader) {
            ++m_failed;
            if (m_error.empty()) m_error = "pixel shader " + std::to_string(t.ps) + ": " + r.error;
            continue;                           // the previous version (or stock) stays
        }
        const bool installed = t.ours && handle_of(t.rec) == t.ours;
        IDirect3DPixelShader9* old = t.ours;
        if (installed) {
            code_of(t.rec) = r.code.data();
            handle_of(t.rec) = shader;
        }
        t.ours = shader;
        t.code = std::move(r.code);             // the buffer moves with it: the record's pointer stays valid
        if (old) old->Release();
    }
    if (m_failed) spdlog::warn("[{}] {} shaders failed: {}", m_cfg.name, m_failed, m_error);
    else spdlog::info("[{}] compiled {} shaders", m_cfg.name, results.size());
}

void Set::update(IDirect3DDevice9* device, bool on) {
    if (!on) {
        for (Target& t : m_targets) restore(t);
        m_bind_count = 0;
        return;
    }
    if (!device) return;
    if (m_tech) {                               // the technique reloaded: its records are new
        uintptr_t tech = 0;
        if (!standard_info(tech, m_waiting) || tech != m_tech) forget();
    }
    if (!m_tech) {
        if (m_compiling || !locate()) return;
        D3DCAPS9 caps{};
        if (SUCCEEDED(device->GetDeviceCaps(&caps))) m_max_slots = caps.MaxPixelShader30InstructionSlots;
        m_want_compile = true;
    }
    take_results(device);
    if (m_want_compile && !m_compiling && !m_targets.empty()) start_compile();
    int n = 0;
    for (Target& t : m_targets) {
        install(t);
        if (t.ours && n < kMaxOurs) m_bind_ours[n++] = t.ours;
    }
    m_bind_count = n;
}

bool Set::is_ours(IDirect3DPixelShader9* ps) const {
    if (!ps) return false;
    const int n = m_bind_count;
    for (int i = 0; i < n; ++i)
        if (m_bind_ours[i] == ps) return true;
    return false;
}

Status Set::status() const {
    Status s;
    s.found = m_tech != 0;
    s.waiting = m_waiting;
    s.targets = (int)m_targets.size();
    s.failed = m_failed;
    s.compiling = m_compiling;
    s.from_file = m_from_file;
    s.max_slots = m_max_slots;
    s.error = m_error;
    for (const Target& t : m_targets)
        if (t.ours && handle_of(t.rec) == t.ours) ++s.replaced;
    return s;
}

} // namespace ps_swap
