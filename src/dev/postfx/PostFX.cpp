#include "PostFX.hpp"
#include "sdk/TestSwitch.hpp"
#include "../../sdk/Selection.hpp"
#include "Cel.hpp"
#include "Tags.hpp"
#include "TexFilter.hpp"
#include "Remix.hpp"
#include "WaterSSR.hpp"
#include "../shadows/Shadows.hpp"
#include "../../ModFramework.hpp"
#include "../shader_file.hpp"
#include "../../sdk/Cam.hpp"
#include "../../sdk/Players.hpp"
#include <spdlog/spdlog.h>
#include <d3d9.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <chrono>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace post_fx {

Settings settings;

namespace {

constexpr uintptr_t kRenderInstance = 0x00E552D8;  // sRender::mpInstance
constexpr uintptr_t kCameraInstance = 0x00E552D4;  // sCamera::mpInstance
constexpr uintptr_t kDevice         = 0x34;        // sRender: IDirect3DDevice9*
constexpr uintptr_t kDepthTexture   = 0x1700C;     // sRender: the frame's depth texture (a cTrans texture)
constexpr uintptr_t kTexD3D         = 0x10;        // cTrans texture: IDirect3DTexture9*
constexpr uint32_t  kMainScene      = 0x1F;        // tag key bits 24-28 of the main scene (sub-scenes count down from 31)
constexpr uint32_t  kPassOverlap    = 5;
constexpr uint32_t  kPassTransparent = 6;          // tag key bits 20-23: BEGIN 0, ZPASS 1, SOLID 2 ... OVERLAP 5, TRANSPARENT 6
constexpr char kSourcePath[] = "nativePC\\shader\\postfx\\postfx.hlsl";

const char kEmbedded[] =
#include "postfx.inc"
    ;

template <class T> inline T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

// d3dcompiler_47's D3DCompile, loaded at run time (as PbrMaterials / ToneMap)
struct Blob : IUnknown {
    virtual void* STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
};
using D3DCompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT,
                                      UINT, Blob**, Blob**);
constexpr UINT kOptimize3 = 1u << 15;

D3DCompileFn compiler() {
    static D3DCompileFn fn = [] {
        HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
        return dll ? (D3DCompileFn)GetProcAddress(dll, "D3DCompile") : nullptr;
    }();
    return fn;
}

// ---- compile (worker thread) -> shaders (render thread) ----

std::mutex             g_mutex;
std::vector<uint8_t>   g_code_ao, g_code_blur, g_code_outline, g_code_contact, g_code_fxaa, g_code_highlight;   // guarded by g_mutex
std::vector<uint8_t>   g_code_temporal, g_code_apply;   // guarded by g_mutex
std::vector<uint8_t>   g_code_echo_update, g_code_echo_apply;   // guarded by g_mutex
std::vector<uint8_t>   g_code_gi, g_code_gi_temporal, g_code_gi_apply;   // guarded by g_mutex
std::vector<uint8_t>   g_code_linz, g_code_hiz;                           // the depth pyramid's passes (g_mutex)
std::string            g_error;                  // guarded by g_mutex
int                    g_code_generation = 0;    // guarded by g_mutex: bumped by each finished compile
bool                   g_from_file = false;      // guarded by g_mutex
std::atomic<bool>      g_want_compile{ true };
std::atomic<bool>      g_compiling{ false };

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

bool compile_one(D3DCompileFn fn, const std::string& src, const char* entry, std::vector<uint8_t>& out, std::string& error) {
    Blob* code = nullptr;
    Blob* errors = nullptr;
    const HRESULT hr = fn(src.data(), src.size(), "postfx.hlsl", nullptr, nullptr, entry, "ps_3_0", kOptimize3, 0, &code, &errors);
    if (errors) {
        if (FAILED(hr)) error = std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
        errors->Release();
    }
    if (FAILED(hr) || !code) {
        if (error.empty()) error = std::string("D3DCompile failed for ") + entry;
        return false;
    }
    const auto* p = static_cast<const uint8_t*>(code->GetBufferPointer());
    out.assign(p, p + code->GetBufferSize());
    code->Release();
    return true;
}

void start_compile() {
    D3DCompileFn fn = compiler();
    g_want_compile = false;
    if (!fn) {
        std::lock_guard lock(g_mutex);
        g_error = "d3dcompiler_47.dll not found";
        return;
    }
    g_compiling = true;
    std::thread([fn] {
        bool from_file = false;
        const std::string src = read_source(from_file);
        std::vector<uint8_t> ao, blur, outline, contact, fxaa, highlight, temporal, apply, echo_update, echo_apply;
        std::vector<uint8_t> gi, gi_temporal, gi_apply, linz, hiz;
        std::string error;
        // GTAO; the test switch DMC4_AO_OLD=1 compiles the 16-sample disc AO it replaced (2026-12-03), for A / B shots
        const char* ao_entry = test_switch("DMC4_AO_OLD") ? "ps_ao" : "ps_gtao";
        const bool ok = compile_one(fn, src, ao_entry, ao, error) && compile_one(fn, src, "ps_blur", blur, error) &&
                        compile_one(fn, src, "ps_outline", outline, error) && compile_one(fn, src, "ps_contact", contact, error) &&
                        compile_one(fn, src, "ps_fxaa", fxaa, error) && compile_one(fn, src, "ps_highlight", highlight, error) &&
                        compile_one(fn, src, "ps_temporal", temporal, error) && compile_one(fn, src, "ps_apply", apply, error) &&
                        compile_one(fn, src, "ps_echo_update", echo_update, error) &&
                        compile_one(fn, src, "ps_echo_apply", echo_apply, error) && compile_one(fn, src, test_switch("DMC4_GI_OLD") ? "ps_gi" : "ps_ssgi", gi, error) &&
                        compile_one(fn, src, "ps_gi_temporal", gi_temporal, error) &&
                        compile_one(fn, src, "ps_gi_apply", gi_apply, error) && compile_one(fn, src, "ps_linz", linz, error) &&
                        compile_one(fn, src, "ps_hiz", hiz, error);
        {
            std::lock_guard lock(g_mutex);
            g_from_file = from_file;
            g_error = ok ? std::string() : error;
            if (ok) {
                g_code_ao = std::move(ao);
                g_code_blur = std::move(blur);
                g_code_outline = std::move(outline);
                g_code_contact = std::move(contact);
                g_code_fxaa = std::move(fxaa);
                g_code_highlight = std::move(highlight);
                g_code_temporal = std::move(temporal);
                g_code_apply = std::move(apply);
                g_code_echo_update = std::move(echo_update);
                g_code_echo_apply = std::move(echo_apply);
                g_code_gi = std::move(gi);
                g_code_gi_temporal = std::move(gi_temporal);
                g_code_gi_apply = std::move(gi_apply);
                g_code_linz = std::move(linz);
                g_code_hiz = std::move(hiz);
                ++g_code_generation;
            }
        }
        if (!ok) spdlog::error("PostFX: shaders: {}", error);
        g_compiling = false;
    }).detach();
}

// ---- render thread state ----

IDirect3DPixelShader9* g_ps_ao = nullptr;
IDirect3DPixelShader9* g_ps_blur = nullptr;
IDirect3DPixelShader9* g_ps_outline = nullptr;
IDirect3DPixelShader9* g_ps_contact = nullptr;
IDirect3DPixelShader9* g_ps_fxaa = nullptr;
IDirect3DPixelShader9* g_ps_highlight = nullptr;
IDirect3DPixelShader9* g_ps_temporal = nullptr;
IDirect3DPixelShader9* g_ps_apply = nullptr;
IDirect3DPixelShader9* g_ps_echo_update = nullptr;
IDirect3DPixelShader9* g_ps_echo_apply = nullptr;
IDirect3DPixelShader9* g_ps_gi = nullptr;
IDirect3DPixelShader9* g_ps_gi_temporal = nullptr;
IDirect3DPixelShader9* g_ps_gi_apply = nullptr;
IDirect3DPixelShader9* g_ps_linz = nullptr;
IDirect3DPixelShader9* g_ps_hiz = nullptr;
// the depth pyramid (R32F linear distance, nearest per 2 x 2, all levels) the reflections trace; each level above 0 is drawn
// into a scratch target of its size and copied in (a texture can't be read and drawn into at once)
IDirect3DTexture9*     g_pyr = nullptr;
std::vector<IDirect3DTexture9*> g_pyr_scratch;   // [level], 0 unused
IDirect3DStateBlock9*  g_pyr_state = nullptr;
UINT                   g_pyr_w = 0, g_pyr_h = 0;
int                    g_pyr_levels = 0;
bool                   g_pyr_valid = false;      // built this frame (the main scene's first solid tag)
int                    g_ssr_old = -1;           // test switch DMC4_SSR_OLD: the 20-step march on the packed depth
// the streak: two echo targets in turn (r strength, g distance, b hue), last frame's view-projection
IDirect3DTexture9*     g_echo[2] = {};          // D3DPOOL_DEFAULT A16B16G16R16F
IDirect3DTexture9*     g_echo_joints = nullptr; // the players' joints, 24 x 4 A32B32G32R32F, dynamic (the shaders' s4)
UINT                   g_echo_w = 0, g_echo_h = 0;
struct StreakSettings {
    bool on = false;
    float opacity = 0.5f, length = 8.0f, rgb[3] = { 0.35f, 0.6f, 1.0f };
    bool cycle = false;
    float hue = 0.0f;
};
StreakSettings         g_streak;                // from AfterImage, every frame (read by the render thread)
std::mutex             g_streak_mutex;
uint8_t                g_streak_ids[4][streak::kMaxIds] = {};   // guarded: each player's models' IDs while his trail is open
float                  g_streak_pos[4][2][3] = {};              // guarded: each player's position now and the tick before
float                  g_streak_joints[4][streak::kMaxJoints][4] = {};   // guarded: joints (xyz, w 1 = used)
int                    g_echo_cur = 0;
int                    g_echo_idle = 1000;      // frames since a player last emitted
// where the echoes can be: each frame's new echoes' box (uv), carried with the trail and dropped once faded out; and the
// pixels each target's last update covered (a target is zero outside them)
struct EchoBox { float x0, y0, x1, y1; int age; };
std::vector<EchoBox>   g_echo_boxes;
RECT                   g_echo_written[2] = {};
bool                   g_echo_valid = false;
float                  g_echo_prev_vp[16] = {};
uint32_t               g_echo_frame = 0;
// temporal AO: the blurred AO, two results (r AO, g distance) used in turn, last frame's view-projection
IDirect3DTexture9*     g_ao_blur = nullptr;     // D3DPOOL_DEFAULT: released on reset
IDirect3DTexture9*     g_ao_hist[2] = {};       // D3DPOOL_DEFAULT G16R16F
int                    g_hist_cur = 0;
bool                   g_hist_valid = false;    // g_ao_hist[g_hist_cur ^ 1] holds last frame's
float                  g_prev_vp[16] = {};
uint32_t               g_ao_frame = 0;
IDirect3DTexture9*     g_scene_copy = nullptr;  // D3DPOOL_DEFAULT: released on reset
UINT                   g_copy_w = 0, g_copy_h = 0;
D3DFORMAT              g_copy_fmt = D3DFMT_UNKNOWN;
float                  g_sun[3] = { 0.0f, -1.0f, 0.0f };   // the way the sun's light travels (game axes), from on_frame
int                    g_ps_generation = 0;
IDirect3DTexture9*     g_ao_target = nullptr;   // D3DPOOL_DEFAULT: released on reset
UINT                   g_ao_w = 0, g_ao_h = 0;
IDirect3DStateBlock9*  g_state = nullptr;       // released on reset
// last frame's picture before the tone map (effects included): what the PBR materials' reflections and GI see. Captured
// at the main scene's first FILTER tag; the view-projection is this frame's main-scene one (read at its first SOLID tag).
IDirect3DTexture9*     g_prev_scene = nullptr;  // D3DPOOL_DEFAULT, mips made by the device when it can
UINT                   g_prev_w = 0, g_prev_h = 0;
D3DFORMAT              g_prev_fmt = D3DFMT_UNKNOWN;
int                    g_prev_levels = 1;
bool                   g_prev_valid = false;
float                  g_prev_scene_vp[16] = {};   // the view-projection it was drawn with
float                  g_solid_vp[16] = {};        // this frame's main-scene view-projection
bool                   g_solid_vp_ok = false;
bool                   g_solid_seen = false;       // this dispatch reached the main scene's solid passes
bool                   g_ssr_window = false;       // main scene, SOLID .. TRANSPARENT_NZ: the PBR materials may trace
bool                   g_captured = false;         // this dispatch's picture was copied
bool                   g_vp_fresh = false;         // g_solid_vp is this frame's
bool                   g_vp_final = false;         // ... read where the opaque passes end
float                  g_proj3[3] = {};            // P22, P32, P23 (the PBR shader's depth decode)
// GI: this frame's gathered light, two steadied results in turn (rgb, distance in cm), last frame's view-projection
IDirect3DTexture9*     g_gi_target = nullptr;   // D3DPOOL_DEFAULT A16B16G16R16F
IDirect3DTexture9*     g_gi_hist[2] = {};
UINT                   g_gi_w = 0, g_gi_h = 0;
int                    g_gi_cur = 0;
bool                   g_gi_valid = false;
float                  g_gi_prev_vp[16] = {};
uint32_t               g_gi_frame = 0;

