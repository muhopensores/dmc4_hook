#include "Grass.hpp"
#include "../postfx/PostFX.hpp"
#include "../shader_file.hpp"
#include "../../ModFramework.hpp"
#include "../../sdk/Devil4.hpp"
#include "../../sdk/sArea.hpp"
#include "../../sdk/Players.hpp"
#include "../../sdk/Cam.hpp"
#include "../../sdk/sUnit.hpp"
#include "../../sdk/cUnit.hpp"
#include "../debug_server/Memory.hpp"
#include "sdk/TestSwitch.hpp"
#include <spdlog/spdlog.h>
#include <d3d9.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <numeric>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

bool Grass::mod_enabled = false;

namespace {

constexpr uintptr_t kRenderInstance = 0x00E552D8;  // sRender::mpInstance
constexpr uintptr_t kCameraInstance = 0x00E552D4;  // sCamera::mpInstance
constexpr uintptr_t kDepthTexture   = 0x1700C;     // sRender: the frame's depth texture (a cTrans texture)
constexpr uintptr_t kTexD3D         = 0x10;        // cTrans texture: IDirect3DTexture9*
constexpr char kSourcePath[] = "nativePC\\shader\\grass\\grass.hlsl";
const char kEmbedded[] =
#include "grass.inc"
    ;

constexpr uint32_t kMagic = 0x00535247;   // "GRS\0"
constexpr uint16_t kVersion = 4048;
constexpr uint32_t kStride = 52;          // SE's GRASS_INPUT with its padding
constexpr uint32_t kMaxBlades = 8190;     // per cluster (SE's limit: 65,520 vertices, 16-bit indices)
// A blade's 8 vertices in the file differ only in vert_no, so the renderer keeps one record a blade and draws the blades
// as instances of an 8-vertex template. The record is the compact one (mUseComp 2, Vibed\Grass\README.md "Compact blade
// format"): s16 x 3 root in its cluster's box, s16 height x 100, u16 facing angle, u8 lean, u8 width x 20, u8 x 4
// color_blend / power / lightmap / ao. Files in SE's GRASS_INPUT (mUseComp 0) are turned into it as they load.
constexpr uint32_t kBladeStride = 16;
constexpr uint8_t  kCompact = 2;          // mUseComp of the compact files
// The blades go to the GPU in pieces of whole clusters, each at most this many bytes, in default-pool buffers: no large
// block and no managed system copy, since a 32-bit game's address space may be nearly full (the plain exe couldn't make
// room 307's whole-material 44 MB buffer; Vibed\Grass\README.md "G0 results").
constexpr uint32_t kPieceBlades = (8u << 20) / kBladeStride;

template <class T> inline T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }
template <class T> void release(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

// tuning (not saved: the look is being worked out; Vibed\Grass\README.md)
struct Tuning {
    float height = 1.0f;          // blade height x
    float width = 1.0f;           // blade width x
    float wind = 0.30f;           // rad
    float wind_dir = 35.0f;       // degrees about up, from game +x
    float wind_speed = 260.0f;    // cm/s: the gusts' travel
    float wavelength = 1100.0f;   // cm between gusts
    float flutter = 0.05f;        // rad
    float flutter_rate = 7.0f;    // rad/s
    float push = 1.6f;            // rad at a character's feet (the bend stops at 1.45: flattened there)
    float push_radius = 90.0f;    // cm
    float lean = 1.0f;            // the blades' own lean x
    float fade_begin = 1400.0f;   // cm
    float fade_end = 2600.0f;     // cm
    float root = 0.82f;           // brightness at the root (x the ground under it)
    float tip = 1.10f;            // at the tip
    float variation = 0.35f;      // per blade (color_blend)
    float tip_tint[3] = { 1.12f, 1.08f, 0.82f };
    float tip_tint_amount = 0.35f;
    bool  scene_colour = true;    // off: the file's colour only
    float hue = 0.6f;             // how far the ground's colour is pulled toward the grass's hue (0 = the ground's own)
    bool  enemies = true;         // enemies push it too
    float min_px = 1.5f;          // the narrowest a blade's root is drawn, in pixels (thinner ones shimmered)
};
Tuning g_tune;

// ---- the file ----

struct Cluster {
    uint32_t base = 0, vcount = 0, icount = 0;
    float lo[3] = {}, hi[3] = {};
    uint32_t piece = 0, first = 0;   // the blade buffer it's in, its first blade there
    float box[8] = {};               // low xyz 0, size xyz 0: what the records' roots are quantised in (VS c10 - c11)
};

// a GRASS_INPUT vertex (52 bytes: pos f3, color_blend, lightmap, cos, sin, vert_no u8 + 3, width, height, power, ao, angle)
// as a compact record, quantised in the cluster's box
void compact(const uint8_t* v, const Cluster& c, uint8_t* o) {
    float f[13];
    std::memcpy(f, v, 28);
    std::memcpy(f + 7, v + 32, 20);
    const auto clamp_round = [](double x, long lo, long hi) { return std::clamp(std::lround(x), lo, hi); };
    int16_t q[4];
    for (int k = 0; k < 3; ++k) {
        const double s = c.box[4 + k] > 0.0f ? (f[k] - c.box[k]) / c.box[4 + k] * 65535.0 : 0.0;
        q[k] = static_cast<int16_t>(clamp_round(s, 0, 65535) - 32768);
    }
    q[3] = static_cast<int16_t>(clamp_round(f[8] * 100.0, 0, 32767));
    std::memcpy(o, q, 8);
    const uint16_t facing = static_cast<uint16_t>(std::lround(std::atan2(f[6], f[5]) / 6.283185307179586 * 65536.0) & 0xFFFF);
    std::memcpy(o + 8, &facing, 2);
    o[10] = static_cast<uint8_t>(clamp_round(f[11] / 3.141592653589793 * 255.0, 0, 255));   // lean
    o[11] = static_cast<uint8_t>(clamp_round(f[7] * 20.0, 0, 255));                          // width
    o[12] = static_cast<uint8_t>(clamp_round(f[3] * 255.0, 0, 255));                         // color_blend
    o[13] = static_cast<uint8_t>(clamp_round(f[9] * 255.0, 0, 255));                         // power
    o[14] = static_cast<uint8_t>(clamp_round(f[4] * 255.0, 0, 255));                         // lightmap
    o[15] = static_cast<uint8_t>(clamp_round(f[10] * 255.0, 0, 255));                        // ao
}
struct GrassFile {
    int room = -1;
    std::string path, error;
    struct Piece {
        uint32_t first = 0, count = 0;   // blades (file order)
        std::vector<uint8_t> blades;     // count x kBladeStride; freed once uploaded
    };
    std::vector<Piece> pieces;
    uint32_t vcount = 0;
    float max_len = 0.0f;
    std::vector<Cluster> clusters;
    float colour_dark[3] = { 0.16f, 0.2f, 0.085f };
    float colour_range[3] = { 0.32f, 0.34f, 0.3f };
};

struct Reader {
    const std::vector<uint8_t>& d;
    size_t pos = 0;
    bool ok = true;
    template <class T> T get() {
        T v{};
        if (pos + sizeof(T) > d.size()) { ok = false; return v; }
        std::memcpy(&v, d.data() + pos, sizeof(T));
        pos += sizeof(T);
        return v;
    }
    void skip(size_t n) { if (pos + n > d.size()) ok = false; else pos += n; }
};

void read_file(GrassFile* f) {
    std::ifstream in(f->path, std::ios::binary);
    if (!in) { f->error = "no file"; return; }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    in.seekg(0, std::ios::beg);
    constexpr size_t kHeader = 25;
    std::vector<uint8_t> head(kHeader);
    if (size < std::streamoff(kHeader) || !in.read(reinterpret_cast<char*>(head.data()), kHeader)) { f->error = "cut short"; return; }
    Reader h{ head };
    const uint32_t magic = h.get<uint32_t>();
    const uint16_t version = h.get<uint16_t>();
    h.skip(2);
    if (magic != kMagic || version != kVersion) { f->error = "not a grass file (GRS version 4048)"; return; }
    const uint8_t comp = h.get<uint8_t>();
    h.get<uint32_t>();                                   // mGrassType
    const uint32_t vcount = h.get<uint32_t>();
    const uint32_t stride = h.get<uint32_t>();
    f->max_len = h.get<float>();
    if (comp != 0 && comp != kCompact) { f->error = "SE's compressed vertices (mUseComp 1) aren't supported"; return; }
    const uint32_t want = comp ? kBladeStride : kStride;
    if (stride != want) { f->error = "stride " + std::to_string(stride) + ", expected " + std::to_string(want); return; }
    if (vcount % 8) { f->error = "the vertex count isn't 8 a blade"; return; }
    const uint64_t vend = kHeader + (comp ? uint64_t(vcount / 8) * kBladeStride : uint64_t(vcount) * stride);
    if (vend > uint64_t(size)) { f->error = "cut short (vertices)"; return; }
    f->vcount = vcount;
    // the clusters and settings (after the vertices), first: they decide the pieces
    const std::streamoff rest = size - std::streamoff(vend);
    std::vector<uint8_t> d(static_cast<size_t>(rest));
    in.seekg(std::streamoff(vend), std::ios::beg);
    if (rest > 0 && !in.read(reinterpret_cast<char*>(d.data()), rest)) { f->error = "can't read it"; return; }
    Reader r{ d };
    const uint32_t nclusters = r.get<uint32_t>();
    for (uint32_t i = 0; i < nclusters && r.ok; ++i) {
        Cluster c;
        c.base = r.get<uint32_t>();
        c.vcount = r.get<uint32_t>();
        c.icount = r.get<uint32_t>();
        float scale[4], offset[4];
        for (float& v : scale) v = r.get<float>();
        for (float& v : offset) v = r.get<float>();
        for (int k = 0; k < 3; ++k) {
            c.lo[k] = offset[k] - f->max_len;
            c.hi[k] = offset[k] + scale[k] + f->max_len;
            c.box[k] = offset[k];
            c.box[4 + k] = scale[k];
        }
        if (c.base % 8 || c.vcount % 8 || c.vcount / 8 > kMaxBlades || c.base + c.vcount > vcount) {
            f->error = "cluster " + std::to_string(i) + " is out of range";
            return;
        }
        f->clusters.push_back(c);
    }
    // setting 0: mColorOffset / mColorScale (the grass colour, offset + scale x color_blend)
    const uint32_t nsettings = r.get<uint32_t>();
    if (nsettings > 0 && r.ok) {
        r.skip(3 * 4 + 3 * 256 + 4 * 4 + 16);                 // curve, ratio, chain tables, scale..width, global wind
        float offset[4], scale[4];
        for (float& v : offset) v = r.get<float>();
        for (float& v : scale) v = r.get<float>();
        if (r.ok) {
            for (int k = 0; k < 3; ++k) {
                f->colour_dark[k] = offset[k];
                f->colour_range[k] = scale[k];
            }
        }
    }
    if (!r.ok) { f->error = "cut short"; return; }
    // the pieces: whole clusters in file order, a new piece when the next cluster would take one past kPieceBlades
    std::vector<uint32_t> order(f->clusters.size());
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return f->clusters[a].base < f->clusters[b].base; });
    for (uint32_t i : order) {
        Cluster& c = f->clusters[i];
        const uint32_t b0 = c.base / 8, b1 = b0 + c.vcount / 8;
        if (f->pieces.empty() ||
            (b0 >= f->pieces.back().first + f->pieces.back().count && b1 - f->pieces.back().first > kPieceBlades))
            f->pieces.push_back({ b0, 0, {} });
        GrassFile::Piece& p = f->pieces.back();
        p.count = std::max(p.count, b1 - p.first);
        c.piece = static_cast<uint32_t>(f->pieces.size() - 1);
        c.first = b0 - p.first;
    }
    // each piece's blades: compact files as they are; uncompressed ones a cluster at a time, each blade's first vertex
    // quantised in its cluster's box (blades in no cluster stay zero: nothing draws them)
    for (GrassFile::Piece& p : f->pieces) p.blades.resize(size_t(p.count) * kBladeStride);
    if (comp) {
        for (GrassFile::Piece& p : f->pieces) {
            in.seekg(std::streamoff(kHeader + uint64_t(p.first) * kBladeStride), std::ios::beg);
            if (!in.read(reinterpret_cast<char*>(p.blades.data()), std::streamsize(p.blades.size()))) { f->error = "can't read it"; return; }
        }
        return;
    }
    std::vector<uint8_t> chunk;
    for (uint32_t i : order) {
        const Cluster& c = f->clusters[i];
        const uint32_t n = c.vcount / 8;
        if (n == 0) continue;
        chunk.resize(size_t(n) * 8 * kStride);
        in.seekg(std::streamoff(kHeader + uint64_t(c.base) * kStride), std::ios::beg);
        if (!in.read(reinterpret_cast<char*>(chunk.data()), std::streamsize(chunk.size()))) { f->error = "can't read it"; return; }
        uint8_t* o = f->pieces[c.piece].blades.data() + size_t(c.first) * kBladeStride;
        for (uint32_t k = 0; k < n; ++k) compact(chunk.data() + size_t(k) * 8 * kStride, c, o + size_t(k) * kBladeStride);
    }
}

