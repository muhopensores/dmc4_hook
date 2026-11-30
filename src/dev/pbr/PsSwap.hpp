#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

struct IDirect3DDevice9;
struct IDirect3DPixelShader9;

// ps_swap: a set of tXfMaterialStandard's pixel shaders replaced by one HLSL source, compiled once per replaced shader.
// The mechanism PbrMaterials found (Vibed\PBR\README.md "How a draw gets its pixel shader"), as a class, so a second
// replacement (the vanilla materials' PBR-lite, VanillaLite.cpp) doesn't copy it. PbrMaterials.cpp still has its own
// copy of this code: it moves here once this one has run in the game.
//
// A set picks its pixel shaders by a rule over the permutation keys that draw with each (`classify`), reads each
// original's constant table (HAS_<name> / REG_<name> defines: the engine uploads every parameter to the register the
// original lists), compiles on worker threads with d3dcompiler_47 (a .cso cache by source + defines), and puts its
// shaders into the technique's records, handle and bytecode. Off restores the game's.
namespace ps_swap {

using Defines = std::vector<std::pair<std::string, std::string>>;

struct Config {
    const char* name;           // for the log
    const char* source_path;    // the loose file, used instead of `embedded` while it exists
    const char* embedded;       // the built-in source
    const char* cache_dir;
    const char* cache_tag;      // part of the cache hash: bump when the compile changes
    // A permutation's selectors (skin, lighting, normal map, specular, lightmap, multitexture): the variant it needs, or
    // -1 if this set doesn't replace it. A pixel shader is replaced when every key drawing with it gives the same variant.
    int (*classify)(const uint8_t sel[6]);
    // the defines of a variant (LIGHTING ...) and the settings' (read on the render thread when a compile starts)
    void (*variant_defines)(const uint8_t sel[6], Defines& out);
    void (*setting_defines)(Defines& out);
};

struct Status {
    bool        found = false;      // the technique's records exist
    std::string waiting;            // while not found: which check failed
    int         targets = 0;        // pixel shaders the source is compiled for
    int         replaced = 0;       // running ours
    int         failed = 0;         // compile / create failures (the previous shader, or stock, kept)
    bool        compiling = false;
    bool        from_file = false;
    unsigned    max_slots = 0;      // the device's ps_3_0 instruction slots
    std::string error;              // the first failure
};

class Set {
public:
    explicit Set(const Config& config) : m_cfg(config) {}

    void request_compile() { m_want_compile = true; }       // any thread
    // Render thread, every frame: find the records, take finished compiles, keep ours in place. `on` false = the game's
    // shaders back (the compiled ones are kept for the next time).
    void update(IDirect3DDevice9* device, bool on);
    bool is_ours(IDirect3DPixelShader9* ps) const;          // sRender's thread
    Status status() const;                                  // render thread
    const std::string& source() const { return m_source; }  // the text last compiled (render thread)

private:
    struct Target {
        int       ps = -1;
        uintptr_t rec = 0;                      // the pixel shader record: +0 handle, +4 bytecode
        uint8_t   sel[6] = {};
        Defines   regs;
        IDirect3DPixelShader9* orig_handle = nullptr;
        const void*            orig_code = nullptr;
        IDirect3DPixelShader9* ours = nullptr;
        std::vector<uint8_t>   code;            // ours, alive while the record points at it
    };
    struct Result { size_t index; std::vector<uint8_t> code; std::string error; };

    bool locate();
    void forget();
    void start_compile();
    void take_results(IDirect3DDevice9* device);
    static void install(Target& t);
    static void restore(Target& t);

    Config              m_cfg;
    // render thread
    uintptr_t           m_tech = 0;
    std::vector<Target> m_targets;
    std::string         m_source;
    std::string         m_waiting = "not looked yet";
    std::string         m_error;
    bool                m_from_file = false;
    unsigned            m_max_slots = 0;
    int                 m_failed = 0;
    int                 m_generation = 0;       // bumped when the records go away
    // worker <-> render thread
    std::mutex          m_mutex;
    std::vector<Result> m_results;
    bool                m_results_ready = false;
    int                 m_results_generation = 0;
    std::atomic<bool>   m_compiling{ false };
    std::atomic<bool>   m_want_compile{ true };
    // read by is_ours() on sRender's thread (refreshed every frame; a stale frame is harmless)
    static constexpr int kMaxOurs = 96;
    IDirect3DPixelShader9* volatile m_bind_ours[kMaxOurs] = {};
    volatile int        m_bind_count = 0;
};

} // namespace ps_swap