// the object picker's depth sample (sample_world)
struct PickRequest {
    int x = 0, y = 0;
    std::promise<DepthSample> done;
    std::shared_future<DepthSample> future;
};
std::mutex                   g_pick_mutex;
std::shared_ptr<PickRequest> g_pick;              // guarded by g_pick_mutex
std::atomic<bool>            g_pick_pending{ false };
IDirect3DTexture9*           g_pick_rt = nullptr;  // 1 x 1, D3DPOOL_DEFAULT: released on reset
IDirect3DSurface9*           g_pick_sys = nullptr; // 1 x 1 system memory copy
bool                   g_done = false;          // AO drawn in this dispatch
bool                   g_prof_main = false, g_prof_post = false, g_prof_filter = false;   // the GPU profiler's phase marks

// Diagnostics, found in memory by their magic (the debug server's read; tests without the panel)
struct Diag {
    uint32_t magic = 0x44584650;   // 'PFXD'
    uint32_t tags = 0;             // tags seen
    uint32_t dispatches = 0;       // tag loops started (index 0)
    uint32_t main_tags = 0;        // tags of the main scene (sub-scene 0x1F)
    uint32_t triggers = 0;         // draw_ao calls
    uint32_t stage = 0;            // where the last draw_ao stopped (0 = drew)
    uint32_t last_key = 0;         // the key that triggered
    uint32_t max_pass_main = 0;    // the highest pass seen in the main scene
    float    proj[5] = {};         // P00 P11 P22 P32 P23 used
    uint32_t capture = 0;          // set 1: the next dispatch's key changes go into seq (then 2)
    uint32_t count = 0;            // that dispatch's tag count
    uint32_t nseq = 0;
    uint32_t seq[64] = {};         // (index << 12) | key >> 20 at each change of view / sub-scene / pass
};
Diag g_diag;
std::atomic<int>       g_frames{ 0 };
std::atomic<int>       g_last_w{ 0 }, g_last_h{ 0 };

template <class T> void release(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

// ---- GPU profiler (test switch DMC4_GPU_PROFILE) ----
// Timestamp queries at the dispatch's phases and around each PostFX pass; a mark closes the section named after it. Read
// kRing frames later without waiting (a frame not ready by then is dropped); the averages go to the log every 2 s.
namespace prof {
constexpr int kMarks = 24, kRing = 4;
struct Frame {
    IDirect3DQuery9* disjoint = nullptr;
    IDirect3DQuery9* freq = nullptr;
    IDirect3DQuery9* ts[kMarks] = {};
    const char*      name[kMarks] = {};
    int              n = 0;
    bool             open = false, pending = false;
};
Frame g_ring[kRing];
int   g_cur = -1;
int   g_state = 0;      // 0 not looked yet, 1 on, -1 off (no switch, or the device can't time)
struct Acc {
    const char* name;
    double      ms;
    int         frames;
    double      max;
};
std::vector<Acc> g_acc;
double g_total = 0.0, g_total_max = 0.0;
int    g_frames = 0, g_dropped = 0;
DWORD  g_last_log = 0;

bool on() {
    if (g_state == 0) g_state = test_switch("DMC4_GPU_PROFILE") ? 1 : -1;
    return g_state > 0;
}

void release_all() {
    for (Frame& f : g_ring) {
        release(f.disjoint);
        release(f.freq);
        for (IDirect3DQuery9*& q : f.ts) release(q);
        f.n = 0;
        f.open = f.pending = false;
    }
    g_cur = -1;
}

bool collect(Frame& f) {
    BOOL disjoint = TRUE;
    UINT64 freq = 0, ts[kMarks] = {};
    if (f.disjoint->GetData(&disjoint, sizeof disjoint, 0) != S_OK || f.freq->GetData(&freq, sizeof freq, 0) != S_OK)
        return false;
    for (int i = 0; i < f.n; ++i)
        if (f.ts[i]->GetData(&ts[i], sizeof ts[i], 0) != S_OK) return false;
    if (disjoint || freq == 0 || f.n < 2) return true;
    for (int i = 1; i < f.n; ++i) {
        const double ms = static_cast<double>(ts[i] - ts[i - 1]) * 1000.0 / static_cast<double>(freq);
        auto it = std::find_if(g_acc.begin(), g_acc.end(), [&](const Acc& a) { return std::strcmp(a.name, f.name[i]) == 0; });
        if (it == g_acc.end()) g_acc.push_back({ f.name[i], ms, 1, ms });
        else { it->ms += ms; ++it->frames; it->max = (std::max)(it->max, ms); }
    }
    const double total = static_cast<double>(ts[f.n - 1] - ts[0]) * 1000.0 / static_cast<double>(freq);
    g_total += total;
    g_total_max = (std::max)(g_total_max, total);
    ++g_frames;
    return true;
}

bool make(IDirect3DDevice9* dev, D3DQUERYTYPE type, IDirect3DQuery9*& q) {
    if (!q && FAILED(dev->CreateQuery(type, &q))) {
        spdlog::warn("PostFX GPU profile: the device can't make timestamp queries");
        g_state = -1;
        return false;
    }
    return true;
}

void mark(IDirect3DDevice9* dev, const char* name) {
    if (g_state <= 0 || g_cur < 0 || !dev) return;
    Frame& f = g_ring[g_cur];
    if (!f.open || f.n >= kMarks || !make(dev, D3DQUERYTYPE_TIMESTAMP, f.ts[f.n])) return;
    f.ts[f.n]->Issue(D3DISSUE_END);
    f.name[f.n++] = name;
}

void end(IDirect3DDevice9* dev, const char* last);

void begin(IDirect3DDevice9* dev) {
    if (!on() || !dev) return;
    if (g_cur >= 0 && g_ring[g_cur].open) end(dev, "screen+idle");   // (no SCREEN pass: ends at the next frame)
    g_cur = (g_cur + 1) % kRing;
    Frame& f = g_ring[g_cur];
    if (f.pending && !collect(f)) ++g_dropped;
    f.pending = false;
    if (!make(dev, D3DQUERYTYPE_TIMESTAMPDISJOINT, f.disjoint) || !make(dev, D3DQUERYTYPE_TIMESTAMPFREQ, f.freq)) return;
    f.n = 0;
    f.open = true;
    f.disjoint->Issue(D3DISSUE_BEGIN);
    mark(dev, "start");
    if (GetTickCount() - g_last_log > 2000 && g_frames > 0) {
        g_last_log = GetTickCount();
        std::string s;
        for (const Acc& a : g_acc) s += fmt::format("{} {:.3f} (max {:.2f}), ", a.name, a.ms / a.frames, a.max);
        spdlog::info("GPU ms (mean of {} frames, {} dropped): {}total {:.3f} (max {:.2f})", g_frames, g_dropped, s,
                     g_total / g_frames, g_total_max);
        g_total_max = 0.0;
        g_acc.clear();
        g_total = 0.0;
        g_frames = g_dropped = 0;
    }
}

void end(IDirect3DDevice9* dev, const char* last) {
    if (g_state <= 0 || g_cur < 0) return;
    Frame& f = g_ring[g_cur];
    if (!f.open) return;
    mark(dev, last);
    f.freq->Issue(D3DISSUE_END);
    f.disjoint->Issue(D3DISSUE_END);
    f.open = false;
    f.pending = true;
}
} // namespace prof

void release_device_objects() {
    prof::release_all();
    // (the reflections' textures may still be bound to s11 / s12: the device holds a reference, which a Reset refuses)
    if (const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance))
        if (IDirect3DDevice9* dev = at<IDirect3DDevice9*>(render, kDevice)) {
            dev->SetTexture(11, nullptr);
            dev->SetTexture(12, nullptr);
        }
    g_ssr_window = false;
    release(g_prev_scene);
    g_prev_valid = false;
    g_prev_w = g_prev_h = 0;
    release(g_gi_target);
    release(g_gi_hist[0]);
    release(g_gi_hist[1]);
    g_gi_valid = false;
    g_gi_w = g_gi_h = 0;
    release(g_echo[0]);
    release(g_echo[1]);
    release(g_echo_joints);
    g_echo_w = g_echo_h = 0;
    g_echo_valid = false;
    release(g_ao_target);
    release(g_ao_blur);
    release(g_ao_hist[0]);
    release(g_ao_hist[1]);
    g_hist_valid = false;
    release(g_scene_copy);
    release(g_pick_rt);
    release(g_pick_sys);
    release(g_state);
    g_ao_w = g_ao_h = 0;
    release(g_pyr);
    for (IDirect3DTexture9*& t : g_pyr_scratch) release(t);
    g_pyr_scratch.clear();
    release(g_pyr_state);
    g_pyr_w = g_pyr_h = 0;
    g_pyr_levels = 0;
    g_pyr_valid = false;
}

struct PsSlot {
    IDirect3DPixelShader9** ps;
    std::vector<uint8_t>*   code;
};
const PsSlot kPs[] = {
    { &g_ps_ao, &g_code_ao }, { &g_ps_blur, &g_code_blur }, { &g_ps_outline, &g_code_outline },
    { &g_ps_contact, &g_code_contact }, { &g_ps_fxaa, &g_code_fxaa }, { &g_ps_highlight, &g_code_highlight },
    { &g_ps_temporal, &g_code_temporal }, { &g_ps_apply, &g_code_apply }, { &g_ps_echo_update, &g_code_echo_update },
    { &g_ps_echo_apply, &g_code_echo_apply }, { &g_ps_gi, &g_code_gi }, { &g_ps_gi_temporal, &g_code_gi_temporal },
    { &g_ps_gi_apply, &g_code_gi_apply }, { &g_ps_linz, &g_code_linz }, { &g_ps_hiz, &g_code_hiz },
};

bool ensure_shaders(IDirect3DDevice9* dev) {
    std::lock_guard lock(g_mutex);
    if (g_code_generation == g_ps_generation) {
        for (const PsSlot& s : kPs)
            if (!*s.ps) return false;
        return true;
    }
    for (const PsSlot& s : kPs) release(*s.ps);
    g_ps_generation = g_code_generation;
    for (const PsSlot& s : kPs)
        if (s.code->empty()) return false;
    for (const PsSlot& s : kPs)
        if (FAILED(dev->CreatePixelShader(reinterpret_cast<const DWORD*>(s.code->data()), s.ps))) {
            for (const PsSlot& t : kPs) release(*t.ps);
            g_error = "CreatePixelShader failed";
            return false;
        }
    return true;
}

bool ensure_target(IDirect3DDevice9* dev, UINT w, UINT h) {
    if (g_ao_target && g_ao_w == w && g_ao_h == h) return true;
    release(g_ao_target);
    release(g_ao_blur);
    release(g_ao_hist[0]);
    release(g_ao_hist[1]);
    g_hist_valid = false;
    if (FAILED(dev->CreateTexture((w + 1) / 2, (h + 1) / 2, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                  &g_ao_target, nullptr)))   // (half resolution: the blur upsamples it)
        return false;
    // temporal AO's targets (without them it stays off)
    if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_ao_blur, nullptr)) ||
        FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_G16R16F, D3DPOOL_DEFAULT, &g_ao_hist[0], nullptr)) ||
        FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_G16R16F, D3DPOOL_DEFAULT, &g_ao_hist[1], nullptr))) {
        release(g_ao_blur);
        release(g_ao_hist[0]);
        release(g_ao_hist[1]);
    }
    g_ao_w = w;
    g_ao_h = h;
    return true;
}

// motion echoes' targets at the depth texture's size
bool ensure_echo(IDirect3DDevice9* dev, const D3DSURFACE_DESC& d) {
    if (!g_echo_joints && FAILED(dev->CreateTexture(streak::kMaxJoints, 4, 1, D3DUSAGE_DYNAMIC, D3DFMT_A32B32G32R32F,
                                                     D3DPOOL_DEFAULT, &g_echo_joints, nullptr)))
        return false;
    if (g_echo[0] && g_echo[1] && g_echo_w == d.Width && g_echo_h == d.Height) return true;
    release(g_echo[0]);
    release(g_echo[1]);
    g_echo_valid = false;
    if (FAILED(dev->CreateTexture(d.Width, d.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_echo[0], nullptr)) ||
        FAILED(dev->CreateTexture(d.Width, d.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_echo[1], nullptr))) {
        release(g_echo[0]);
        release(g_echo[1]);
        return false;
    }
    g_echo_w = d.Width;
    g_echo_h = d.Height;
    return true;
}

// GI's targets at the depth texture's size
bool ensure_gi(IDirect3DDevice9* dev, UINT w, UINT h) {
    if (g_gi_target && g_gi_hist[0] && g_gi_hist[1] && g_gi_w == w && g_gi_h == h) return true;
    release(g_gi_target);
    release(g_gi_hist[0]);
    release(g_gi_hist[1]);
    g_gi_valid = false;
    if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_gi_target, nullptr)) ||
        FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_gi_hist[0], nullptr)) ||
        FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_gi_hist[1], nullptr))) {
        release(g_gi_target);
        release(g_gi_hist[0]);
        release(g_gi_hist[1]);
        return false;
    }
    g_gi_w = w;
    g_gi_h = h;
    return true;
}