std::shared_ptr<GrassFile> load_file(int room) {
    auto f = std::make_shared<GrassFile>();
    f->room = room;
    char path[64];
    sprintf_s(path, "nativePC\\grass\\st%03d.grs", room);
    f->path = path;
    try {
        read_file(f.get());
    } catch (const std::bad_alloc&) {
        f->error = "out of memory";
    }
    if (!f->error.empty()) {
        std::vector<GrassFile::Piece>().swap(f->pieces);
        f->clusters.clear();
    }
    return f;
}

std::mutex                 g_file_mutex;
std::shared_ptr<GrassFile> g_pending;        // guarded: a file loaded on the game thread, for the render thread
std::shared_ptr<GrassFile> g_shown;          // guarded: the last file loaded (for the panel)
int                        g_room = -1;      // game thread
std::atomic<bool>          g_reload{ false };   // render thread -> game thread: a reset took the blade buffers, read it again

// characters' feet (the players, then the enemies nearest player 1), game thread -> render thread
constexpr int kMaxPush = 16;
std::mutex g_push_mutex;
float      g_push[kMaxPush][4] = {};
int        g_push_count = 0;
uintptr_t  g_dti_player = 0, g_dti_enemy = 0;
bool       g_dti_looked = false;

bool dti_under(uintptr_t dti, uintptr_t target) {
    for (int i = 0; dti && target && i < 16; ++i) {
        if (dti == target) return true;
        dti = *reinterpret_cast<const uintptr_t*>(dti + 0x10);   // MtDTI::mp_parent
    }
    return false;
}

// ---- compile (worker thread) -> shaders (render thread) ----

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

std::mutex           g_code_mutex;
std::vector<uint8_t> g_code_vs, g_code_ps;   // guarded by g_code_mutex
std::string          g_error;                // guarded by g_code_mutex
int                  g_code_generation = 0;  // guarded by g_code_mutex
bool                 g_from_file = false;    // guarded by g_code_mutex
std::atomic<bool>    g_want_compile{ true };
std::atomic<bool>    g_compiling{ false };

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

bool compile_one(D3DCompileFn fn, const std::string& src, const char* entry, const char* profile, std::vector<uint8_t>& out,
                 std::string& error) {
    Blob* code = nullptr;
    Blob* errors = nullptr;
    const HRESULT hr = fn(src.data(), src.size(), "grass.hlsl", nullptr, nullptr, entry, profile, kOptimize3, 0, &code, &errors);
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
        std::lock_guard lock(g_code_mutex);
        g_error = "d3dcompiler_47.dll not found";
        return;
    }
    g_compiling = true;
    std::thread([fn] {
        bool from_file = false;
        const std::string src = read_source(from_file);
        std::vector<uint8_t> vs, ps;
        std::string error;
        const bool ok = compile_one(fn, src, "vs_grass", "vs_3_0", vs, error) && compile_one(fn, src, "ps_grass", "ps_3_0", ps, error);
        {
            std::lock_guard lock(g_code_mutex);
            g_from_file = from_file;
            g_error = ok ? std::string() : error;
            if (ok) {
                g_code_vs = std::move(vs);
                g_code_ps = std::move(ps);
                ++g_code_generation;
            }
        }
        if (!ok) spdlog::error("Grass: shaders: {}", error);
        else spdlog::info("Grass: shaders compiled{}", from_file ? " (from the loose file)" : "");
        g_compiling = false;
    }).detach();
}