// last frame's picture: the scene's size and format, with a mip chain when the device makes one (rough reflections)
bool ensure_prev(IDirect3DDevice9* dev, const D3DSURFACE_DESC& d) {
    if (g_prev_scene && g_prev_w == d.Width && g_prev_h == d.Height && g_prev_fmt == d.Format) return true;
    release(g_prev_scene);
    g_prev_valid = false;
    g_prev_levels = 1;
    // half resolution (reflections and GI read it blurred: the mip by roughness, GI's mip 1)
    const UINT w = (std::max)(d.Width / 2, 1u), h = (std::max)(d.Height / 2, 1u);
    const HRESULT hr = dev->CreateTexture(w, h, 0, D3DUSAGE_RENDERTARGET | D3DUSAGE_AUTOGENMIPMAP, d.Format, D3DPOOL_DEFAULT,
                                          &g_prev_scene, nullptr);
    if (hr == D3D_OK) {
        for (UINT s = (std::max)(w, h); s > 1; s >>= 1) ++g_prev_levels;
    } else {
        release(g_prev_scene);
        if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, d.Format, D3DPOOL_DEFAULT, &g_prev_scene, nullptr)))
            return false;
    }
    g_prev_w = d.Width;
    g_prev_h = d.Height;
    g_prev_fmt = d.Format;
    return true;
}

// the bound render target (the scene, at the main scene's first FILTER tag) into last frame's picture
void capture_scene(IDirect3DDevice9* dev) {
    IDirect3DSurface9* rt = nullptr;
    IDirect3DSurface9* dst = nullptr;
    D3DSURFACE_DESC d{};
    g_prev_valid = false;
    if (SUCCEEDED(dev->GetRenderTarget(0, &rt)) && SUCCEEDED(rt->GetDesc(&d)) && ensure_prev(dev, d) &&
        SUCCEEDED(g_prev_scene->GetSurfaceLevel(0, &dst)) &&
        SUCCEEDED(dev->StretchRect(rt, nullptr, dst, nullptr, D3DTEXF_LINEAR))) {
        if (g_prev_levels > 1) g_prev_scene->GenerateMipSubLevels();
        std::memcpy(g_prev_scene_vp, g_solid_vp, sizeof g_solid_vp);
        g_prev_valid = g_solid_vp_ok && g_vp_fresh;
    }
    release(dst);
    release(rt);
}

void set_linear_clamp(IDirect3DDevice9* dev, DWORD stage, IDirect3DTexture9* tex, bool mips) {
    dev->SetTexture(stage, tex);
    dev->SetSamplerState(stage, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(stage, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(stage, D3DSAMP_MIPFILTER, mips ? D3DTEXF_LINEAR : D3DTEXF_NONE);
    dev->SetSamplerState(stage, D3DSAMP_MAXMIPLEVEL, 0);
    dev->SetSamplerState(stage, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(stage, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(stage, D3DSAMP_SRGBTEXTURE, FALSE);
}

// a texture to copy the scene into (its size and format), for FXAA
bool ensure_scene_copy(IDirect3DDevice9* dev, const D3DSURFACE_DESC& d) {
    if (g_scene_copy && g_copy_w == d.Width && g_copy_h == d.Height && g_copy_fmt == d.Format) return true;
    release(g_scene_copy);
    if (FAILED(dev->CreateTexture(d.Width, d.Height, 1, D3DUSAGE_RENDERTARGET, d.Format, D3DPOOL_DEFAULT, &g_scene_copy,
                                  nullptr)))
        return false;
    g_copy_w = d.Width;
    g_copy_h = d.Height;
    g_copy_fmt = d.Format;
    return true;
}

struct Vertex {
    float x, y, z, rhw;
    float u, v;
};

// one triangle over the whole target (pixel centres on texel centres: D3D9's half-pixel offset)
void draw_fullscreen(IDirect3DDevice9* dev, UINT w, UINT h);
void set_point_clamp(IDirect3DDevice9* dev, DWORD stage, IDirect3DTexture9* tex);

bool ensure_pyramid(IDirect3DDevice9* dev, UINT w, UINT h) {
    if (g_pyr && g_pyr_w == w && g_pyr_h == h) return true;
    release(g_pyr);
    for (IDirect3DTexture9*& t : g_pyr_scratch) release(t);
    g_pyr_scratch.clear();
    g_pyr_valid = false;
    if (FAILED(dev->CreateTexture(w, h, 0, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &g_pyr, nullptr))) return false;
    g_pyr_levels = static_cast<int>(g_pyr->GetLevelCount());
    g_pyr_scratch.assign(g_pyr_levels, nullptr);
    for (int l = 1; l < g_pyr_levels; ++l) {
        D3DSURFACE_DESC d;
        if (FAILED(g_pyr->GetLevelDesc(l, &d)) ||
            FAILED(dev->CreateTexture(d.Width, d.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &g_pyr_scratch[l], nullptr))) {
            release(g_pyr);
            for (IDirect3DTexture9*& t : g_pyr_scratch) release(t);
            g_pyr_scratch.clear();
            return false;
        }
    }
    g_pyr_w = w;
    g_pyr_h = h;
    return true;
}

// The depth pyramid, at the main scene's first solid tag (the depth pass is done; the materials that trace draw after).
// Inside sRender::dispatchCommands: the device's state is captured and put back (render target and depth surface by hand),
// so the game's parameter cache stays right.
void build_pyramid(IDirect3DDevice9* dev) {
    g_pyr_valid = false;
    const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance);
    const uintptr_t camera = *reinterpret_cast<uintptr_t*>(kCameraInstance);
    const uintptr_t depth_obj = render ? at<uintptr_t>(render, kDepthTexture) : 0;
    IDirect3DTexture9* depth = depth_obj ? at<IDirect3DTexture9*>(depth_obj, kTexD3D) : nullptr;
    if (!depth || !camera || !ensure_shaders(dev) || !g_ps_linz || !g_ps_hiz) return;
    D3DSURFACE_DESC desc;
    if (FAILED(depth->GetLevelDesc(0, &desc)) || !ensure_pyramid(dev, desc.Width, desc.Height)) return;
    if (!g_pyr_state && FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_pyr_state))) return;
    const MtMatrix& proj = reinterpret_cast<const sCamera*>(camera)->viewports[0].mProjMat;
    const float c0[4] = { proj.m1.x, proj.m2.y, proj.m3.z, proj.m4.z };
    const float c1[4] = { proj.m3.w, 0.0f, 0.0f, 0.0f };
    if (c0[3] == 0.0f) return;
    g_pyr_state->Capture();
    IDirect3DSurface9* rt = nullptr;
    IDirect3DSurface9* ds = nullptr;
    dev->GetRenderTarget(0, &rt);
    dev->GetDepthStencilSurface(&ds);
    dev->SetDepthStencilSurface(nullptr);
    dev->SetVertexShader(nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetPixelShaderConstantF(0, c0, 1);
    dev->SetPixelShaderConstantF(1, c1, 1);
    // level 0: linear distance from the packed depth
    IDirect3DSurface9* s = nullptr;
    bool ok = SUCCEEDED(g_pyr->GetSurfaceLevel(0, &s));
    if (ok) {
        dev->SetRenderTarget(0, s);
        release(s);
        set_point_clamp(dev, 0, depth);
        dev->SetPixelShader(g_ps_linz);
        draw_fullscreen(dev, desc.Width, desc.Height);
        // the levels above: the nearest of each 2 x 2 of the level below, into a scratch target, copied in
        dev->SetTexture(0, g_pyr);
        dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MAXMIPLEVEL, 0);
        dev->SetPixelShader(g_ps_hiz);
        for (int l = 1; l < g_pyr_levels && ok; ++l) {
            D3DSURFACE_DESC src, dst;
            IDirect3DSurface9* scratch = nullptr;
            IDirect3DSurface9* level = nullptr;
            ok = SUCCEEDED(g_pyr->GetLevelDesc(l - 1, &src)) && SUCCEEDED(g_pyr->GetLevelDesc(l, &dst)) &&
                 SUCCEEDED(g_pyr_scratch[l]->GetSurfaceLevel(0, &scratch)) && SUCCEEDED(g_pyr->GetSurfaceLevel(l, &level));
            if (ok) {
                const float c170[4] = { static_cast<float>(l - 1), static_cast<float>(src.Width), static_cast<float>(src.Height), 0.0f };
                dev->SetPixelShaderConstantF(170, c170, 1);
                dev->SetRenderTarget(0, scratch);
                draw_fullscreen(dev, dst.Width, dst.Height);
                ok = SUCCEEDED(dev->StretchRect(scratch, nullptr, level, nullptr, D3DTEXF_NONE));
            }
            release(scratch);
            release(level);
        }
        dev->SetTexture(0, nullptr);
    }
    dev->SetRenderTarget(0, rt);
    dev->SetDepthStencilSurface(ds);
    release(rt);
    release(ds);
    g_pyr_state->Apply();
    g_pyr_valid = ok;
}

void draw_fullscreen(IDirect3DDevice9* dev, UINT w, UINT h) {
    const float fw = static_cast<float>(w), fh = static_cast<float>(h);
    const Vertex v[3] = {
        { -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 0.0f },
        { 2.0f * fw - 0.5f, -0.5f, 0.0f, 1.0f, 2.0f, 0.0f },
        { -0.5f, 2.0f * fh - 0.5f, 0.0f, 1.0f, 0.0f, 2.0f },
    };
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, v, sizeof(Vertex));
}

void set_point_clamp(IDirect3DDevice9* dev, DWORD stage, IDirect3DTexture9* tex) {
    dev->SetTexture(stage, tex);
    dev->SetSamplerState(stage, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(stage, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(stage, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(stage, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(stage, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(stage, D3DSAMP_SRGBTEXTURE, FALSE);
}

// Debug: a render target's pixels to <game>\dmc4_hook_screenshots\<name>.raw (BGRA, rows top down; diag.capture 5 -> 6)
void dump_target(IDirect3DDevice9* dev, IDirect3DSurface9* rt, UINT w, UINT h, const char* name) {
    IDirect3DSurface9* sys = nullptr;
    if (FAILED(dev->CreateOffscreenPlainSurface(w, h, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr))) return;
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(dev->GetRenderTargetData(rt, sys)) && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
        std::ofstream f(std::string("dmc4_hook_screenshots\\") + name + ".raw", std::ios::binary);
        for (UINT y = 0; y < h; ++y) f.write(static_cast<const char*>(lr.pBits) + y * lr.Pitch, w * 4);
        sys->UnlockRect();
    }
    sys->Release();
}

// The object picker's depth sample: the requested pixel's depth texel (1 x 1 StretchRect, read back), decoded and turned
// into a world point with this frame's camera (viewport 0; view rows are row vectors, the view is rigid).
void service_pick(IDirect3DDevice9* dev, IDirect3DTexture9* depth, const D3DSURFACE_DESC& desc, const sCamera* cam) {
    std::shared_ptr<PickRequest> req;
    {
        std::lock_guard lock(g_pick_mutex);
        req = std::move(g_pick);
        g_pick.reset();
        g_pick_pending = false;
    }
    if (!req) return;
    DepthSample s;
    IDirect3DSurface9* bb = nullptr;
    IDirect3DSurface9* src = nullptr;
    IDirect3DSurface9* dst = nullptr;
    D3DSURFACE_DESC bd{};
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || FAILED(bb->GetDesc(&bd))) bd = desc;
    release(bb);
    const int tx = std::clamp((int)((long long)req->x * desc.Width / (std::max)(bd.Width, 1u)), 0, (int)desc.Width - 1);
    const int ty = std::clamp((int)((long long)req->y * desc.Height / (std::max)(bd.Height, 1u)), 0, (int)desc.Height - 1);
    s.texel[0] = tx;
    s.texel[1] = ty;
    if (!g_pick_rt && FAILED(dev->CreateTexture(1, 1, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_pick_rt,
                                                 nullptr)))
        s.error = "can't make the 1 x 1 target";
    if (s.error.empty() && !g_pick_sys &&
        FAILED(dev->CreateOffscreenPlainSurface(1, 1, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &g_pick_sys, nullptr)))
        s.error = "can't make the 1 x 1 copy";
    D3DLOCKED_RECT lr{};
    const RECT r{ tx, ty, tx + 1, ty + 1 };
    if (s.error.empty() && (FAILED(depth->GetSurfaceLevel(0, &src)) || FAILED(g_pick_rt->GetSurfaceLevel(0, &dst)) ||
                            FAILED(dev->StretchRect(src, &r, dst, nullptr, D3DTEXF_POINT)) ||
                            FAILED(dev->GetRenderTargetData(dst, g_pick_sys)) ||
                            FAILED(g_pick_sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))))
        s.error = "can't read the depth texture";
    release(src);
    release(dst);
    if (s.error.empty()) {
        const uint8_t* p = static_cast<const uint8_t*>(lr.pBits);     // B G R A
        s.id = p[0];                                                  // the object ID (tag.inc)
        s.unit = tags::unit_of(p[0]);
        const float z = p[2] / 255.0f * 0.00389099144f + p[1] / 255.0f * 1.51991853e-5f + p[3] / 255.0f * 0.99609381f;
        g_pick_sys->UnlockRect();
        const MtMatrix& P = cam->viewports[0].mProjMat;
        const MtMatrix& V = cam->viewports[0].mViewMat;
        if (z >= 0.99999f) {
            s.error = "nothing there (sky: no depth)";
        } else if (P.m1.x == 0.0f || P.m2.y == 0.0f || P.m3.w == 0.0f) {
            s.error = "no camera projection";
        } else {
            const float d = std::fabs(P.m4.z / (z * P.m3.w - P.m3.z));
            const float nx = (tx + 0.5f) / desc.Width * 2.0f - 1.0f, ny = 1.0f - (ty + 0.5f) / desc.Height * 2.0f;
            const float v[3] = { nx * d / P.m1.x, ny * d / P.m2.y, d / P.m3.w };   // view space (w = P23 x z = d)
            const float t[3] = { v[0] - V.m4.x, v[1] - V.m4.y, v[2] - V.m4.z };
            s.world[0] = t[0] * V.m1.x + t[1] * V.m1.y + t[2] * V.m1.z;
            s.world[1] = t[0] * V.m2.x + t[1] * V.m2.y + t[2] * V.m2.z;
            s.world[2] = t[0] * V.m3.x + t[1] * V.m3.y + t[2] * V.m3.z;
            s.distance = d;
            s.ok = true;
        }
    }
    req->done.set_value(s);
}

bool invert4(const float m[16], float out[16]) {
    double a[4][8];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 8; ++c) a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r ? 1.0 : 0.0);
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        if (std::fabs(a[p][c]) < 1e-20) return false;
        if (p != c)
            for (int k = 0; k < 8; ++k) std::swap(a[p][k], a[c][k]);
        const double inv = 1.0 / a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] *= inv;
        for (int r = 0; r < 4; ++r)
            if (r != c) {
                const double f = a[r][c];
                for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k];
            }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out[r * 4 + c] = static_cast<float>(a[r][c + 4]);
    return true;
}