const bool g_listed = shader_file::add({ "Grass", kSourcePath, kEmbedded, [] { g_want_compile = true; }, 4 });

// ---- render thread ----

IDirect3DVertexShader9*      g_vs = nullptr;
IDirect3DPixelShader9*       g_ps = nullptr;
int                          g_shader_generation = 0;
IDirect3DVertexDeclaration9* g_decl = nullptr;
std::vector<IDirect3DVertexBuffer9*> g_vbs;      // default pool: the blades (instance data), one per piece; released on reset
IDirect3DVertexBuffer9*      g_template = nullptr;   // managed: a blade's 8 vertices (vert_no)
IDirect3DIndexBuffer9*       g_ib = nullptr;      // managed: a blade's 18 indices
std::vector<Cluster>         g_clusters;
float                        g_max_len = 0.0f;
float                        g_colour_dark[3] = {}, g_colour_range[3] = {};
IDirect3DTexture9*           g_copy = nullptr;    // default pool: released on reset
UINT                         g_copy_w = 0, g_copy_h = 0;
D3DFORMAT                    g_copy_fmt = D3DFMT_UNKNOWN;
IDirect3DStateBlock9*        g_state = nullptr;   // released on reset
std::chrono::steady_clock::time_point g_start = std::chrono::steady_clock::now();

// what the last frame drew (the panel)
std::atomic<int> g_drawn_clusters{ 0 }, g_drawn_blades{ 0 }, g_frames{ 0 };
std::atomic<float> g_draw_ms{ 0.0f };

bool ensure_shaders(IDirect3DDevice9* dev) {
    std::lock_guard lock(g_code_mutex);
    if (g_code_generation == g_shader_generation) return g_vs && g_ps;
    release(g_vs);
    release(g_ps);
    g_shader_generation = g_code_generation;
    if (g_code_vs.empty() || g_code_ps.empty()) return false;
    if (FAILED(dev->CreateVertexShader(reinterpret_cast<const DWORD*>(g_code_vs.data()), &g_vs)) ||
        FAILED(dev->CreatePixelShader(reinterpret_cast<const DWORD*>(g_code_ps.data()), &g_ps))) {
        release(g_vs);
        release(g_ps);
        g_error = "CreateVertexShader / CreatePixelShader failed";
        return false;
    }
    return true;
}

bool ensure_static(IDirect3DDevice9* dev) {
    if (!g_decl) {
        // stream 0: the template's vert_no; stream 1: the blade
        const D3DVERTEXELEMENT9 decl[] = {
            { 0, 0, D3DDECLTYPE_UBYTE4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },    // vert_no
            { 1, 0, D3DDECLTYPE_SHORT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },    // root in the box, height x 100
            { 1, 8, D3DDECLTYPE_UBYTE4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },    // facing (2 bytes), lean, width
            { 1, 12, D3DDECLTYPE_UBYTE4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 2 },   // color_blend, power, lightmap, ao
            D3DDECL_END()
        };
        if (FAILED(dev->CreateVertexDeclaration(decl, &g_decl))) return false;
    }
    if (!g_ib) {
        // per blade: rows (0 1) (2 3) (4 5) (6 7), root to tip; SE's near index pattern (sGrass::initGeometry)
        static const uint16_t kBlade[18] = { 1, 0, 3, 0, 2, 3, 4, 3, 2, 3, 4, 5, 5, 4, 7, 4, 6, 7 };
        if (FAILED(dev->CreateIndexBuffer(sizeof kBlade, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &g_ib, nullptr)))
            return false;
        void* p = nullptr;
        if (FAILED(g_ib->Lock(0, 0, &p, 0))) { release(g_ib); return false; }
        std::memcpy(p, kBlade, sizeof kBlade);
        g_ib->Unlock();
    }
    if (!g_template) {
        if (FAILED(dev->CreateVertexBuffer(8 * 4, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &g_template, nullptr))) return false;
        uint8_t* p = nullptr;
        if (FAILED(g_template->Lock(0, 0, reinterpret_cast<void**>(&p), 0))) { release(g_template); return false; }
        for (int v = 0; v < 8; ++v) { p[v * 4] = static_cast<uint8_t>(v); p[v * 4 + 1] = p[v * 4 + 2] = p[v * 4 + 3] = 0; }
        g_template->Unlock();
    }
    return true;
}

void upload(IDirect3DDevice9* dev, const GrassFile* f);

void take_pending(IDirect3DDevice9* dev) {
    std::shared_ptr<GrassFile> f;
    {
        std::lock_guard lock(g_file_mutex);
        f = std::move(g_pending);
        g_pending.reset();
    }
    if (!f) return;
    upload(dev, f.get());
    // the blades live in the buffers now; the panel keeps the file's other fields, so the CPU copy goes
    std::lock_guard lock(g_file_mutex);
    std::vector<GrassFile::Piece>().swap(f->pieces);
}

void release_blades() {
    for (IDirect3DVertexBuffer9*& vb : g_vbs) release(vb);
    g_vbs.clear();
    g_clusters.clear();
}

void upload(IDirect3DDevice9* dev, const GrassFile* f) {
    release_blades();
    if (!f->error.empty() || f->clusters.empty() || f->pieces.empty()) return;
    size_t bytes = 0;
    for (const GrassFile::Piece& piece : f->pieces) {
        IDirect3DVertexBuffer9* vb = nullptr;
        if (!piece.blades.empty()) {
            void* p = nullptr;
            if (FAILED(dev->CreateVertexBuffer(static_cast<UINT>(piece.blades.size()), D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT,
                                               &vb, nullptr))) {
                spdlog::error("Grass: can't make a {} byte vertex buffer ({} of {} made)", piece.blades.size(), g_vbs.size(),
                              f->pieces.size());
                release_blades();
                return;
            }
            if (FAILED(vb->Lock(0, 0, &p, 0))) {
                spdlog::error("Grass: can't fill a vertex buffer");
                release(vb);
                release_blades();
                return;
            }
            std::memcpy(p, piece.blades.data(), piece.blades.size());
            vb->Unlock();
            bytes += piece.blades.size();
        }
        g_vbs.push_back(vb);
    }
    spdlog::info("Grass: {} blade buffers, {:.1f} MB", g_vbs.size(), static_cast<double>(bytes) / (1 << 20));
    g_clusters = f->clusters;
    g_max_len = f->max_len;
    std::memcpy(g_colour_dark, f->colour_dark, sizeof g_colour_dark);
    std::memcpy(g_colour_range, f->colour_range, sizeof g_colour_range);
}

// a box against the clip volume (rows as the game uploads them: clip = (p . r0, p . r1, p . r2, p . r3))
bool box_visible(const float vp[16], const float lo[3], const float hi[3]) {
    int out[6] = {};
    for (int c = 0; c < 8; ++c) {
        const float p[4] = { (c & 1) ? hi[0] : lo[0], (c & 2) ? hi[1] : lo[1], (c & 4) ? hi[2] : lo[2], 1.0f };
        float q[4];
        for (int r = 0; r < 4; ++r) q[r] = p[0] * vp[r * 4] + p[1] * vp[r * 4 + 1] + p[2] * vp[r * 4 + 2] + vp[r * 4 + 3];
        out[0] += q[0] < -q[3];
        out[1] += q[0] > q[3];
        out[2] += q[1] < -q[3];
        out[3] += q[1] > q[3];
        out[4] += q[2] < 0.0f;
        out[5] += q[2] > q[3];
    }
    for (int i = 0; i < 6; ++i)
        if (out[i] == 8) return false;
    return true;
}

float box_distance(const float lo[3], const float hi[3], const float eye[3]) {
    float s = 0.0f;
    for (int k = 0; k < 3; ++k) {
        const float d = eye[k] < lo[k] ? lo[k] - eye[k] : eye[k] > hi[k] ? eye[k] - hi[k] : 0.0f;
        s += d * d;
    }
    return std::sqrt(s);
}

bool ensure_copy(IDirect3DDevice9* dev, const D3DSURFACE_DESC& d) {
    if (g_copy && g_copy_w == d.Width && g_copy_h == d.Height && g_copy_fmt == d.Format) return true;
    release(g_copy);
    if (FAILED(dev->CreateTexture(d.Width, d.Height, 1, D3DUSAGE_RENDERTARGET, d.Format, D3DPOOL_DEFAULT, &g_copy, nullptr)))
        return false;
    g_copy_w = d.Width;
    g_copy_h = d.Height;
    g_copy_fmt = d.Format;
    return true;
}