// outlines and cel shading go together (the user, 2026-11-23): the cel shading switch turns both on
bool outlines_on() { return cel::settings.on && settings.outline; }
bool highlight_on() { return settings.highlight && selection::unit() != 0; }

// The callbacks into the main scene (grass), once per dispatch. After the AO, contact shadows and GI when those are on:
// they are for what stands in the scene, and drawn first the blades got either their neighbours' AO (a dense lawn nearly
// black) or that of the twigs hidden behind them. Grass takes the ground's colour at its roots, their AO included.
OpaqueCallback g_opaque[4] = {};
int            g_opaque_count = 0;
bool           g_opaque_done = false;   // the callbacks ran in this dispatch
void run_opaque_callbacks(IDirect3DDevice9* dev) {
    if (g_opaque_done || !g_opaque_count) return;
    g_opaque_done = true;
    for (int i = 0; i < g_opaque_count; ++i) g_opaque[i](dev);
    prof::mark(dev, "grass (opaque callbacks)");
}

void draw_post() {
    g_diag.stage = 1;
    const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance);
    const uintptr_t camera = *reinterpret_cast<uintptr_t*>(kCameraInstance);
    if (!render || !camera) return;
    IDirect3DDevice9* dev = at<IDirect3DDevice9*>(render, kDevice);
    const uintptr_t depth_obj = at<uintptr_t>(render, kDepthTexture);
    g_diag.stage = 2;
    if (!dev || !depth_obj) return;
    g_diag.stage = 3;
    IDirect3DTexture9* depth = at<IDirect3DTexture9*>(depth_obj, kTexD3D);
    if (!depth) return;
    if (g_pick_pending) {
        D3DSURFACE_DESC pd;
        if (SUCCEEDED(depth->GetLevelDesc(0, &pd))) service_pick(dev, depth, pd, reinterpret_cast<const sCamera*>(camera));
    }
    if (!(settings.ao || outlines_on() || settings.contact || settings.aa || highlight_on() || g_streak.on || settings.gi))
        return;   // only a pick this frame
    g_diag.stage = 4;
    if (!ensure_shaders(dev)) return;
    g_diag.stage = 5;
    D3DSURFACE_DESC desc;
    if (FAILED(depth->GetLevelDesc(0, &desc)) || !ensure_target(dev, desc.Width, desc.Height)) return;
    g_diag.stage = 6;
    if (!g_state && FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_state))) return;
    g_diag.stage = 7;

    // the main view's projection (sCamera viewport 0; MtMatrix rows m1..m4, row vectors)
    const auto* cam = reinterpret_cast<const sCamera*>(camera);
    const MtMatrix& proj = cam->viewports[0].mProjMat;
    const float c0[4] = { proj.m1.x, proj.m2.y, proj.m3.z, proj.m4.z };
    const float c1[4] = { proj.m3.w, 0.0f, 0.0f, 0.0f };
    std::memcpy(g_diag.proj, c0, sizeof c0);
    g_diag.proj[4] = c1[0];
    if (c0[0] == 0.0f || c0[1] == 0.0f || c0[3] == 0.0f) return;
    g_diag.stage = 8;
    const float fw = static_cast<float>(desc.Width), fh = static_cast<float>(desc.Height);
    const float c2[4] = { 1.0f / fw, 1.0f / fh, fw, fh };
    const float c3[4] = { settings.ao_radius, settings.ao_strength, 0.03f, 4000.0f };  // radius, strength, bias, fade start (cm)
    // temporal AO: this frame's view-projection (the last opaque draw's gXfViewProj, c0-c3, as Grass reads it)
    float vp[16], inv_vp[16];
    const bool have_vp = SUCCEEDED(dev->GetVertexShaderConstantF(0, vp, 4)) && (vp[12] != 0.0f || vp[13] != 0.0f || vp[14] != 0.0f) &&
                         invert4(vp, inv_vp);
    const bool temporal = settings.ao && settings.ao_temporal && g_ao_blur && g_ao_hist[0] && g_ao_hist[1] && settings.ao_view != 2 &&
                          have_vp;
    if (!temporal) g_hist_valid = false;
    const float c4[4] = { 6000.0f, 0.08f, static_cast<float>(settings.ao_view),   // fade end (cm), max screen radius (uv), view,
                          temporal ? static_cast<float>(g_ao_frame++ % 16) : 0.0f };   // the frame: the samples turn (temporal)
    // outline: the neighbour offset in px (the width is per 1080 lines), silhouette / crease thresholds from Detail
    const float detail = std::clamp(settings.outline_detail, 0.0f, 1.0f);
    const float c5[4] = { (std::max)(1.0f, settings.outline_width * fh / 1080.0f), 0.05f,
                          0.02f * std::pow(10.0f, (0.5f - detail) * 2.0f),   // Detail 0.5 = 0.02, 1 = 0.002, 0 = 0.2
                          settings.outline_opacity };
    const float c6[4] = { settings.outline_color[0], settings.outline_color[1], settings.outline_color[2],
                          settings.outline_distance * 100.0f };
    // contact shadows: toward the sun in the shader's camera space (x = view x * sign(P00), y = view y * sign(P11),
    // z = view z * P23 = the distance ahead); the view matrix's rows turn a world direction (row vectors)
    const MtMatrix& view = cam->viewports[0].mViewMat;
    const float tx = -g_sun[0], ty = -g_sun[1], tz = -g_sun[2];
    float lx = (tx * view.m1.x + ty * view.m2.x + tz * view.m3.x) * (proj.m1.x < 0.0f ? -1.0f : 1.0f);
    float ly = (tx * view.m1.y + ty * view.m2.y + tz * view.m3.y) * (proj.m2.y < 0.0f ? -1.0f : 1.0f);
    float lz = (tx * view.m1.z + ty * view.m2.z + tz * view.m3.z) * (proj.m3.w < 0.0f ? -1.0f : 1.0f);
    const float ll = std::sqrt(lx * lx + ly * ly + lz * lz);
    if (ll > 1e-6f) { lx /= ll; ly /= ll; lz /= ll; }
    const float c7[4] = { lx, ly, lz, settings.contact_length };
    const float c8[4] = { 25.0f, settings.contact_darkness, 3000.0f, 0.0f };   // thickness (cm), darkness, gone at (cm)
    const float c9[4] = { settings.aa_softness, 0.125f, 0.0312f, 0.0f };          // FXAA: subpixel, edge thresholds

    prof::mark(dev, "pfx setup");
    g_state->Capture();
    IDirect3DSurface9* scene = nullptr;
    IDirect3DSurface9* scene_depth = nullptr;
    IDirect3DSurface9* ao_surface = nullptr;
    dev->GetRenderTarget(0, &scene);
    dev->GetDepthStencilSurface(&scene_depth);
    g_ao_target->GetSurfaceLevel(0, &ao_surface);

    const float c21[4] = { 2.0f, 0.5f, 0.0f, 0.0f };   // the AO / GI targets are at half resolution
    const UINT half_w = (desc.Width + 1) / 2, half_h = (desc.Height + 1) / 2;
    // the passes' state (again after the callbacks, which draw with the game's)
    const auto set_pass_state = [&] {
        dev->SetVertexShader(nullptr);
        dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
        dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
        dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
        dev->SetPixelShaderConstantF(0, c0, 1);
        dev->SetPixelShaderConstantF(1, c1, 1);
        dev->SetPixelShaderConstantF(2, c2, 1);
        dev->SetPixelShaderConstantF(3, c3, 1);
        dev->SetPixelShaderConstantF(4, c4, 1);
        dev->SetPixelShaderConstantF(5, c5, 1);
        dev->SetPixelShaderConstantF(6, c6, 1);
        dev->SetPixelShaderConstantF(7, c7, 1);
        dev->SetPixelShaderConstantF(8, c8, 1);
        dev->SetPixelShaderConstantF(9, c9, 1);
        dev->SetPixelShaderConstantF(21, c21, 1);
        set_point_clamp(dev, 0, depth);
    };
    set_pass_state();

    // GI: one bounce of last frame's picture from the surfaces around each pixel, steadied over frames, added to the scene
    // (from a copy of it) before the AO darkens it
    const bool gi = settings.gi && g_prev_valid && g_prev_scene && have_vp && ensure_gi(dev, half_w, half_h);
    if (!gi) g_gi_valid = false;
    if (gi) {
        IDirect3DSurface9* s = nullptr;
        const float c164[4] = { settings.gi_radius, settings.gi_strength, settings.gi_view ? 1.0f : 0.0f,
                                static_cast<float>(g_gi_frame++ % 16) };
        dev->SetPixelShaderConstantF(12, inv_vp, 4);
        dev->SetPixelShaderConstantF(160, g_prev_scene_vp, 4);
        dev->SetPixelShaderConstantF(164, c164, 1);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        dev->SetDepthStencilSurface(nullptr);
        // 1: gathered
        g_gi_target->GetSurfaceLevel(0, &s);
        dev->SetRenderTarget(0, s);
        release(s);
        set_linear_clamp(dev, 6, g_prev_scene, g_prev_levels > 1);
        dev->SetPixelShader(g_ps_gi);
        draw_fullscreen(dev, half_w, half_h);
        // 2: blended with last frame's at the same world point
        const int cur = g_gi_cur, prev = cur ^ 1;
        g_gi_hist[cur]->GetSurfaceLevel(0, &s);
        dev->SetRenderTarget(0, s);
        release(s);
        set_point_clamp(dev, 7, g_gi_target);
        set_linear_clamp(dev, 3, g_gi_hist[prev], false);
        const float c20[4] = { g_gi_valid ? 0.08f : 1.0f, 0.04f, 0.3f, 2.0f };
        dev->SetPixelShaderConstantF(16, g_gi_prev_vp, 4);
        dev->SetPixelShaderConstantF(20, c20, 1);
        dev->SetPixelShader(g_ps_gi_temporal);
        draw_fullscreen(dev, half_w, half_h);
        dev->SetTexture(3, nullptr);
        // 3: added to the scene
        D3DSURFACE_DESC sd;
        IDirect3DSurface9* copy = nullptr;
        if (SUCCEEDED(scene->GetDesc(&sd)) && ensure_scene_copy(dev, sd) && SUCCEEDED(g_scene_copy->GetSurfaceLevel(0, &copy)) &&
            SUCCEEDED(dev->StretchRect(scene, nullptr, copy, nullptr, D3DTEXF_NONE))) {
            dev->SetRenderTarget(0, scene);
            set_point_clamp(dev, 2, g_scene_copy);
            set_point_clamp(dev, 7, g_gi_hist[cur]);
            dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
            dev->SetPixelShader(g_ps_gi_apply);
            draw_fullscreen(dev, sd.Width, sd.Height);
            dev->SetTexture(2, nullptr);
        }
        release(copy);
        dev->SetTexture(6, nullptr);
        dev->SetTexture(7, nullptr);
        dev->SetRenderTarget(0, scene);
        std::memcpy(g_gi_prev_vp, vp, sizeof vp);
        g_gi_cur = prev;
        g_gi_valid = true;
    }

    prof::mark(dev, "pfx gi");
    // the passes below multiply onto the scene (dest x src; the scene's alpha kept)
    const auto set_multiply = [&] {
        dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
    };
    set_multiply();
    if (settings.ao || settings.contact) {
        // 1: occlusion into our target: AO, then contact shadows multiplied into it (both dithered in 4 x 4 cells)
        dev->SetRenderTarget(0, ao_surface);
        dev->SetDepthStencilSurface(nullptr);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        if (settings.ao) {
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            dev->SetPixelShader(g_ps_ao);
            draw_fullscreen(dev, half_w, half_h);
        }
        if (settings.contact) {
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, settings.ao ? TRUE : FALSE);
            dev->SetPixelShader(g_ps_contact);
            draw_fullscreen(dev, half_w, half_h);
        }

        if (g_diag.capture == 5) {
            IDirect3DSurface9* depth_surface = nullptr;
            depth->GetSurfaceLevel(0, &depth_surface);
            dump_target(dev, depth_surface, desc.Width, desc.Height, "pfx_depth");
            dump_target(dev, ao_surface, desc.Width, desc.Height, "pfx_ao");
            release(depth_surface);
            g_diag.capture = 6;
        }

        if (temporal) {
            // 2: blurred into its own target, blended with last frame's (3), multiplied onto the scene (4)
            IDirect3DSurface9* s = nullptr;
            g_ao_blur->GetSurfaceLevel(0, &s);
            dev->SetRenderTarget(0, s);
            release(s);
            set_point_clamp(dev, 1, g_ao_target);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
            dev->SetPixelShader(g_ps_blur);
            draw_fullscreen(dev, desc.Width, desc.Height);

            const int cur = g_hist_cur, prev = cur ^ 1;
            g_ao_hist[cur]->GetSurfaceLevel(0, &s);
            dev->SetRenderTarget(0, s);
            release(s);
            set_point_clamp(dev, 1, g_ao_blur);
            dev->SetTexture(3, g_ao_hist[prev]);
            dev->SetSamplerState(3, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(3, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(3, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            dev->SetSamplerState(3, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(3, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(3, D3DSAMP_SRGBTEXTURE, FALSE);
            // this frame's weight at rest / moving 2 px or more, the distance tolerance
            const float c20[4] = { g_hist_valid ? 0.05f : 1.0f, 0.04f, 0.25f, 2.0f };
            dev->SetPixelShaderConstantF(12, inv_vp, 4);
            dev->SetPixelShaderConstantF(16, g_prev_vp, 4);
            dev->SetPixelShaderConstantF(20, c20, 1);
            dev->SetPixelShader(g_ps_temporal);
            draw_fullscreen(dev, desc.Width, desc.Height);
            dev->SetTexture(3, nullptr);

            dev->SetRenderTarget(0, scene);
            set_point_clamp(dev, 1, g_ao_hist[cur]);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, settings.ao_view ? FALSE : TRUE);
            dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
            dev->SetPixelShader(g_ps_apply);
            draw_fullscreen(dev, desc.Width, desc.Height);
            std::memcpy(g_prev_vp, vp, sizeof vp);
            g_hist_cur = prev;
            g_hist_valid = true;
        } else {
        // 2: blurred, multiplied onto the scene (dest x src; the scene's alpha kept)
        dev->SetRenderTarget(0, scene);
        set_point_clamp(dev, 1, g_ao_target);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, settings.ao_view ? FALSE : TRUE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
        dev->SetPixelShader(g_ps_blur);
        draw_fullscreen(dev, desc.Width, desc.Height);
        }
    }

    prof::mark(dev, "pfx ao+contact");
    // the grass, over that and under the outlines and anti-aliasing, with the game's state back as it was
    if (g_opaque_count && !g_opaque_done) {
        dev->SetTexture(1, nullptr);
        dev->SetRenderTarget(0, scene);
        dev->SetDepthStencilSurface(scene_depth);
        g_state->Apply();
        run_opaque_callbacks(dev);
        set_pass_state();
        set_multiply();
    }
    // AfterImage's streak: the models of the players whose trail is open (their object IDs in the depth) kept in the
    // echo target every frame, carried with the camera and faded, added as a solid glow where it stands in front of what
    // is there now
    const StreakSettings streak = g_streak;
    bool emitting = false;
    {
        std::lock_guard lock(g_streak_mutex);
        for (const auto& player : g_streak_ids) emitting = emitting || player[0] != 0;
    }
    g_echo_idle = emitting ? 0 : g_echo_idle + 1;
    // an echo fades by 0.05 ^ (1 / length) a frame and counts until 0.002: gone after about 2.1 x length frames
    const bool streak_live = g_echo_idle <= static_cast<int>(2.2f * (std::max)(streak.length, 1.0f)) + 2;
    if (streak.on && streak_live && have_vp && tags::enabled && ensure_echo(dev, desc)) {
        // per player: his models' IDs (8 a player, 2 registers) and where his silhouette was last tick relative to now on
        // screen (his position then and now, both seen with this frame's camera)
        float ids[4 * streak::kMaxIds] = {};
        float sweep[4][4] = {};
        float body[4][4] = {};
        int n = 0;
        {
            std::lock_guard lock(g_streak_mutex);
            float depth = 0.0f;   // the last to_uv's view depth (cm)
            auto to_uv = [&](const float p[3], float uv[2]) {
                const float q[4] = { p[0], p[1] + 100.0f, p[2], 1.0f };   // about his middle
                float c[4];
                for (int r = 0; r < 4; ++r) c[r] = q[0] * vp[r * 4] + q[1] * vp[r * 4 + 1] + q[2] * vp[r * 4 + 2] + q[3] * vp[r * 4 + 3];
                if (c[3] <= 1.0f) return false;
                uv[0] = c[0] / c[3] * 0.5f + 0.5f;
                uv[1] = 0.5f - c[1] / c[3] * 0.5f;
                depth = c[3];
                return true;
            };
            for (int i = 0; i < 4; ++i) {
                bool any = false;
                for (int k = 0; k < streak::kMaxIds; ++k)
                    if (g_streak_ids[i][k]) { ids[i * streak::kMaxIds + k] = g_streak_ids[i][k] / 255.0f; any = true; ++n; }
                if (!any) continue;
                float now[2], before[2];
                if (!to_uv(g_streak_pos[i][0], now)) continue;
                sweep[i][3] = depth;
                body[i][0] = g_streak_pos[i][0][0];   // his feet now: a pixel outside a capsule round him isn't his
                body[i][1] = g_streak_pos[i][0][1];
                body[i][2] = g_streak_pos[i][0][2];
                body[i][3] = 1.0f;
                if (to_uv(g_streak_pos[i][1], before)) {
                    const float dx = before[0] - now[0], dy = before[1] - now[1];
                    if (dx * dx + dy * dy < 0.09f) { sweep[i][0] = dx; sweep[i][1] = dy; }   // (a warp: no sweep)
                }
                sweep[i][2] = 1.0f;
            }
        }
        const float c41[4] = { streak.cycle ? 1.0f : 0.0f, streak.hue, 0.0f, 0.0f };
        dev->SetPixelShaderConstantF(37, &sweep[0][0], 4);
        dev->SetPixelShaderConstantF(41, c41, 1);
        // this frame's view-projection and the inverse of last frame's (the echoes carried with their own depth)
        float inv_prev[16];
        if (!invert4(g_echo_prev_vp, inv_prev)) std::memcpy(inv_prev, inv_vp, sizeof inv_prev);
        dev->SetPixelShaderConstantF(42, vp, 4);
        dev->SetPixelShaderConstantF(46, inv_prev, 4);
        dev->SetPixelShaderConstantF(50, &body[0][0], 4);
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(g_echo_joints->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
            std::lock_guard lock(g_streak_mutex);
            for (int i = 0; i < 4; ++i)
                std::memcpy(static_cast<uint8_t*>(lr.pBits) + i * lr.Pitch, g_streak_joints[i], sizeof g_streak_joints[i]);
            g_echo_joints->UnlockRect(0);
        }
        set_point_clamp(dev, 4, g_echo_joints);
        // the trail's move on screen: player 1's place last tick (about his middle) seen with last frame's camera and
        // with this one's
        float shift[4] = {};
        {
            std::lock_guard lock(g_streak_mutex);
            const float* p = g_streak_pos[0][1][0] != 0.0f || g_streak_pos[0][1][2] != 0.0f ? g_streak_pos[0][1] : g_streak_pos[0][0];
            const float q[4] = { p[0], p[1] + 100.0f, p[2], 1.0f };
            float a[4], b[4];
            for (int r = 0; r < 4; ++r) {
                a[r] = q[0] * g_echo_prev_vp[r * 4] + q[1] * g_echo_prev_vp[r * 4 + 1] + q[2] * g_echo_prev_vp[r * 4 + 2] + g_echo_prev_vp[r * 4 + 3];
                b[r] = q[0] * vp[r * 4] + q[1] * vp[r * 4 + 1] + q[2] * vp[r * 4 + 2] + vp[r * 4 + 3];
            }
            if (a[3] > 1.0f && b[3] > 1.0f && (p[0] != 0.0f || p[2] != 0.0f)) {
                const float du = (a[0] / a[3] - b[0] / b[3]) * 0.5f, dv = (b[1] / b[3] - a[1] / a[3]) * 0.5f;
                if (du * du + dv * dv < 0.09f) { shift[0] = du; shift[1] = dv; shift[2] = b[3] - a[3]; }
            }
        }
        dev->SetPixelShaderConstantF(54, shift, 1);
        const float len = (std::max)(streak.length, 1.0f);
        // last frames' boxes move with the trail (an echo at p shows at p - shift) and go once faded out (0.05 ^ (age /
        // length) under the 0.002 the update clears at)
        const int life = static_cast<int>(std::ceil(2.08f * len)) + 2;
        for (EchoBox& b : g_echo_boxes) {
            b.x0 -= shift[0]; b.x1 -= shift[0];
            b.y0 -= shift[1]; b.y1 -= shift[1];
            ++b.age;
        }
        g_echo_boxes.erase(std::remove_if(g_echo_boxes.begin(), g_echo_boxes.end(), [&](const EchoBox& b) {
                               return b.age > life || b.x1 < 0.0f || b.y1 < 0.0f || b.x0 > 1.0f || b.y0 > 1.0f; }),
                           g_echo_boxes.end());
        // this frame's: per emitting player, his joints padded by the 45 cm a pixel may be from one (and some), joined with
        // the same box moved to where his silhouette was last tick (the update sweeps between them)
        float area[4][4];   // (per player, his box alone: the update's sweep looks only there)
        for (auto& a : area) { a[0] = a[1] = 2.0f; a[2] = a[3] = -1.0f; }
        if (n > 0) {
            std::lock_guard lock(g_streak_mutex);
            const float su = 25.0f * std::sqrt(vp[0] * vp[0] + vp[1] * vp[1] + vp[2] * vp[2]);   // 50 cm on screen x depth
            const float sv = 25.0f * std::sqrt(vp[4] * vp[4] + vp[5] * vp[5] + vp[6] * vp[6]);
            for (int i = 0; i < 4; ++i) {
                if (sweep[i][2] < 0.5f) continue;
                EchoBox b = { 2.0f, 2.0f, -1.0f, -1.0f, 0 };
                for (int k = 0; k < streak::kMaxJoints; ++k) {
                    const float* j = g_streak_joints[i][k];
                    if (j[3] < 0.5f) break;
                    float c[4];
                    for (int r = 0; r < 4; ++r) c[r] = j[0] * vp[r * 4] + j[1] * vp[r * 4 + 1] + j[2] * vp[r * 4 + 2] + vp[r * 4 + 3];
                    if (c[3] <= 60.0f) { b = { -1.0f, -1.0f, 2.0f, 2.0f, 0 }; break; }   // at the camera: anywhere
                    const float u = c[0] / c[3] * 0.5f + 0.5f, v = 0.5f - c[1] / c[3] * 0.5f;
                    const float pu = su / c[3], pv = sv / c[3];
                    b.x0 = (std::min)(b.x0, u - pu); b.x1 = (std::max)(b.x1, u + pu);
                    b.y0 = (std::min)(b.y0, v - pv); b.y1 = (std::max)(b.y1, v + pv);
                }
                if (b.x1 < b.x0) continue;
                area[i][0] = (std::max)(b.x0, 0.0f); area[i][1] = (std::max)(b.y0, 0.0f);   // (on screen: the sweep
                area[i][2] = (std::min)(b.x1, 1.0f); area[i][3] = (std::min)(b.y1, 1.0f);   // stops at its edge)
                b.x0 = (std::min)(b.x0, b.x0 + sweep[i][0]); b.x1 = (std::max)(b.x1, b.x1 + sweep[i][0]);
                b.y0 = (std::min)(b.y0, b.y0 + sweep[i][1]); b.y1 = (std::max)(b.y1, b.y1 + sweep[i][1]);
                if (b.x1 >= 0.0f && b.y1 >= 0.0f && b.x0 <= 1.0f && b.y0 <= 1.0f) g_echo_boxes.push_back(b);
            }
        }
        dev->SetPixelShaderConstantF(152, &area[0][0], 4);
        // their union in pixels (a few more round the edges)
        RECT box = { 0, 0, 0, 0 };
        if (!g_echo_boxes.empty()) {
            float x0 = 2.0f, y0 = 2.0f, x1 = -1.0f, y1 = -1.0f;
            for (const EchoBox& b : g_echo_boxes) {
                x0 = (std::min)(x0, b.x0); y0 = (std::min)(y0, b.y0);
                x1 = (std::max)(x1, b.x1); y1 = (std::max)(y1, b.y1);
            }
            const float W = static_cast<float>(desc.Width), H = static_cast<float>(desc.Height);
            box.left = static_cast<LONG>(std::clamp(std::floor(x0 * W) - 2.0f, 0.0f, W));
            box.top = static_cast<LONG>(std::clamp(std::floor(y0 * H) - 2.0f, 0.0f, H));
            box.right = static_cast<LONG>(std::clamp(std::ceil(x1 * W) + 2.0f, 0.0f, W));
            box.bottom = static_cast<LONG>(std::clamp(std::ceil(y1 * H) + 2.0f, 0.0f, H));
        }
        auto empty = [](const RECT& r) { return r.right <= r.left || r.bottom <= r.top; };
        if (g_echo_valid) {
            const int cur = g_echo_cur, prev = cur ^ 1;
            // the update covers this frame's box and what the target held from two frames ago (cleared there); the
            // apply this frame's box and the soft edge round it (the 5 x 5 taps 2 px apart and the rim's 2 px)
            RECT upd = box;
            if (empty(upd)) upd = g_echo_written[cur];
            else if (!empty(g_echo_written[cur])) {
                upd.left = (std::min)(upd.left, g_echo_written[cur].left);
                upd.top = (std::min)(upd.top, g_echo_written[cur].top);
                upd.right = (std::max)(upd.right, g_echo_written[cur].right);
                upd.bottom = (std::max)(upd.bottom, g_echo_written[cur].bottom);
            }
            g_echo_written[cur] = box;
            RECT app = { (std::max)(box.left - 8L, 0L), (std::max)(box.top - 8L, 0L),
                         (std::min)(box.right + 8L, static_cast<LONG>(desc.Width)), (std::min)(box.bottom + 8L, static_cast<LONG>(desc.Height)) };
            const float c22[4] = { std::pow(0.05f, 1.0f / len), 0.0f, 4000.0f, streak.opacity };   // no outline
            const float c23[4] = { streak.rgb[0], streak.rgb[1], streak.rgb[2], 1.0f };                // all fill
            const float c28[4] = { n > 0 ? 1.0f : 0.0f, 0, 0, 0 };
            dev->SetPixelShaderConstantF(29, ids, streak::kMaxIds);
            dev->SetPixelShaderConstantF(12, inv_vp, 4);
            dev->SetPixelShaderConstantF(22, c22, 1);
            dev->SetPixelShaderConstantF(23, c23, 1);
            dev->SetPixelShaderConstantF(24, g_echo_prev_vp, 4);
            dev->SetPixelShaderConstantF(28, c28, 1);
            IDirect3DSurface9* s = nullptr;
            g_echo[cur]->GetSurfaceLevel(0, &s);
            dev->SetRenderTarget(0, s);
            release(s);
            dev->SetDepthStencilSurface(nullptr);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
            set_point_clamp(dev, 5, g_echo[prev]);
            dev->SetPixelShader(g_ps_echo_update);
            dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
            if (!empty(upd)) {
                dev->SetScissorRect(&upd);
                draw_fullscreen(dev, desc.Width, desc.Height);
            }

            prof::mark(dev, "pfx streak update");
            dev->SetRenderTarget(0, scene);
            set_point_clamp(dev, 5, g_echo[cur]);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
            dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);   // the glow colour over the scene at the streak's opacity
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
            dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
            dev->SetPixelShader(g_ps_echo_apply);
            if (!empty(box)) {
                dev->SetScissorRect(&app);
                draw_fullscreen(dev, desc.Width, desc.Height);
            }
            dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
            dev->SetTexture(5, nullptr);
            dev->SetTexture(4, nullptr);
            // (the passes below multiply: their blend back)
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
            g_echo_cur = prev;
        } else {   // the first frame (or after a reset): no echoes yet
            g_echo_boxes.clear();
            g_echo_written[0] = g_echo_written[1] = RECT{};
            for (IDirect3DTexture9* t : g_echo) {
                IDirect3DSurface9* s = nullptr;
                t->GetSurfaceLevel(0, &s);
                dev->ColorFill(s, nullptr, D3DCOLOR_ARGB(0, 0, 0, 0));
                release(s);
            }
        }
        std::memcpy(g_echo_prev_vp, vp, sizeof vp);   // this frame's view-projection for the next
        g_echo_valid = true;
        ++g_echo_frame;
    } else {
        g_echo_valid = false;
    }

    prof::mark(dev, "pfx streak");
    // 3: ink lines, multiplied onto the scene (part of the cel look: only with cel shading on)
    if (outlines_on()) {
        dev->SetRenderTarget(0, scene);
        dev->SetDepthStencilSurface(nullptr);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
        dev->SetPixelShader(g_ps_outline);
        draw_fullscreen(dev, desc.Width, desc.Height);
    }

    prof::mark(dev, "pfx outlines");
    // the selected object's outline (its ID in the depth texture's blue byte), alpha blended
    const uint8_t sel_id = settings.highlight ? tags::id_of(selection::unit()) : 0;
    if (sel_id) {
        const float c10[4] = { sel_id / 255.0f, (std::max)(1.0f, 2.0f * fh / 1080.0f), 0.0f, 0.0f };
        const float c11[4] = { settings.highlight_color[0], settings.highlight_color[1], settings.highlight_color[2], 1.0f };
        dev->SetPixelShaderConstantF(10, c10, 1);
        dev->SetPixelShaderConstantF(11, c11, 1);
        dev->SetRenderTarget(0, scene);
        dev->SetDepthStencilSurface(nullptr);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
        dev->SetPixelShader(g_ps_highlight);
        draw_fullscreen(dev, desc.Width, desc.Height);
    }

    prof::mark(dev, "pfx highlight");
    // anti-aliasing, last: the scene (with everything above) copied out, FXAA'd back over it
    if (settings.aa) {
        D3DSURFACE_DESC sd;
        IDirect3DSurface9* copy = nullptr;
        if (SUCCEEDED(scene->GetDesc(&sd)) && ensure_scene_copy(dev, sd) &&
            SUCCEEDED(g_scene_copy->GetSurfaceLevel(0, &copy)) &&
            SUCCEEDED(dev->StretchRect(scene, nullptr, copy, nullptr, D3DTEXF_NONE))) {
            dev->SetRenderTarget(0, scene);
            dev->SetDepthStencilSurface(nullptr);
            dev->SetTexture(2, g_scene_copy);
            dev->SetSamplerState(2, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(2, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(2, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            dev->SetSamplerState(2, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(2, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(2, D3DSAMP_SRGBTEXTURE, FALSE);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
            dev->SetPixelShader(g_ps_fxaa);
            draw_fullscreen(dev, sd.Width, sd.Height);
            dev->SetTexture(2, nullptr);
        }
        release(copy);
    }

    prof::mark(dev, "pfx fxaa");
    // back as the game had it (SetRenderTarget resets the viewport, so the state block goes last)
    dev->SetTexture(1, nullptr);
    dev->SetRenderTarget(0, scene);
    dev->SetDepthStencilSurface(scene_depth);
    g_state->Apply();
    release(ao_surface);
    release(scene_depth);
    release(scene);
    ++g_frames;
    g_diag.stage = 0;
    g_last_w = static_cast<int>(desc.Width);
    g_last_h = static_cast<int>(desc.Height);
}

// 0x8F4460, 11 bytes replaced: `mov ecx, [esp+0BCh]` (the tag array) / `mov eax, [esp+60h]` (the tag index); the tags
// are {command, key} pairs sorted by key: bits 29-31 the view, 24-28 the sub-scene (0x1F = the main scene), 20-23 the
// pass, 0-19 priority / depth (Vibed\Shadows\README.md). The loop's back-edge (0x8F5EBD) jumps here, so every tag passes.
uintptr_t jmp_ret_tag = 0;
uintptr_t kTagContinue = 0x8F5EAB;   // dispatchCommands: ++index, back to 0x8F4460 while tags remain

// returns non-zero to skip the tag (the RTX Remix bridge's filtering): the detour then jumps to the loop's continue
bool           g_opaque_end = false;    // the main scene's opaque part is complete (this dispatch)

// Where the effects on the opaque scene (AO, contact shadows, GI, outlines, FXAA, grass) go: the main scene's first tag
// of TRANSPARENT or later, or before it the first render target command (op 5) in OVERLAP, i.e. a room's mPass 2 filter
// (fog): what goes on after that filter is painted over the fog (snow base 960: black AO in corners white with fog, the
// user 2026-12-29). OVERLAP's models (decals) don't end it: they need the AO on them. No stock room has such a filter.
bool ends_opaque(uint32_t command, uint32_t key) {
    if (((key >> 24) & 0x1F) != kMainScene) return false;
    const uint32_t pass = (key >> 20) & 0xF;
    return pass >= kPassTransparent || (pass == kPassOverlap && command && at<uint32_t>(command, 0) == 5);
}

int __stdcall on_tag(const uint32_t* list, uint32_t index, uint32_t count) {
    if (index == 0) {
        g_done = false;
        g_opaque_done = false;
        g_opaque_end = false;
        ++g_diag.dispatches;
        if (g_diag.capture == 3) g_diag.capture = 2;
        if (g_diag.capture == 1) { g_diag.capture = 3; g_diag.nseq = 0; g_diag.count = count; }
        tags::on_dispatch_start();
        g_solid_seen = false;
        g_captured = false;
        g_prof_main = g_prof_post = g_prof_filter = false;
        if (const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance)) prof::begin(at<IDirect3DDevice9*>(render, kDevice));
    }
    if (!g_opaque_end) g_opaque_end = ends_opaque(list[index * 2], list[index * 2 + 1]);
    if (prof::g_state > 0) {
        const uint32_t k = list[index * 2 + 1];
        const bool main_scene = ((k >> 24) & 0x1F) == kMainScene;
        const uint32_t pass = (k >> 20) & 0xF;
        const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance);
        IDirect3DDevice9* dev = render ? at<IDirect3DDevice9*>(render, kDevice) : nullptr;
        if (main_scene && pass >= 1 && !g_prof_main) { g_prof_main = true; prof::mark(dev, "sub-scenes"); }
        if (main_scene && g_opaque_end && !g_prof_post) { g_prof_post = true; prof::mark(dev, "main opaque"); }
        if (main_scene && pass >= 9 && !g_prof_filter) { g_prof_filter = true; prof::mark(dev, "transparent+effects"); }
        if (main_scene && pass >= 10) prof::end(dev, "tonemap (filters)");   // (the HUD after it isn't timed)
    }
    // reflections and GI: the main scene's view-projection at its first solid tag (the vertex constants still hold its
    // depth pass's), the window the PBR materials trace in, and last frame's picture at its first FILTER tag
    {
        const uint32_t k = list[index * 2 + 1];
        const uint32_t sub = (k >> 24) & 0x1F, pass = (k >> 20) & 0xF;
        const bool main_scene = sub == kMainScene;
        const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance);
        IDirect3DDevice9* dev = render ? at<IDirect3DDevice9*>(render, kDevice) : nullptr;
        const bool want = (settings.ssr || settings.gi) && !remix::settings.on && dev;
        if (g_ssr_window && (index == 0 || !main_scene || pass >= 9)) {
            g_ssr_window = false;
            if (dev) {
                const float off[4] = {};
                dev->SetPixelShaderConstantF(198, off, 1);
                dev->SetTexture(11, nullptr);
                dev->SetTexture(12, nullptr);
            }
        }
        // The view-projection: the vertex constants c0-c3 once a main-scene solid draw has set them (at its first tag they
        // still hold the depth pass's, which isn't the view-projection: the second tag on), and again where the opaque
        // passes end (what the streak and temporal AO read). Until then the PBR materials trace with last frame's.
        const bool solid_range = want && main_scene && pass >= 2 && pass < 9;
        if (solid_range && g_solid_seen && (!g_vp_fresh || (g_opaque_end && !g_vp_final))) {
            float m[16];
            if (SUCCEEDED(dev->GetVertexShaderConstantF(0, m, 4)) && (m[12] != 0.0f || m[13] != 0.0f || m[14] != 0.0f)) {
                std::memcpy(g_solid_vp, m, sizeof m);
                g_solid_vp_ok = g_vp_fresh = true;
                g_vp_final = g_opaque_end;
                if (settings.ssr) dev->SetPixelShaderConstantF(190, g_solid_vp, 4);   // (a PBR shader may be bound already)
            }
        }
        if (solid_range && !g_solid_seen) {
            g_solid_seen = true;
            g_ssr_window = true;
            if (g_ssr_old < 0) g_ssr_old = test_switch("DMC4_SSR_OLD") ? 1 : 0;
            g_pyr_valid = false;
            if (settings.ssr && !g_ssr_old) build_pyramid(dev);
            g_vp_fresh = g_vp_final = false;
            if (const uintptr_t camera = *reinterpret_cast<uintptr_t*>(kCameraInstance)) {
                const MtMatrix& P = reinterpret_cast<const sCamera*>(camera)->viewports[0].mProjMat;
                g_proj3[0] = P.m3.z;
                g_proj3[1] = P.m4.z;
                g_proj3[2] = P.m3.w;
            }
        }
        if (want && main_scene && pass >= 9 && !g_captured) {
            g_captured = true;
            capture_scene(dev);
        }
        if (!want) g_prev_valid = false;
    }
    // object IDs: before each depth-pass command (any view), c220 = the ID of the model that made it
    if (tags::enabled) {
        const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance);
        if (render) {
            if (((list[index * 2 + 1] >> 20) & 0xF) == 1) tags::on_depth_tag(at<void*>(render, kDevice), list[index * 2]);
            else tags::on_other_tag(at<void*>(render, kDevice));
        }
    }
    if (g_diag.capture == 3 && g_diag.nseq < 64) {
        const uint32_t k = list[index * 2 + 1] >> 20;
        if (g_diag.nseq == 0 || (g_diag.seq[g_diag.nseq - 1] & 0xFFF) != k) g_diag.seq[g_diag.nseq++] = (index << 12) | k;
    }
    ++g_diag.tags;
    // the grass: here, or inside draw_post after the effects it stays out of
    const auto grass_now = [&] {
        const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance);
        if (IDirect3DDevice9* dev = render ? at<IDirect3DDevice9*>(render, kDevice) : nullptr) run_opaque_callbacks(dev);
    };
    const bool after_ao = (settings.ao || settings.contact || settings.gi) && !remix::settings.on && !g_done;
    if (!after_ao && g_opaque_end && ((list[index * 2 + 1] >> 24) & 0x1F) == kMainScene) grass_now();
    if (remix::settings.on) {
        const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance);
        if (render && remix::on_tag(at<void*>(render, kDevice), list, index, count)) return 1;
    }
    if (g_done || !(settings.ao || outlines_on() || settings.contact || settings.aa || highlight_on() || g_streak.on || g_pick_pending ||
                    settings.gi))
        return 0;
    const uint32_t key = list[index * 2 + 1];
    if (((key >> 24) & 0x1F) == kMainScene) {
        ++g_diag.main_tags;
        g_diag.max_pass_main = (std::max)(g_diag.max_pass_main, (key >> 20) & 0xF);
    }
    if (((key >> 24) & 0x1F) != kMainScene || !g_opaque_end) return 0;
    g_done = true;
    ++g_diag.triggers;
    g_diag.last_key = key;
    draw_post();
    grass_now();   // (when draw_post stopped early)
    return 0;
}