void draw(IDirect3DDevice9* dev) {
    if (!Grass::mod_enabled) return;
    const auto t0 = std::chrono::steady_clock::now();
    take_pending(dev);
    if (g_vbs.empty() || g_clusters.empty()) { g_drawn_clusters = 0; g_drawn_blades = 0; return; }
    if (!ensure_shaders(dev) || !ensure_static(dev)) return;
    const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance);
    const uintptr_t camera = *reinterpret_cast<uintptr_t*>(kCameraInstance);
    if (!render || !camera) return;
    const uintptr_t depth_obj = at<uintptr_t>(render, kDepthTexture);
    IDirect3DTexture9* depth = depth_obj ? at<IDirect3DTexture9*>(depth_obj, kTexD3D) : nullptr;
    if (!depth) return;

    // this frame's view-projection: the last opaque draw's gXfViewProj
    float vp[16];
    if (FAILED(dev->GetVertexShaderConstantF(0, vp, 4)) || (vp[12] == 0.0f && vp[13] == 0.0f && vp[14] == 0.0f)) return;
    const auto* cam = reinterpret_cast<const sCamera*>(camera);
    const MtMatrix& V = cam->viewports[0].mViewMat;
    const MtMatrix& P = cam->viewports[0].mProjMat;
    if (P.m3.w == 0.0f) return;
    const float eye[3] = { -(V.m4.x * V.m1.x + V.m4.y * V.m1.y + V.m4.z * V.m1.z),
                           -(V.m4.x * V.m2.x + V.m4.y * V.m2.y + V.m4.z * V.m2.z),
                           -(V.m4.x * V.m3.x + V.m4.y * V.m3.y + V.m4.z * V.m3.z) };

    // the clusters to draw
    static std::vector<const Cluster*> visible;
    visible.clear();
    int blades = 0;
    for (const Cluster& c : g_clusters) {
        if (c.vcount == 0 || c.piece >= g_vbs.size() || !g_vbs[c.piece]) continue;
        if (box_distance(c.lo, c.hi, eye) > g_tune.fade_end) continue;
        if (!box_visible(vp, c.lo, c.hi)) continue;
        visible.push_back(&c);
        blades += static_cast<int>(c.vcount / 8);
    }
    g_drawn_clusters = static_cast<int>(visible.size());
    g_drawn_blades = blades;
    if (visible.empty()) return;

    if (!g_state && FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_state))) return;
    IDirect3DSurface9* scene = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &scene)) || !scene) return;
    D3DSURFACE_DESC sd{};
    IDirect3DSurface9* copy = nullptr;
    const bool have_desc = SUCCEEDED(scene->GetDesc(&sd));
    const bool copied = g_tune.scene_colour && have_desc && ensure_copy(dev, sd) &&
                        SUCCEEDED(g_copy->GetSurfaceLevel(0, &copy)) &&
                        SUCCEEDED(dev->StretchRect(scene, nullptr, copy, nullptr, D3DTEXF_NONE));
    release(copy);
    release(scene);
    g_state->Capture();

    const float time = std::chrono::duration<float>(std::chrono::steady_clock::now() - g_start).count();
    const float yaw = g_tune.wind_dir * 3.14159265f / 180.0f;
    float push[kMaxPush][4];
    int push_count = 0;
    {
        std::lock_guard lock(g_push_mutex);
        std::memcpy(push, g_push, sizeof push);
        push_count = g_push_count;
    }
    const float c4[4] = { eye[0], eye[1], eye[2], time };
    const float c5[4] = { std::cos(yaw), std::sin(yaw), g_tune.wind, 1.0f };
    const float c6[4] = { g_tune.wavelength, g_tune.wind_speed, g_tune.flutter, g_tune.flutter_rate };
    const float c7[4] = { g_tune.fade_begin, g_tune.fade_end, g_tune.height, g_tune.width };
    const float c12[4] = { g_tune.push, 60.0f, 1.45f, g_tune.lean };
    const float c13[4] = { g_colour_dark[0], g_colour_dark[1], g_colour_dark[2], 0.0f };
    const float c14[4] = { g_colour_range[0], g_colour_range[1], g_colour_range[2], 0.0f };
    const float c15[4] = { copied ? 0.5f / g_copy_w : 0.0f, copied ? 0.5f / g_copy_h : 0.0f, 0.0f, 0.0f };
    dev->SetVertexShaderConstantF(0, vp, 4);
    dev->SetVertexShaderConstantF(4, c4, 1);
    dev->SetVertexShaderConstantF(5, c5, 1);
    dev->SetVertexShaderConstantF(6, c6, 1);
    dev->SetVertexShaderConstantF(7, c7, 1);
    const float c8[4] = { static_cast<float>(push_count), 0.0f, 0.0f, 0.0f };
    dev->SetVertexShaderConstantF(8, c8, 1);
    // a pixel's size at clip w 1 (2 / (P22 x the target's height)), and the narrowest a blade's root may be on screen
    const float c9[4] = { have_desc && P.m2.y != 0.0f ? 2.0f / (P.m2.y * sd.Height) : 0.0f, g_tune.min_px, 0.0f, 0.0f };
    dev->SetVertexShaderConstantF(9, c9, 1);
    dev->SetVertexShaderConstantF(16, &push[0][0], kMaxPush);
    dev->SetVertexShaderConstantF(12, c12, 1);
    dev->SetVertexShaderConstantF(13, c13, 1);
    dev->SetVertexShaderConstantF(14, c14, 1);
    dev->SetVertexShaderConstantF(15, c15, 1);
    // no copy: every blade takes the file's colour (the "hidden" distance test always fails)
    const float p0[4] = { P.m3.z, P.m4.z, P.m3.w, copied ? 30.0f : -1e9f };
    const float p1[4] = { g_tune.root, g_tune.tip, 0.4f, g_tune.variation };
    const float p2[4] = { g_tune.tip_tint[0], g_tune.tip_tint[1], g_tune.tip_tint[2], g_tune.tip_tint_amount };
    dev->SetPixelShaderConstantF(0, p0, 1);
    dev->SetPixelShaderConstantF(1, p1, 1);
    dev->SetPixelShaderConstantF(2, p2, 1);
    // the grass's hue: the file's middle colour at brightness 1
    float hue[4] = { g_colour_dark[0] + 0.5f * g_colour_range[0], g_colour_dark[1] + 0.5f * g_colour_range[1],
                     g_colour_dark[2] + 0.5f * g_colour_range[2], g_tune.hue };
    const float lum = 0.2126f * hue[0] + 0.7152f * hue[1] + 0.0722f * hue[2];
    for (int k = 0; k < 3; ++k) hue[k] = lum > 1e-4f ? hue[k] / lum : 1.0f;
    dev->SetPixelShaderConstantF(3, hue, 1);
    dev->SetPixelShaderConstantF(15, c15, 1);   // half a texel of the copy, for clamping the root's place

    dev->SetVertexDeclaration(g_decl);
    dev->SetStreamSource(0, g_template, 0, 4);
    dev->SetIndices(g_ib);
    dev->SetVertexShader(g_vs);
    dev->SetPixelShader(g_ps);
    for (DWORD s = 0; s < 2; ++s) {
        // the scene copy filtered (the ground colour is an average around the root), the depth not (packed)
        dev->SetSamplerState(s, D3DSAMP_MINFILTER, s == 0 ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        dev->SetSamplerState(s, D3DSAMP_MAGFILTER, s == 0 ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        dev->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        dev->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
    }
    dev->SetTexture(0, copied ? g_copy : nullptr);
    dev->SetTexture(1, depth);
    dev->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
    dev->SetRenderState(D3DRS_DEPTHBIAS, 0);
    dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, 0);
    // one instanced draw a cluster: the template's 8 vertices once per blade
    for (const Cluster* c : visible) {
        dev->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | (c->vcount / 8));
        dev->SetVertexShaderConstantF(10, c->box, 2);
        dev->SetStreamSource(1, g_vbs[c->piece], c->first * kBladeStride, kBladeStride);
        dev->SetStreamSourceFreq(1, D3DSTREAMSOURCE_INSTANCEDATA | 1u);
        dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 8, 0, 6);
    }
    dev->SetStreamSourceFreq(0, 1);
    dev->SetStreamSourceFreq(1, 1);
    dev->SetStreamSource(1, nullptr, 0, 0);
    dev->SetTexture(0, nullptr);   // (the state block below puts back the game's own)
    dev->SetTexture(1, nullptr);
    g_state->Apply();
    ++g_frames;
    g_draw_ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

} // namespace

std::optional<std::string> Grass::on_initialize() {
    post_fx::add_opaque_callback(&draw);
    return Mod::on_initialize();
}

void Grass::on_frame(fmilliseconds& dt) {
    if (!mod_enabled) return;
    if (g_want_compile && !g_compiling) start_compile();
    sArea* area = devil4_sdk::get_sArea();
    aRoom* room = area ? area->aRoomPtr : nullptr;
    const int room_no = room ? room->room_no : -1;
    if (room_no != g_room || g_reload.exchange(false)) {
        g_room = room_no;
        std::shared_ptr<GrassFile> f = room_no >= 0 ? load_file(room_no) : std::make_shared<GrassFile>();
        if (room_no >= 0) {
            if (f->error.empty())
                spdlog::info("Grass: {}: {} blades in {} clusters", f->path, f->vcount / 8, f->clusters.size());
            else if (f->error != "no file")
                spdlog::error("Grass: {}: {}", f->path, f->error);
        }
        std::lock_guard lock(g_file_mutex);
        g_pending = f;
        g_shown = f;
    }
    // the characters: the players first, then the enemies nearest player 1 (uActor mPos +0x30, the feet)
    float push[kMaxPush][4] = {};
    int count = 0;
    const int n = std::min(player_info::count(), 4);
    for (int i = 0; i < n && count < kMaxPush; ++i) {
        const uintptr_t p = player_info::player(i);
        if (!p) continue;
        const float* pos = reinterpret_cast<const float*>(p + 0x30);
        push[count][0] = pos[0];
        push[count][1] = pos[1];
        push[count][2] = pos[2];
        push[count][3] = g_tune.push_radius;
        ++count;
    }
    if (g_tune.enemies && count > 0) {
        if (!g_dti_looked) {
            g_dti_player = debug_server::mem::find_dti("uPlayer");
            g_dti_enemy = debug_server::mem::find_dti("uEnemy");
            g_dti_looked = true;
        }
        struct Near { float d2; float p[3]; };
        static std::vector<Near> enemies;
        enemies.clear();
        const uintptr_t su = reinterpret_cast<uintptr_t>(devil4_sdk::get_sUnit());
        for (int line = 0; su && g_dti_enemy && line < 32; ++line) {
            const auto* ml = reinterpret_cast<const MoveLine*>(su + 0x20 + line * sizeof(MoveLine));
            int guard = 0;
            for (uintptr_t u = reinterpret_cast<uintptr_t>(ml->mTop); u && guard < 20000; ++guard) {
                const auto* cu = reinterpret_cast<const cUnit*>(u);
                const uintptr_t next = reinterpret_cast<uintptr_t>(cu->mp_next_unit);
                if (cu->flags.bits.mBeFlag == BEFLAG_MOVE) {
                    const uintptr_t dti = debug_server::mem::dti_of(u);
                    if (dti && dti_under(dti, g_dti_enemy) && !dti_under(dti, g_dti_player)) {
                        const float* q = reinterpret_cast<const float*>(u + 0x30);
                        const float dx = q[0] - push[0][0], dy = q[1] - push[0][1], dz = q[2] - push[0][2];
                        enemies.push_back({ dx * dx + dy * dy + dz * dz, { q[0], q[1], q[2] } });
                    }
                }
                u = next;
            }
        }
        std::sort(enemies.begin(), enemies.end(), [](const Near& a, const Near& b) { return a.d2 < b.d2; });
        for (const Near& e : enemies) {
            if (count >= kMaxPush) break;
            push[count][0] = e.p[0];
            push[count][1] = e.p[1];
            push[count][2] = e.p[2];
            push[count][3] = g_tune.push_radius;
            ++count;
        }
    }
    std::lock_guard lock(g_push_mutex);
    std::memcpy(g_push, push, sizeof push);
    g_push_count = count;
}