// A stock filter unit with mPass 2 (OVERLAP: after the solid scene, before see-through things and effects), from a room's
// .sdl: its render target command (op 5: record +4 = 0 the scene's own target, +0x20 = -1 no depth) sets the depth surface
// to none, and nothing binds it again before the effects, which would then show through walls. The filters draw with the
// depth test and write off, so the scene's depth simply stays bound. No stock room uses that pass.
// 0x8F5AC8, 10 bytes: mov eax, [esi] (the device) / mov ecx, [eax+9Ch] (SetDepthStencilSurface) / push 0
std::unique_ptr<FunctionHook> hook_filter_depth;
uintptr_t jmp_ret_filter_depth = 0;
uintptr_t kDepthSet = 0x8F5AD5;       // past the call
naked void detour_filter_depth() {
    _asm {
        cmp dword ptr [ebx + 4], 0
        jne unbind
        mov ecx, [esp + 0xBC]               // the tags, as detour_tag
        mov eax, [esp + 0x60]
        mov eax, [ecx + eax * 8 + 4]        // the key
        and eax, 0x1FF00000                 // the sub-scene and the pass
        cmp eax, 0x1F500000                 // the main scene, OVERLAP
        jne unbind
        jmp dword ptr [kDepthSet]
    unbind:
        mov eax, [esi]
        mov ecx, [eax + 0x9C]
        push 0
        jmp dword ptr [jmp_ret_filter_depth]
    }
}

naked void detour_tag() {
    _asm {
        mov ecx, [esp + 0xBC]
        mov eax, [esp + 0x60]
        pushad
        push dword ptr [esp + 0x84 + 0x20]  // the tag count (var_11B4; pushad moved esp by 0x20)
        push eax
        push ecx
        call on_tag                 // __stdcall: pops its arguments
        test eax, eax
        jnz skip
        popad
        jmp dword ptr [jmp_ret_tag]
    skip:
        popad
        jmp dword ptr [kTagContinue]  // the loop's index increment (0x8F5EAB)
    }
}

// uShadow +0x40 mInfiniteLightDir. The unit may have just gone with its room (Shadows lists units for a few seconds after
// their last move), so the read is guarded.
void read_sun(uintptr_t unit, float* d) {
    __try {
        const float* p = reinterpret_cast<const float*>(unit + 0x40);
        d[0] = p[0];
        d[1] = p[1];
        d[2] = p[2];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool g_hooked = false;
const bool g_listed = shader_file::add({ "Post effects (AO, outlines)", kSourcePath, kEmbedded, [] { g_want_compile = true; }, 3 });

} // namespace

Status status() {
    Status s;
    s.hooked = g_hooked;
    s.frames = g_frames;
    s.width = g_last_w;
    s.height = g_last_h;
    std::lock_guard lock(g_mutex);
    s.compiled = !g_code_ao.empty();
    s.from_file = g_from_file;
    s.error = g_error;
    return s;
}

namespace {
// queues a depth sample (nullptr when one is already waiting)
std::shared_ptr<PickRequest> queue_pick(int x, int y) {
    auto req = std::make_shared<PickRequest>();
    req->x = x;
    req->y = y;
    req->future = req->done.get_future().share();
    std::lock_guard lock(g_pick_mutex);
    if (g_pick) return nullptr;
    g_pick = req;
    g_pick_pending = true;
    return req;
}
} // namespace

void add_opaque_callback(OpaqueCallback fn) {
    if (fn && g_opaque_count < 4) g_opaque[g_opaque_count++] = fn;
}

std::shared_future<DepthSample> request_sample(int x, int y) {
    const std::shared_ptr<PickRequest> req = queue_pick(x, y);
    return req ? req->future : std::shared_future<DepthSample>();
}

DepthSample sample_world(int x, int y, int timeout_ms) {
    const std::shared_ptr<PickRequest> req = queue_pick(x, y);
    if (!req) {
        DepthSample s;
        s.error = "busy: another pick is waiting";
        return s;
    }
    if (req->future.wait_for(std::chrono::milliseconds(timeout_ms)) != std::future_status::ready) {
        std::lock_guard lock(g_pick_mutex);
        if (g_pick == req) {
            g_pick.reset();
            g_pick_pending = false;
        }
        DepthSample s;
        s.error = "no frame drew the main scene in time (loading, a menu over it, or minimised)";
        return s;
    }
    return req->future.get();
}

} // namespace post_fx