void Grass::on_reset() {
    // the blades are in default-pool buffers: they go with the device, and the file is read again for the new one
    if (!g_vbs.empty()) g_reload = true;
    release_blades();
    release(g_copy);
    release(g_state);
    g_copy_w = g_copy_h = 0;
}

void Grass::on_gui_frame(int display) {
    if (ImGui::Checkbox(_("Grass blades (test)"), &mod_enabled) && mod_enabled) {
        g_room = -2;   // load the room's file again
        g_want_compile = true;
    }
    ImGui::SameLine();
    help_marker(_("Blades of grass from grass files (nativePC\\grass\\st<room>.grs, SE's grass format), drawn over the "
                  "ground, moved by the wind and pushed aside by the players. A test: see Vibed\\Grass\\README.md."));
    if (!mod_enabled) return;
    ImGui::Indent(lineIndent);
    {
        std::lock_guard lock(g_file_mutex);
        if (!g_shown || g_shown->room < 0) ImGui::TextDisabled(_("Not in a room"));
        else if (!g_shown->error.empty()) ImGui::TextDisabled(_("%s: %s"), g_shown->path.c_str(), g_shown->error.c_str());
        else ImGui::TextDisabled(_("%s: %u blades in %zu clusters"), g_shown->path.c_str(), g_shown->vcount / 8,
                                 g_shown->clusters.size());
    }
    ImGui::TextDisabled(_("Last frame: %d blades in %d clusters, %.2f ms on the CPU"), g_drawn_blades.load(),
                        g_drawn_clusters.load(), g_draw_ms.load());
    {
        std::lock_guard lock(g_code_mutex);
        if (!g_error.empty()) ImGui::TextWrapped(_("Shader error: %s"), g_error.c_str());
    }
    ImGui::SliderFloat(_("Height"), &g_tune.height, 0.2f, 3.0f, "%.2f x");
    ImGui::SliderFloat(_("Width"), &g_tune.width, 0.2f, 3.0f, "%.2f x");
    ImGui::SliderFloat(_("Wind"), &g_tune.wind, 0.0f, 1.2f, "%.2f");
    ImGui::SliderFloat(_("Wind direction"), &g_tune.wind_dir, -180.0f, 180.0f, "%.0f deg");
    ImGui::SliderFloat(_("Push by characters"), &g_tune.push, 0.0f, 2.5f, "%.2f");
    ImGui::Checkbox(_("Enemies push it too"), &g_tune.enemies);
    ImGui::SliderFloat(_("Push radius"), &g_tune.push_radius, 20.0f, 200.0f, "%.0f cm");
    ImGui::SliderFloat(_("Fade begins"), &g_tune.fade_begin, 200.0f, 6000.0f, "%.0f cm");
    ImGui::SliderFloat(_("Fade ends"), &g_tune.fade_end, 300.0f, 8000.0f, "%.0f cm");
    ImGui::SliderFloat(_("Root brightness"), &g_tune.root, 0.0f, 1.5f, "%.2f");
    ImGui::SliderFloat(_("Tip brightness"), &g_tune.tip, 0.5f, 2.0f, "%.2f");
    ImGui::Checkbox(_("Colour from the ground under each blade"), &g_tune.scene_colour);
    ImGui::SliderFloat(_("Pull toward the grass colour"), &g_tune.hue, 0.0f, 1.0f, "%.2f");
    ImGui::SameLine();
    help_marker(_("Blades take the colour of the ground under them; on worn, pale ground that made them straw-coloured. "
                  "This keeps the ground's brightness but moves its colour toward the grass's."));
    ImGui::Unindent(lineIndent);
}

namespace { bool g_cfg_enabled = false; }

void Grass::on_config_load(const utility::Config& cfg) {
    const bool was = mod_enabled;
    g_cfg_enabled = mod_enabled = cfg.get<bool>("grass").value_or(false);
    // test runs: DMC4_GRASS=1 turns it on (0 off); the cfg keeps its value
    if (const char* v = test_switch("DMC4_GRASS")) mod_enabled = std::atoi(v) != 0;
    if (mod_enabled && !was) g_want_compile = true;   // (a loose shader file may have changed meanwhile)
    // test runs write the tuning through the debug server (logged here, as PbrLite does: the same line from on_initialize didn't reach the server's log)
    static bool s_logged = false;
    if (!s_logged) spdlog::info("Grass: tuning at {} ({} bytes)", static_cast<void*>(&g_tune), sizeof g_tune);
    s_logged = true;
}

void Grass::on_config_save(utility::Config& cfg) { cfg.set<bool>("grass", test_switch("DMC4_GRASS") ? g_cfg_enabled : mod_enabled); }