using namespace post_fx;

std::optional<std::string> PostFX::on_initialize() {
    g_hooked = install_hook_absolute(0x8F4460, hook_tag, &detour_tag, &jmp_ret_tag, 11);
    if (!g_hooked) spdlog::error("PostFX: failed to hook sRender::dispatchCommands' tag loop (0x8F4460)");
    if (!install_hook_absolute(0x8F5AC8, hook_filter_depth, &detour_filter_depth, &jmp_ret_filter_depth, 10))
        spdlog::error("PostFX: failed to hook the filters' render target command (0x8F5AC8)");
    if (!install_hook_absolute(remix::kTexLoop, hook_tex, remix::tex_detour(), &remix::jmp_ret_tex, 10))
        spdlog::error("PostFX: failed to hook sRender::dispatchCommands' texture loop (0x8F545E)");
    if (!install_hook_absolute(remix::kShaderCreate, remix::shader_hook(), remix::shader_detour(), &remix::jmp_ret_shader, 7))
        spdlog::error("PostFX: failed to hook sRender::dispatchCommands' shader creation (0x8F49BC)");
    if (!install_hook_absolute(remix::kVsArrays, remix::vsarr_hook(), remix::vsarr_detour(), &remix::jmp_ret_vsarr, 10))
        spdlog::error("PostFX: failed to hook sRender::dispatchCommands' vertex shader arrays (0x8F5380)");
    if (!install_hook_absolute(remix::kVsDescs, remix::vsdesc_hook(), remix::vsdesc_detour(), &remix::jmp_ret_vsdesc, 10))
        spdlog::error("PostFX: failed to hook sRender::dispatchCommands' vertex shader descriptors (0x8F53E5)");
    if (!install_hook_absolute(remix::kDrawIndexed, remix::draw_hook(), remix::draw_detour(), &remix::jmp_ret_draw, 7))
        spdlog::error("PostFX: failed to hook sRender::dispatchCommands' indexed draw (0x8F574E)");
    if (!install_hook_absolute(remix::kDrawPrim, remix::drawprim_hook(), remix::drawprim_detour(), &remix::jmp_ret_drawprim, 7))
        spdlog::error("PostFX: failed to hook sRender::dispatchCommands' DrawPrimitive (0x8F5726)");
    if (!install_hook_absolute(remix::kCullAndLod, remix::cull_hook(), remix::cull_detour(), &remix::jmp_ret_cull, 6))
        spdlog::error("PostFX: failed to hook uModel::frustumCullAndLOD (0x9EDBB0)");
    cel::init();
    tags::init();
    water_ssr::init();
    return Mod::on_initialize();
}

void PostFX::on_frame(fmilliseconds& dt) {
    if ((settings.ao || outlines_on() || settings.contact || settings.aa || g_streak.on || settings.gi) && g_want_compile &&
        !g_compiling)
        start_compile();
    // the sun for contact shadows: the stage's shadow light (uShadow mInfiniteLightDir +0x40), straight down without one
    {
        const shadows::Status sh = shadows::status();
        float d[3] = { 0.0f, -1.0f, 0.0f };
        if (sh.units > 0 && sh.unit[0].unit) read_sun(sh.unit[0].unit, d);
        const float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (l > 1e-6f) for (int i = 0; i < 3; ++i) g_sun[i] = d[i] / l;
        remix::set_sun(g_sun);
    }
    cel::update();
    tex_filter::update();
    water_ssr::update(settings.ssr, !remix::settings.on);
    tags::enabled = true;   // object IDs are cheap (a lookup per depth-pass command): always on, for pick
    tags::update();
}

void PostFX::on_reset() { release_device_objects(); remix::on_reset(); }

static void draw_outline_gui();
static void draw_gi_gui();

static void draw_contact_gui() {
    ImGui::Checkbox(_("Contact shadows"), &settings.contact);
    ImGui::SameLine();
    Mod::help_marker(_("Small, sharp shadows where things meet (feet on the floor, a chin over the collar, coat folds), toward "
                       "the stage's sun, where the stage's shadow map is too coarse to show them."));
    if (!settings.contact) return;
    ImGui::Indent(Mod::lineIndent);
    ImGui::PushID("PostFX_Contact");
    ImGui::SliderFloat(_("Length"), &settings.contact_length, 5.0f, 150.0f, "%.0f cm");
    ImGui::SameLine();
    Mod::help_marker(_("How far from a surface an object still casts one."));
    ImGui::SliderFloat(_("Darkness"), &settings.contact_darkness, 0.0f, 1.0f, "%.2f");
    ImGui::PopID();
    ImGui::Unindent(Mod::lineIndent);
}

void PostFX::on_gui_frame(int display) {
    if (display == DISPLAY_SYSTEM_B) {
        ImGui::Checkbox(_("Anti-aliasing (FXAA)"), &settings.aa);
        ImGui::SameLine();
        help_marker(_("Smooths jagged edges on models, the stage and outlines. Runs before effects and the HUD, so those stay "
                      "as sharp as they were."));
        if (settings.aa) {
            ImGui::Indent(lineIndent);
            ImGui::SliderFloat(_("Softness"), &settings.aa_softness, 0.0f, 1.0f, "%.2f");
            ImGui::SameLine();
            help_marker(_("How much fine detail inside surfaces is smoothed too (0 = only edges, sharpest)."));
            ImGui::Unindent(lineIndent);
        }
        ImGui::Checkbox(_("Outline the picked object"), &settings.highlight);
        ImGui::SameLine();
        help_marker(_("An outline around the object picked (photo mode, the debug server's pick): every model draws its "
                      "own ID into the frame's depth, so the outline follows its exact shape."));
        if (settings.highlight) {
            ImGui::Indent(lineIndent);
            ImGui::ColorEdit3(_("Outline colour"), settings.highlight_color);
            if (selection::unit() && ImGui::Button(_("Clear the pick"))) selection::clear();
            ImGui::Unindent(lineIndent);
        }
        return;
    }
    if (display == DISPLAY_SYSTEM_C) {     // the cel look: cel shading, and outlines with it
        cel::draw_gui();
        if (cel::settings.on) {
            ImGui::Indent(lineIndent);
            draw_outline_gui();
            ImGui::Unindent(lineIndent);
        }
        return;
    }
    if (display != DISPLAY_SYSTEM_A) return;
    tex_filter::draw_gui();
    remix::draw_gui();
    draw_contact_gui();
    draw_gi_gui();
    ImGui::Checkbox(_("Ambient occlusion"), &settings.ao);
    ImGui::SameLine();
    help_marker(_("Darkens creases, corners and the ground around characters, where light from the surroundings can't "
                  "reach. Worked out from the frame's depth every frame, after the solid scene and before effects, so "
                  "glows and particles aren't darkened."));
    if (!settings.ao) return;
    ImGui::Indent(lineIndent);
    ImGui::PushID("PostFX_AO");
    ImGui::SliderFloat(_("Strength"), &settings.ao_strength, 0.0f, 8.0f, "%.1f");
    ImGui::SameLine();
    help_marker(_("How dark fully hidden corners get. 0 = off."));
    ImGui::SliderFloat(_("Radius"), &settings.ao_radius, 10.0f, 300.0f, "%.0f cm");
    ImGui::SameLine();
    help_marker(_("How far away a surface still shades another: small = only tight creases, large = broad shading under "
                  "and around objects."));
    ImGui::Checkbox(_("Steady over time"), &settings.ao_temporal);
    ImGui::SameLine();
    help_marker(_("Each frame's occlusion is blended with the last frame's at the same spot (moved with the camera), and the "
                  "samples turn every frame: smoother shading that doesn't crawl as the camera moves. Where something else "
                  "was there last frame (a character moving, an edge uncovered) only the new frame counts."));
    const Status st = status();
    if (!st.hooked)
        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), _("Not hooked (see the log)."));
    else if (!st.error.empty())
        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", st.error.c_str());
    else if (!st.compiled)
        ImGui::TextDisabled(_("Compiling..."));
    else
        ImGui::TextDisabled(_("Drawn in %d frames (%d x %d)%s"), st.frames, st.width, st.height,
                            st.from_file ? _(", from the shader file") : "");
    ImGui::PopID();
    ImGui::Unindent(lineIndent);
}

void post_fx::ssr::on_bind(IDirect3DDevice9* dev) {
    float c198[4] = {};
    if (g_ssr_window && settings.ssr && g_prev_valid && g_solid_vp_ok && g_prev_scene) {
        const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance);
        const uintptr_t depth_obj = render ? at<uintptr_t>(render, kDepthTexture) : 0;
        IDirect3DTexture9* depth = depth_obj ? at<IDirect3DTexture9*>(depth_obj, kTexD3D) : nullptr;
        const bool pyramid = !g_ssr_old && g_pyr_valid && g_pyr;
        if (depth && g_proj3[1] != 0.0f && (pyramid || g_ssr_old > 0)) {
            if (pyramid) {
                set_point_clamp(dev, 11, g_pyr);
                dev->SetSamplerState(11, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
                dev->SetSamplerState(11, D3DSAMP_MAXMIPLEVEL, 0);
            } else {
                set_point_clamp(dev, 11, depth);
            }
            const float c189[4] = { static_cast<float>(g_pyr_w), static_cast<float>(g_pyr_h),
                                    static_cast<float>((std::max)(g_pyr_levels - 1, 0)), pyramid ? 1.0f : 0.0f };
            dev->SetPixelShaderConstantF(189, c189, 1);
            set_linear_clamp(dev, 12, g_prev_scene, g_prev_levels > 1);
            dev->SetPixelShaderConstantF(190, g_solid_vp, 4);
            dev->SetPixelShaderConstantF(194, g_prev_scene_vp, 4);
            const float c199[4] = { g_proj3[0], g_proj3[1], g_proj3[2], static_cast<float>((std::min)(g_prev_levels - 1, 6)) };
            dev->SetPixelShaderConstantF(199, c199, 1);
            c198[0] = 1.0f;
            c198[1] = settings.ssr_strength;
            c198[2] = 40.0f;      // cm: how far behind the depth a step still counts as a hit
            c198[3] = 2500.0f;    // cm: the ray's reach
        }
    }
    dev->SetPixelShaderConstantF(198, c198, 1);
}

static void draw_gi_gui() {
    ImGui::Checkbox(_("Screen-space reflections"), &settings.ssr);
    ImGui::SameLine();
    Mod::help_marker(_("PBR materials reflect what's on screen (the stage, characters, effects) instead of only the blurry "
                       "surroundings: each pixel follows its reflection through the frame's depth and takes the colour from "
                       "the last frame. Where the ray finds nothing on screen, the material's usual reflection stays."));
    if (settings.ssr) {
        ImGui::Indent(Mod::lineIndent);
        ImGui::PushID("PostFX_SSR");
        ImGui::SliderFloat(_("Strength"), &settings.ssr_strength, 0.0f, 1.0f, "%.2f");
        ImGui::SameLine();
        Mod::help_marker(_("How much a found reflection replaces the material's usual one."));
        const water_ssr::Status ws = water_ssr::status();
        if (!ws.found) ImGui::TextDisabled(_("Water: %s"), ws.waiting.c_str());
        else ImGui::TextDisabled(_("Water: %d of %d surface shaders reflect the scene%s%s"), ws.replaced, ws.targets,
                                 ws.compiling ? ", compiling..." : "", ws.from_file ? " (from nativePC)" : "");
        if (ws.failed) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), _("Water: %d failed: %s"), ws.failed, ws.error.c_str());
        ImGui::PopID();
        ImGui::Unindent(Mod::lineIndent);
    }
    ImGui::Checkbox(_("Bounce light (GI)"), &settings.gi);
    ImGui::SameLine();
    Mod::help_marker(_("Surfaces light each other with their own colour: a lit floor brightens a character's underside, a red "
                       "wall tints what's beside it, fire and glows light their surroundings. Gathered from the last frame's "
                       "picture around each pixel and steadied over frames; only what's on screen counts."));
    if (!settings.gi) return;
    ImGui::Indent(Mod::lineIndent);
    ImGui::PushID("PostFX_GI");
    ImGui::SliderFloat(_("Strength"), &settings.gi_strength, 0.0f, 3.0f, "%.2f");
    ImGui::SliderFloat(_("Radius"), &settings.gi_radius, 50.0f, 600.0f, "%.0f cm");
    ImGui::SameLine();
    Mod::help_marker(_("How far apart surfaces still light each other."));
    ImGui::Checkbox(_("Show the bounce alone"), &settings.gi_view);
    ImGui::PopID();
    ImGui::Unindent(Mod::lineIndent);
}

void post_fx::streak::set(bool on, float opacity, float length_frames, const float rgb[3], bool cycle, float hue) {
    StreakSettings s;
    s.on = on;
    s.opacity = opacity;
    s.cycle = cycle;
    s.hue = hue;
    s.length = length_frames;
    std::memcpy(s.rgb, rgb, sizeof s.rgb);
    g_streak = s;
    if (on && g_want_compile && !g_compiling) start_compile();
}

void post_fx::streak::emit(int player_index, const uint8_t* ids, int n, const float pos[3], const float prev_pos[3],
                           const float* joints, int joint_count) {
    if (player_index < 0 || player_index > 3) return;
    std::lock_guard lock(g_streak_mutex);
    for (int k = 0; k < kMaxJoints; ++k) {
        const bool used = joints && k < joint_count;
        for (int c = 0; c < 3; ++c) g_streak_joints[player_index][k][c] = used ? joints[k * 3 + c] : 0.0f;
        g_streak_joints[player_index][k][3] = used ? 1.0f : 0.0f;
    }
    for (int k = 0; k < kMaxIds; ++k) g_streak_ids[player_index][k] = (ids && k < n) ? ids[k] : 0;
    if (pos && prev_pos) {
        std::memcpy(g_streak_pos[player_index][0], pos, sizeof(float) * 3);
        std::memcpy(g_streak_pos[player_index][1], prev_pos, sizeof(float) * 3);
    } else {
        std::memset(g_streak_pos[player_index], 0, sizeof g_streak_pos[player_index]);
    }
}

static void draw_outline_gui() {
    ImGui::Checkbox(_("Outlines"), &settings.outline);
    ImGui::SameLine();
    Mod::help_marker(_("Ink lines around objects and along their edges, part of the cel look (they show while cel shading is "
                       "on). Found from the frame's depth after the solid scene, so effects and glows draw over them."));
    if (!settings.outline) return;
    ImGui::Indent(Mod::lineIndent);
    ImGui::PushID("PostFX_Outline");
    ImGui::SliderFloat(_("Width"), &settings.outline_width, 0.5f, 4.0f, "%.1f px");
    ImGui::SameLine();
    Mod::help_marker(_("Line width at 1080p (wider screens scale it up)."));
    ImGui::SliderFloat(_("Detail"), &settings.outline_detail, 0.0f, 1.0f, "%.2f");
    ImGui::SameLine();
    Mod::help_marker(_("0 = only outer silhouettes, 1 = also every fold and corner inside an object."));
    ImGui::SliderFloat(_("Opacity"), &settings.outline_opacity, 0.0f, 1.0f, "%.2f");
    ImGui::ColorEdit3(_("Colour"), settings.outline_color);
    ImGui::SameLine();
    Mod::help_marker(_("The lines multiply the picture: black = ink, a colour tints the edges."));
    ImGui::SliderFloat(_("Distance"), &settings.outline_distance, 5.0f, 100.0f, "%.0f m");
    ImGui::SameLine();
    Mod::help_marker(_("Lines fade out toward this distance, so far-off detail doesn't turn into noise."));
    ImGui::PopID();
    ImGui::Unindent(Mod::lineIndent);
}

static post_fx::Settings cfg_settings;   // what the cfg says (DMC4_NO_GFX)

void PostFX::on_config_load(const utility::Config& cfg) {
    const Settings d;
    settings.ao = cfg.get<bool>("postfx_ao").value_or(d.ao);
    settings.ao_strength = std::clamp(cfg.get<float>("postfx_ao_strength").value_or(d.ao_strength), 0.0f, 8.0f);
    settings.ao_radius = std::clamp(cfg.get<float>("postfx_ao_radius").value_or(d.ao_radius), 10.0f, 300.0f);
    settings.ao_temporal = cfg.get<bool>("postfx_ao_temporal").value_or(d.ao_temporal);
    cel::load(cfg);
    tex_filter::load(cfg);
    remix::load(cfg);
    settings.contact = cfg.get<bool>("postfx_contact").value_or(d.contact);
    settings.ssr = cfg.get<bool>("postfx_ssr").value_or(d.ssr);
    settings.ssr_strength = std::clamp(cfg.get<float>("postfx_ssr_strength").value_or(d.ssr_strength), 0.0f, 1.0f);
    settings.gi = cfg.get<bool>("postfx_gi").value_or(d.gi);
    settings.gi_strength = std::clamp(cfg.get<float>("postfx_gi_strength").value_or(d.gi_strength), 0.0f, 3.0f);
    settings.gi_radius = std::clamp(cfg.get<float>("postfx_gi_radius").value_or(d.gi_radius), 50.0f, 600.0f);
    settings.aa = cfg.get<bool>("postfx_aa").value_or(d.aa);
    settings.highlight = cfg.get<bool>("postfx_highlight").value_or(d.highlight);
    settings.aa_softness = std::clamp(cfg.get<float>("postfx_aa_softness").value_or(d.aa_softness), 0.0f, 1.0f);
    settings.contact_length = std::clamp(cfg.get<float>("postfx_contact_length").value_or(d.contact_length), 5.0f, 150.0f);
    settings.contact_darkness = std::clamp(cfg.get<float>("postfx_contact_darkness").value_or(d.contact_darkness), 0.0f, 1.0f);
    settings.outline = cfg.get<bool>("postfx_outline").value_or(d.outline);
    settings.outline_width = std::clamp(cfg.get<float>("postfx_outline_width").value_or(d.outline_width), 0.5f, 4.0f);
    settings.outline_detail = std::clamp(cfg.get<float>("postfx_outline_detail").value_or(d.outline_detail), 0.0f, 1.0f);
    settings.outline_opacity = std::clamp(cfg.get<float>("postfx_outline_opacity").value_or(d.outline_opacity), 0.0f, 1.0f);
    settings.outline_distance = std::clamp(cfg.get<float>("postfx_outline_distance").value_or(d.outline_distance), 5.0f, 100.0f);
    settings.outline_color[0] = std::clamp(cfg.get<float>("postfx_outline_r").value_or(d.outline_color[0]), 0.0f, 1.0f);
    settings.outline_color[1] = std::clamp(cfg.get<float>("postfx_outline_g").value_or(d.outline_color[1]), 0.0f, 1.0f);
    settings.outline_color[2] = std::clamp(cfg.get<float>("postfx_outline_b").value_or(d.outline_color[2]), 0.0f, 1.0f);
    cfg_settings = settings;
    if (test_switch("DMC4_NO_GFX")) {   // test runs (netplay soak, frame-rate checks): the passes off, the cfg keeps its values
        settings.ao = settings.contact = settings.aa = settings.outline = settings.ssr = settings.gi = false;
    }
    if (test_switch("DMC4_GI")) settings.gi = true;            // test runs: bounce light on (the cfg keeps its value)
    if (test_switch("DMC4_GI_VIEW")) settings.gi = settings.gi_view = true;
}

void PostFX::on_config_save(utility::Config& cfg) {
    post_fx::Settings saved = settings;   // the live ones stay as they are (the render thread reads them)
    if (test_switch("DMC4_NO_GFX")) {
        saved.ao = cfg_settings.ao;
        saved.contact = cfg_settings.contact;
        saved.aa = cfg_settings.aa;
        saved.outline = cfg_settings.outline;
        saved.ssr = cfg_settings.ssr;
        saved.gi = cfg_settings.gi;
    }
    if (test_switch("DMC4_GI") || test_switch("DMC4_GI_VIEW")) { saved.gi = cfg_settings.gi; saved.gi_view = false; }
    cfg.set<bool>("postfx_ao", saved.ao);
    cfg.set<float>("postfx_ao_strength", saved.ao_strength);
    cfg.set<float>("postfx_ao_radius", saved.ao_radius);
    cfg.set<bool>("postfx_ao_temporal", saved.ao_temporal);
    cel::save(cfg);
    tex_filter::save(cfg);
    remix::save(cfg);
    cfg.set<bool>("postfx_contact", saved.contact);
    cfg.set<bool>("postfx_ssr", saved.ssr);
    cfg.set<float>("postfx_ssr_strength", saved.ssr_strength);
    cfg.set<bool>("postfx_gi", saved.gi);
    cfg.set<float>("postfx_gi_strength", saved.gi_strength);
    cfg.set<float>("postfx_gi_radius", saved.gi_radius);
    cfg.set<bool>("postfx_aa", saved.aa);
    cfg.set<bool>("postfx_highlight", saved.highlight);
    cfg.set<float>("postfx_aa_softness", saved.aa_softness);
    cfg.set<float>("postfx_contact_length", saved.contact_length);
    cfg.set<float>("postfx_contact_darkness", saved.contact_darkness);
    cfg.set<bool>("postfx_outline", saved.outline);
    cfg.set<float>("postfx_outline_width", saved.outline_width);
    cfg.set<float>("postfx_outline_detail", saved.outline_detail);
    cfg.set<float>("postfx_outline_opacity", saved.outline_opacity);
    cfg.set<float>("postfx_outline_distance", saved.outline_distance);
    cfg.set<float>("postfx_outline_r", saved.outline_color[0]);
    cfg.set<float>("postfx_outline_g", saved.outline_color[1]);
    cfg.set<float>("postfx_outline_b", saved.outline_color[2]);
}
