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
#include "../../sdk/AttackShapes.hpp"
#include "../../sdk/FrameHooks.hpp"
#include "../../sdk/Wind.hpp"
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
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <numeric>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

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
    float height = 2.0f;          // blade height x (2: the user, 2026-12-01, so cuts show)
    float width = 1.0f;           // blade width x
    // the wind is the shared field's (sdk/Wind, Vibed\Wind\README.md): a room with grass sets kRoomWind as its wind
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
    // the press map (after the fields test scripts write by offset)
    bool  press = true;           // feet, attacks and landings press the grass flat
    float press_recover = 0.8f;   // s: how fast it stands up again (a x exp(-dt / this))
    float press_bend = 1.5f;      // rad at full press (the bend stops at 1.45: flattened)
    bool  cut = true;             // swords cut it (shorter blades, growing back) and throw cut grass (effects)
    float regrow = 10.0f;         // s: about how long cut grass takes to grow back
    bool  depth = true;           // in the frame's depth texture: PostFX's outlines and soft particles see it
    float depth_distance = 1500.0f;   // cm: blades this near go into the depth texture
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
// one height the grass grows at in a 1 m cell (a cell has several where grass lies under a roof, a bridge or a ledge)
struct GrassLevel {
    float low = 0.0f, high = 0.0f;   // the roots there (cm)
    float height_sum = 0.0f;
    uint32_t blades = 0;
    float height() const { return height_sum / static_cast<float>(blades); }
};
using GrassCells = std::unordered_map<int64_t, std::vector<GrassLevel>>;
struct GrassFile {
    int room = -1;
    std::string path, error;
    struct Piece {
        uint32_t first = 0, count = 0;   // blades (file order)
        std::vector<uint8_t> blades;     // count x kBladeStride; freed once uploaded
    };
    std::vector<Piece> pieces;
    GrassCells cells;                // per 1 m cell (game x, z): where the grass is (cuts, effects)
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

int64_t cell_key(float x, float z) {
    return (static_cast<int64_t>(std::floor(x / 100.0f)) << 32) ^ static_cast<uint32_t>(static_cast<int32_t>(std::floor(z / 100.0f)));
}

// roots this near in height are one level (cm)
constexpr float kLevelGap = 60.0f;

void add_root(std::vector<GrassLevel>& levels, float height) {
    for (GrassLevel& level : levels) {
        if (height < level.low - kLevelGap || height > level.high + kLevelGap) continue;
        level.low = std::min(level.low, height);
        level.high = std::max(level.high, height);
        level.height_sum += height;
        ++level.blades;
        return;
    }
    levels.push_back({ height, height, height, 1 });
}

// the grass per 1 m cell, from the records' roots (decoded in their clusters' boxes)
void build_cells(GrassFile* f) {
    for (const Cluster& c : f->clusters) {
        if (c.vcount == 0 || c.piece >= f->pieces.size()) continue;
        const uint8_t* rec = f->pieces[c.piece].blades.data() + size_t(c.first) * kBladeStride;
        for (uint32_t k = 0; k < c.vcount / 8; ++k) {
            int16_t q[3];
            std::memcpy(q, rec + size_t(k) * kBladeStride, sizeof q);
            const float x = c.box[0] + (q[0] + 32768.0f) / 65535.0f * c.box[4];
            const float y = c.box[1] + (q[1] + 32768.0f) / 65535.0f * c.box[5];
            const float z = c.box[2] + (q[2] + 32768.0f) / 65535.0f * c.box[6];
            add_root(f->cells[cell_key(x, z)], y);
        }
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
        if (f->error.empty()) build_cells(f.get());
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

// ---- the press map's splats (game thread -> render thread) ----
// the map: kPressRes texels a side over kPressSize cm of ground round player 1 (the render section below)
constexpr int   kPressRes = 512;
constexpr float kPressSize = 4000.0f;                       // cm
constexpr float kPressTexel = kPressSize / kPressRes;
struct Splat {
    float a[2], b[2];       // a segment on the ground (game x, z cm); a disc: a = b
    float radius;           // cm
    float strength;         // 0..1
    float radial;           // how much of the push is away from the segment (the rest along dir)
    float height;           // the ground's height there (cm): blades much higher or lower don't feel it
    float dir[2];           // the way it was pushed (game x, z), unit or 0
    float ring, ring_width; // a ring of that radius and width round the segment instead of a disc (0 = a disc)
};
std::mutex         g_press_mutex;
std::vector<Splat> g_splats;                 // guarded: splats since the render thread's last update
std::vector<Splat> g_cut_splats;             // guarded: the cut map's (b = height, strength = how much of the blade goes)
float              g_press_centre[3] = {};   // guarded: player 1 (the map's middle)
bool               g_press_have_centre = false;
std::atomic<bool>  g_press_clear{ true };    // a room change: start from standing grass

// press tuning (game thread)
constexpr float kFeetRadius = 32.0f, kFeetStrength = 0.3f;
constexpr float kAttackScale = 1.3f, kAttackMinRadius = 20.0f, kAttackMinSpeed = 4.0f;
constexpr float kAttackReach = 180.0f;        // cm above the feet (past the shape's radius) a swing still presses
uint32_t g_attack_splats = 0, g_attack_logged = 0;   // test log (DMC4_GRASS_LOG)
bool press_log() { static const bool on = test_switch("DMC4_GRASS_LOG") != nullptr; return on; }
constexpr float kLandFall = 10.0f;            // cm a frame falling, then stopped = a landing
constexpr int   kGustFrames = 12;

// cutting: a sword shape whose lowest point is under kCutReach cm above the grass's roots (not the attacker's feet:
// a jump's or a roof's swing cut the grass below and threw its effect up there)
constexpr float kCutReach = 80.0f;   // (the blades are drawn at 2x their file height: up to ~70 cm)
constexpr float kCutMaxRadius = 120.0f;   // a wider shape doesn't reach further down (a big one on a roof)
constexpr float kLevelBelow = 50.0f;      // cm: how far under a level's roots a point still belongs to it (slopes)
constexpr float kLandNear = 50.0f;        // cm: feet this near the roots stand on that grass
constexpr uint32_t kLevelBlades = 10;     // fewer in a cell are strays (a ledge over a lawn had 6; the lawn has hundreds)
constexpr int   kCutFxFrames = 10;            // frames between one attacker's cut effects
constexpr char  kFxCut[] = "effect\\efl\\grass\\grass_cut";
constexpr char  kFxBurst[] = "effect\\efl\\grass\\grass_burst";
GrassCells g_cells;                              // the room's grass (game thread)
std::unordered_map<uintptr_t, uint32_t> g_cut_fx;   // attacker -> frame of its last cut effect
bool g_fx_cut = false, g_fx_burst = false;       // the loose .efl files exist (looked at on a room change)
std::string g_fx_override;                       // test switch DMC4_GRASS_FX=<efl path>: both spawn that instead
uint32_t g_cut_count = 0, g_fx_count = 0;        // test log

// the highest grass at or below a point (nullptr: none)
const GrassLevel* grass_under(float x, float y, float z) {
    const auto cell = g_cells.find(cell_key(x, z));
    if (cell == g_cells.end()) return nullptr;
    const GrassLevel* found = nullptr;
    for (const GrassLevel& level : cell->second)
        if (level.blades >= kLevelBlades && level.low <= y + kLevelBelow && (!found || level.low > found->low)) found = &level;
    return found;
}

bool stands_on_grass(const float feet[3]) {
    const GrassLevel* level = grass_under(feet[0], feet[1], feet[2]);
    return level && feet[1] <= level->high + kLandNear;
}

// placed effects (owner player 1, so they outlive the attacker), turned yaw rad about up. Queued here and made at
// FRAME_END (sdk/FrameHooks, the game thread after every unit moved): made from on_frame (the Present hook) they
// crashed the game at the first cut, with a vanilla effect too
struct FxRequest { std::string path; float pos[4]; float quat[4]; };
std::mutex             g_fx_mutex;
std::vector<FxRequest> g_fx_queue;   // guarded

void spawn_fx(const char* path, float x, float y, float z, float yaw) {
    FxRequest r{ g_fx_override.empty() ? std::string(path) : g_fx_override, { x, y, z, 1.0f },
                 { 0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw) } };
    if (press_log()) spdlog::info("Grass: effect {} at {:.0f} {:.0f} {:.0f}, yaw {:.2f}", r.path, x, y, z, yaw);
    std::lock_guard lock(g_fx_mutex);
    if (g_fx_queue.size() < 16) g_fx_queue.push_back(std::move(r));
    ++g_fx_count;
}

void make_fx(void*) {   // FRAME_END
    std::vector<FxRequest> q;
    {
        std::lock_guard lock(g_fx_mutex);
        q.swap(g_fx_queue);
    }
    const uintptr_t owner = player_info::player(0);
    if (!owner) return;
    for (FxRequest& r : q)
        devil4_sdk::effect_generator(r.path.data(), reinterpret_cast<void*>(owner), 0x14, 0xFFFFFFFF, 0xFFFFFFFF, true, r.pos, r.quat);
}

struct Fall { float y = 0.0f, vy = 0.0f; uint32_t seen = 0; };
std::unordered_map<uintptr_t, Fall> g_falls;
struct Gust { float x, z, y, r0, r1, strength; int frame; };
std::vector<Gust> g_gusts;
uint32_t g_press_frame = 0;

// this frame's splats from the actors (players first; pos = +0x30, the feet)
void gather_press(const std::vector<std::pair<uintptr_t, bool>>& actors) {
    ++g_press_frame;
    static std::vector<Splat> out, cuts;
    static std::vector<attack_shapes::Segment> segs;
    out.clear();
    cuts.clear();
    const float* centre = actors.empty() ? nullptr : reinterpret_cast<const float*>(actors[0].first + 0x30);
    if (!centre) return;
    auto disc = [&](float x, float z, float r, float s, float radial, float y, float dx, float dz) {
        Splat p{};
        p.a[0] = p.b[0] = x;
        p.a[1] = p.b[1] = z;
        p.radius = r;
        p.strength = std::clamp(s, 0.0f, 1.0f);
        p.radial = radial;
        p.height = y;
        p.dir[0] = dx;
        p.dir[1] = dz;
        out.push_back(p);
    };
    for (const auto& [u, player] : actors) {
        const float* pos = reinterpret_cast<const float*>(u + 0x30);
        const float ex = pos[0] - centre[0], ez = pos[2] - centre[2];
        if (ex * ex + ez * ez > 0.36f * kPressSize * kPressSize) continue;   // well outside the map
        // feet: a soft disc each frame, so a walk leaves a fading trail
        disc(pos[0], pos[2], kFeetRadius, kFeetStrength, 1.0f, pos[1], 0.0f, 0.0f);
        // attack shapes near the ground (within their radius + 40 cm above the actor's feet), pushed the way they moved
        segs.clear();
        attack_shapes::segments(attack_shapes::collision_mgr(u, player), kAttackMinSpeed, segs);
        bool cut_here = false;
        float cut_at[3] = {}, cut_yaw = 0.0f;
        for (const attack_shapes::Segment& sg : segs) {
            const float d[3] = { sg.b[0] - sg.a[0], sg.b[1] - sg.a[1], sg.b[2] - sg.a[2] };
            const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            const int n = std::clamp(static_cast<int>(len / std::max(sg.radius, 1.0f)) + 1, 1, 6);
            const float ml = std::sqrt(sg.moved[0] * sg.moved[0] + sg.moved[2] * sg.moved[2]);
            const float dx = ml > 0.5f ? sg.moved[0] / ml : 0.0f, dz = ml > 0.5f ? sg.moved[2] / ml : 0.0f;
            const float s = std::min(1.0f, 0.15f + 0.03f * sg.speed);
            for (int k = 0; k < n; ++k) {
                const float t = n == 1 ? 0.5f : static_cast<float>(k) / (n - 1);
                const float p[3] = { sg.a[0] + d[0] * t, sg.a[1] + d[1] * t, sg.a[2] + d[2] * t };
                // up to kAttackReach cm above the feet, weaker with height (a swing's wind presses the grass under it)
                const float above = std::max(0.0f, p[1] - pos[1] - sg.radius);
                if (above > kAttackReach || p[1] - pos[1] < -100.0f) continue;
                disc(p[0], p[2], std::max(kAttackMinRadius, kAttackScale * sg.radius), s * (1.0f - above / (kAttackReach + 40.0f)),
                     0.35f, pos[1], dx, dz);
                ++g_attack_splats;
                // low enough to cut: the blades there lose up to 85 % of their height
                const GrassLevel* level = g_tune.cut ? grass_under(p[0], p[1], p[2]) : nullptr;
                if (level && p[1] - std::min(sg.radius, kCutMaxRadius) - level->height() < kCutReach) {
                    Splat c{};
                    c.a[0] = c.b[0] = p[0];
                    c.a[1] = c.b[1] = p[2];
                    c.radius = std::max(30.0f, 1.6f * sg.radius);   // a swath that reads at gameplay distance
                    c.strength = std::min(0.9f, 0.5f + 0.02f * sg.speed);
                    c.radial = 1.0f;
                    c.height = level->height();
                    cuts.push_back(c);
                    ++g_cut_count;
                    if (!cut_here && ml > 0.5f) {
                        cut_here = true;
                        cut_at[0] = p[0];
                        cut_at[1] = level->height();
                        cut_at[2] = p[2];
                        cut_yaw = std::atan2(dx, dz);   // the effect's local +z along the swing
                    }
                }
            }
        }
        if (cut_here && g_fx_cut) {
            uint32_t& last = g_cut_fx[u];
            if (last == 0 || g_press_frame - last >= kCutFxFrames) {
                last = g_press_frame;
                spawn_fx(kFxCut, cut_at[0], cut_at[1], cut_at[2], cut_yaw);
            }
        }
        // landings: falling over kLandFall cm a frame, then stopped: an impact and a ring pushed outward
        Fall& f = g_falls[u];
        if (f.seen + 1 == g_press_frame) {
            const float vy = f.y - pos[1];   // cm down this frame
            if (f.vy > kLandFall && vy < 3.0f) {
                const float r = std::min(220.0f, 50.0f + 2.5f * f.vy);
                const float s = std::min(1.0f, 0.25f + f.vy / 25.0f);   // a plain jump lands at ~17 cm a frame: 0.93
                disc(pos[0], pos[2], r, s, 1.0f, pos[1], 0.0f, 0.0f);
                g_gusts.push_back({ pos[0], pos[2], pos[1], 0.6f * r, 2.5f * r, 0.6f * s, 0 });
                if (press_log())
                    spdlog::info("Grass: landing at {:.0f} cm a frame: impact {:.0f} cm, strength {:.2f}", f.vy, r, s);
                if (s >= 0.9f && stands_on_grass(pos)) {   // a hard landing tears the grass up
                    if (g_fx_burst) spawn_fx(kFxBurst, pos[0], pos[1], pos[2], 0.0f);
                    if (g_tune.cut) {
                        Splat c{};
                        c.a[0] = c.b[0] = pos[0];
                        c.a[1] = c.b[1] = pos[2];
                        c.radius = 0.6f * r;
                        c.strength = 0.5f;
                        c.radial = 1.0f;
                        c.height = pos[1];
                        cuts.push_back(c);
                    }
                }
            }
            f.vy = vy;
        } else {
            f.vy = 0.0f;
        }
        f.y = pos[1];
        f.seen = g_press_frame;
    }
    for (size_t k = 0; k < g_gusts.size();) {
        Gust& g = g_gusts[k];
        const float t = static_cast<float>(g.frame) / kGustFrames;
        Splat p{};
        p.a[0] = p.b[0] = g.x;
        p.a[1] = p.b[1] = g.z;
        p.ring = g.r0 + (g.r1 - g.r0) * t;
        p.ring_width = 60.0f;
        p.radius = p.ring;
        p.strength = g.strength * (1.0f - t);
        p.radial = 1.0f;
        p.height = g.y;
        out.push_back(p);
        if (++g.frame > kGustFrames) { g_gusts.erase(g_gusts.begin() + k); continue; }
        ++k;
    }
    if (press_log() && g_attack_splats && g_press_frame - g_attack_logged >= 30) {
        spdlog::info("Grass: {} attack splats, {} cuts, {} effects in {} frames", g_attack_splats, g_cut_count, g_fx_count,
                     g_press_frame - g_attack_logged);
        g_attack_splats = g_cut_count = g_fx_count = 0;
        g_attack_logged = g_press_frame;
    }
    if (g_press_frame % 600 == 0) {
        for (auto it = g_falls.begin(); it != g_falls.end();)
            it = it->second.seen + 60 < g_press_frame ? g_falls.erase(it) : std::next(it);
        for (auto it = g_cut_fx.begin(); it != g_cut_fx.end();)
            it = it->second + 600 < g_press_frame ? g_cut_fx.erase(it) : std::next(it);
    }
    std::lock_guard lock(g_press_mutex);
    std::memcpy(g_press_centre, centre, sizeof g_press_centre);
    g_press_have_centre = true;
    if (g_splats.size() < 2048) g_splats.insert(g_splats.end(), out.begin(), out.end());
    if (g_cut_splats.size() < 2048) g_cut_splats.insert(g_cut_splats.end(), cuts.begin(), cuts.end());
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
std::vector<uint8_t> g_code_press_vs, g_code_press_decay, g_code_press_splat;   // guarded by g_code_mutex
std::vector<uint8_t> g_code_ps_depth;                                            // guarded by g_code_mutex
std::string          g_error;                // guarded by g_code_mutex
int                  g_code_generation = 0;  // guarded by g_code_mutex
bool                 g_from_file = false;    // guarded by g_code_mutex
std::atomic<bool>    g_want_compile{ false };   // (asked for by the first room with grass)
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
        std::vector<uint8_t> vs, ps, pvs, pdecay, psplat, pdepth;
        std::string error;
        const bool ok = compile_one(fn, src, "vs_grass", "vs_3_0", vs, error) && compile_one(fn, src, "ps_grass", "ps_3_0", ps, error) &&
                        compile_one(fn, src, "vs_press", "vs_3_0", pvs, error) &&
                        compile_one(fn, src, "ps_press_decay", "ps_3_0", pdecay, error) &&
                        compile_one(fn, src, "ps_press_splat", "ps_3_0", psplat, error) &&
                        compile_one(fn, src, "ps_grass_depth", "ps_3_0", pdepth, error);
        {
            std::lock_guard lock(g_code_mutex);
            g_from_file = from_file;
            g_error = ok ? std::string() : error;
            if (ok) {
                g_code_vs = std::move(vs);
                g_code_ps = std::move(ps);
                g_code_press_vs = std::move(pvs);
                g_code_press_decay = std::move(pdecay);
                g_code_press_splat = std::move(psplat);
                g_code_ps_depth = std::move(pdepth);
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
IDirect3DPixelShader9*       g_ps_depth = nullptr;   // the blades into the depth texture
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
// A grass room's wind (the shared field's global source, so cloth with drag sways with the grass): the breeze grass had
// before the field (0.30 rad at 35 deg, gusts 1100 cm apart travelling 260 cm/s), the bend kBendPerCms per cm/s of air.
constexpr wind::Global kRoomWind{ 35.0f, 300.0f, 1100.0f, 260.0f };
constexpr float kBendPerCms = 0.001f;
bool g_set_wind = false;          // this room's wind came from its grass (calm again when a room has none)

// ---- the press map (render thread): where the grass was pressed flat, standing up again over time ----
// A 512 x 512 target over kPressSize cm of ground round player 1 (game x -> u, z -> v), moved in whole texels as he moves.
// r, g = the way it was pushed (game x, z), b = the press's height (cm), a = how flat (0..1). Each frame: a pass copies
// it into the other target shifted and with a x exp(-dt / recover), then the frame's splats are drawn in (rgb lerped by
// the splat's strength, a = s + a (1 - s)). The blades' vertex shader reads it (vertex texture 0).
IDirect3DTexture9*           g_press[2] = {};               // default pool: released on reset
int                          g_press_cur = 0;
D3DFORMAT                    g_press_fmt = D3DFMT_UNKNOWN;
int                          g_press_support = 0;           // 0 not checked, 1 yes, -1 no
bool                         g_press_origin_set = false;
float                        g_press_origin[2] = {};        // the map's low corner (game x, z cm)
bool                         g_press_on = false;            // the map is valid for this frame's grass
bool                         g_press_time_set = false;
std::chrono::steady_clock::time_point g_press_time;
IDirect3DVertexDeclaration9* g_press_decl = nullptr;
IDirect3DVertexShader9*      g_press_vs = nullptr;
IDirect3DPixelShader9*       g_press_decay = nullptr;
IDirect3DPixelShader9*       g_press_splat = nullptr;
std::atomic<int>             g_press_splats{ 0 };           // last update's splats (the panel)

struct PressVertex {
    float pos[2];   // clip
    float w[2];     // game x, z (cm); the decay pass: uv
    float seg[4];   // the splat's segment: a.x, a.z, b.x, b.z
    float p1[4];    // radius, strength, radial share, height
    float p2[4];    // its way (x, z), ring radius (0 = a disc), ring width
};

bool press_supported(IDirect3DDevice9* dev) {
    if (g_press_support) return g_press_support > 0;
    g_press_support = -1;
    IDirect3D9* d3d = nullptr;
    if (FAILED(dev->GetDirect3D(&d3d)) || !d3d) return false;
    D3DDEVICE_CREATION_PARAMETERS cp{};
    D3DDISPLAYMODE mode{};
    D3DCAPS9 caps{};
    const bool base = SUCCEEDED(dev->GetCreationParameters(&cp)) && SUCCEEDED(d3d->GetAdapterDisplayMode(cp.AdapterOrdinal, &mode)) &&
                      SUCCEEDED(dev->GetDeviceCaps(&caps)) && (caps.PrimitiveMiscCaps & D3DPMISCCAPS_SEPARATEALPHABLEND);
    for (const D3DFORMAT f : { D3DFMT_A16B16G16R16F, D3DFMT_A32B32G32R32F }) {
        if (!base) break;
        if (SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, mode.Format,
                                             D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_VERTEXTEXTURE |
                                                 D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING,
                                             D3DRTYPE_TEXTURE, f))) {
            g_press_fmt = f;
            g_press_support = 1;
            break;
        }
    }
    d3d->Release();
    if (g_press_support > 0) spdlog::info("Grass: press map in {}", g_press_fmt == D3DFMT_A16B16G16R16F ? "A16B16G16R16F" : "A32B32G32R32F");
    else spdlog::warn("Grass: no float render target the vertex shader can read with blending: the grass won't stay pressed");
    return g_press_support > 0;
}

IDirect3DTexture9* g_cut[2] = {};                  // the cut map: b the cut's height, a how much of the blade is gone
bool               g_cut_on = false;
bool               g_press_valid = false, g_cut_valid = false;   // updated last frame (else start it from nothing)
std::atomic<int>   g_cut_splats_drawn{ 0 };

bool make_pair(IDirect3DDevice9* dev, IDirect3DTexture9* (&pair)[2]) {
    if (pair[0] && pair[1]) return true;
    for (IDirect3DTexture9*& t : pair) {
        release(t);
        if (FAILED(dev->CreateTexture(kPressRes, kPressRes, 1, D3DUSAGE_RENDERTARGET, g_press_fmt, D3DPOOL_DEFAULT, &t, nullptr))) {
            release(pair[0]);
            release(pair[1]);
            return false;
        }
    }
    g_press_origin_set = false;   // (cleared on their first update)
    return true;
}

bool ensure_press(IDirect3DDevice9* dev) {
    if (!g_press_decl) {
        const D3DVERTEXELEMENT9 decl[] = {
            { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
            { 0, 8, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
            { 0, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },
            { 0, 32, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 2 },
            { 0, 48, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 3 },
            D3DDECL_END()
        };
        if (FAILED(dev->CreateVertexDeclaration(decl, &g_press_decl))) return false;
    }
    if (!make_pair(dev, g_press) || !make_pair(dev, g_cut)) {
        release(g_press[0]);
        release(g_press[1]);
        release(g_cut[0]);
        release(g_cut[1]);
        g_press_support = -1;
        spdlog::warn("Grass: can't make the press maps");
        return false;
    }
    return true;
}

// game x / z -> the map's clip space (D3D9's half-texel offset included)
void press_clip(float x, float z, const float origin[2], float out[2]) {
    const float u = (x - origin[0]) / kPressSize, v = (z - origin[1]) / kPressSize;
    out[0] = 2.0f * u - 1.0f - 1.0f / kPressRes;
    out[1] = 1.0f - 2.0f * v + 1.0f / kPressRes;
}

// one map's frame: into pair[1 - g_press_cur], from scratch (fresh) or from pair[g_press_cur] shifted with a x keep;
// then the splats: rgb lerped by their strength, a = s + a (1 - s) or, for the cut map (max_alpha), max(a, s)
int run_map(IDirect3DDevice9* dev, IDirect3DTexture9* (&pair)[2], const std::vector<Splat>& splats, bool fresh,
            const int shift[2], float keep, const float origin[2], bool max_alpha) {
    IDirect3DSurface9* dst = nullptr;
    if (FAILED(pair[1 - g_press_cur]->GetSurfaceLevel(0, &dst))) return -1;
    dev->SetRenderTarget(0, dst);
    if (fresh) {
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
    } else {
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        dev->SetPixelShader(g_press_decay);
        dev->SetTexture(0, pair[g_press_cur]);
        dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
        const float c0[4] = { static_cast<float>(shift[0]) / kPressRes, static_cast<float>(shift[1]) / kPressRes, keep, 0.0f };
        dev->SetPixelShaderConstantF(0, c0, 1);
        const float h = 1.0f / kPressRes;
        const PressVertex quad[4] = {
            { { -1.0f - h, 1.0f + h }, { 0.0f, 0.0f } }, { { 1.0f - h, 1.0f + h }, { 1.0f, 0.0f } },
            { { -1.0f - h, -1.0f + h }, { 0.0f, 1.0f } }, { { 1.0f - h, -1.0f + h }, { 1.0f, 1.0f } } };
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(PressVertex));
        dev->SetTexture(0, nullptr);
    }
    // one quad per splat over its reach
    static std::vector<PressVertex> verts;
    verts.clear();
    for (const Splat& s : splats) {
        const float reach = s.ring > 0.0f ? s.ring + s.ring_width : s.radius;
        const float lo[2] = { std::min(s.a[0], s.b[0]) - reach, std::min(s.a[1], s.b[1]) - reach };
        const float hi[2] = { std::max(s.a[0], s.b[0]) + reach, std::max(s.a[1], s.b[1]) + reach };
        if (hi[0] < origin[0] || hi[1] < origin[1] || lo[0] > origin[0] + kPressSize || lo[1] > origin[1] + kPressSize) continue;
        PressVertex v{};
        std::memcpy(v.seg, s.a, 8);
        std::memcpy(v.seg + 2, s.b, 8);
        v.p1[0] = s.radius;
        v.p1[1] = s.strength;
        v.p1[2] = s.radial;
        v.p1[3] = s.height;
        v.p2[0] = s.dir[0];
        v.p2[1] = s.dir[1];
        v.p2[2] = s.ring;
        v.p2[3] = s.ring_width;
        const float cx[4] = { lo[0], hi[0], lo[0], hi[0] }, cz[4] = { lo[1], lo[1], hi[1], hi[1] };
        PressVertex c[4];
        for (int k = 0; k < 4; ++k) {
            c[k] = v;
            c[k].w[0] = cx[k];
            c[k].w[1] = cz[k];
            press_clip(cx[k], cz[k], origin, c[k].pos);
        }
        for (const int k : { 0, 1, 2, 2, 1, 3 }) verts.push_back(c[k]);
    }
    if (!verts.empty()) {
        // the press's height first, unblended, wherever the splat reaches (the shader clips the rest): blended by the
        // strength like the other channels, a single weak splat stored a fraction of the height, and the blades' height
        // window (150 cm) then ignored it (one sword hit didn't cut; overlapping hits in a combo did)
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_BLUE);
        dev->SetPixelShader(g_press_splat);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, static_cast<UINT>(verts.size() / 3), verts.data(), sizeof(PressVertex));
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_ALPHA);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        dev->SetRenderState(D3DRS_BLENDOPALPHA, max_alpha ? D3DBLENDOP_MAX : D3DBLENDOP_ADD);
        dev->SetRenderState(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
        dev->SetRenderState(D3DRS_DESTBLENDALPHA, max_alpha ? D3DBLEND_ONE : D3DBLEND_INVSRCALPHA);
        dev->SetPixelShader(g_press_splat);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, static_cast<UINT>(verts.size() / 3), verts.data(), sizeof(PressVertex));
        dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    }
    release(dst);
    return static_cast<int>(verts.size() / 6);
}

// the frame's press and cut map updates, before the grass draws (the caller's state block puts the render states back)
void update_press(IDirect3DDevice9* dev) {
    g_press_on = g_cut_on = false;
    if ((!g_tune.press && !g_tune.cut) || !g_press_vs || !g_press_decay || !g_press_splat || !press_supported(dev) ||
        !ensure_press(dev)) {
        g_press_valid = g_cut_valid = false;
        return;
    }
    std::vector<Splat> splats, cuts;
    float centre[3];
    {
        std::lock_guard lock(g_press_mutex);
        if (!g_press_have_centre) return;
        splats.swap(g_splats);
        cuts.swap(g_cut_splats);
        std::memcpy(centre, g_press_centre, sizeof centre);
    }
    const bool clear = g_press_clear.exchange(false);
    const auto now = std::chrono::steady_clock::now();
    const float dt = g_press_time_set ? std::min(0.25f, std::chrono::duration<float>(now - g_press_time).count()) : 0.0f;
    g_press_time = now;
    g_press_time_set = true;
    const float origin[2] = { std::round(centre[0] / kPressTexel) * kPressTexel - 0.5f * kPressSize,
                              std::round(centre[2] / kPressTexel) * kPressTexel - 0.5f * kPressSize };
    int shift[2] = { 0, 0 };
    bool reset = !g_press_origin_set || clear;
    if (!reset) {
        shift[0] = static_cast<int>(std::lround((origin[0] - g_press_origin[0]) / kPressTexel));
        shift[1] = static_cast<int>(std::lround((origin[1] - g_press_origin[1]) / kPressTexel));
        if (std::abs(shift[0]) >= kPressRes || std::abs(shift[1]) >= kPressRes) reset = true;
    }

    // the targets in use (put back below)
    IDirect3DSurface9* rts[4] = {};
    IDirect3DSurface9* ds = nullptr;
    D3DVIEWPORT9 vp_saved{};
    dev->GetViewport(&vp_saved);
    for (DWORD i = 0; i < 4; ++i)
        if (FAILED(dev->GetRenderTarget(i, &rts[i]))) rts[i] = nullptr;
    dev->GetDepthStencilSurface(&ds);
    for (DWORD i = 1; i < 4; ++i)
        if (rts[i]) dev->SetRenderTarget(i, nullptr);
    dev->SetDepthStencilSurface(nullptr);
    const D3DVIEWPORT9 pv{ 0, 0, kPressRes, kPressRes, 0.0f, 1.0f };
    dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetVertexDeclaration(g_press_decl);
    dev->SetVertexShader(g_press_vs);
    int n = -1;
    if (g_tune.press) {
        n = run_map(dev, g_press, splats, reset || !g_press_valid, shift,
                    std::exp(-dt / std::max(0.05f, g_tune.press_recover)), origin, false);
        dev->SetViewport(&pv);   // (SetRenderTarget reset it to the target: the same size)
    }
    g_press_valid = n >= 0;
    g_press_splats = std::max(0, n);
    n = -1;
    if (g_tune.cut) n = run_map(dev, g_cut, cuts, reset || !g_cut_valid, shift,
                                std::exp(-3.0f * dt / std::max(0.5f, g_tune.regrow)), origin, true);
    g_cut_valid = n >= 0;
    g_cut_splats_drawn = std::max(0, n);

    dev->SetRenderTarget(0, rts[0]);
    for (DWORD i = 1; i < 4; ++i)
        if (rts[i]) dev->SetRenderTarget(i, rts[i]);
    dev->SetDepthStencilSurface(ds);
    dev->SetViewport(&vp_saved);
    for (IDirect3DSurface9*& s : rts) release(s);
    release(ds);
    g_press_cur = 1 - g_press_cur;
    g_press_origin[0] = origin[0];
    g_press_origin[1] = origin[1];
    g_press_origin_set = true;
    g_press_on = g_press_valid;
    g_cut_on = g_cut_valid;
}

void release_press() {
    release(g_press[0]);
    release(g_press[1]);
    release(g_cut[0]);
    release(g_cut[1]);
    g_press_origin_set = false;
    g_press_on = g_cut_on = false;
    g_press_valid = g_cut_valid = false;
}

// what the last frame drew (the panel)
std::atomic<int> g_drawn_clusters{ 0 }, g_drawn_blades{ 0 }, g_frames{ 0 };
std::atomic<float> g_draw_ms{ 0.0f };

bool ensure_shaders(IDirect3DDevice9* dev) {
    std::lock_guard lock(g_code_mutex);
    if (g_code_generation == g_shader_generation) return g_vs && g_ps;
    release(g_vs);
    release(g_ps);
    release(g_press_vs);
    release(g_press_decay);
    release(g_press_splat);
    release(g_ps_depth);
    g_shader_generation = g_code_generation;
    if (g_code_vs.empty() || g_code_ps.empty()) return false;
    if (FAILED(dev->CreateVertexShader(reinterpret_cast<const DWORD*>(g_code_vs.data()), &g_vs)) ||
        FAILED(dev->CreatePixelShader(reinterpret_cast<const DWORD*>(g_code_ps.data()), &g_ps))) {
        release(g_vs);
        release(g_ps);
        g_error = "CreateVertexShader / CreatePixelShader failed";
        return false;
    }
    if (!g_code_ps_depth.empty() &&
        FAILED(dev->CreatePixelShader(reinterpret_cast<const DWORD*>(g_code_ps_depth.data()), &g_ps_depth)))
        release(g_ps_depth);
    // the press map's shaders (without them the grass is drawn, just not pressed)
    if (!g_code_press_vs.empty() &&
        (FAILED(dev->CreateVertexShader(reinterpret_cast<const DWORD*>(g_code_press_vs.data()), &g_press_vs)) ||
         FAILED(dev->CreatePixelShader(reinterpret_cast<const DWORD*>(g_code_press_decay.data()), &g_press_decay)) ||
         FAILED(dev->CreatePixelShader(reinterpret_cast<const DWORD*>(g_code_press_splat.data()), &g_press_splat)))) {
        release(g_press_vs);
        release(g_press_decay);
        release(g_press_splat);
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

// The blades again into the frame's depth texture (render target 0). The scene's depth buffer can't be used: the main
// scene renders with MSAA (8x on the user's setup) and the depth texture has none, which D3D9 won't bind together. So:
// the depth texture copied first (StretchRect, same format), a depth buffer of our own (cleared to far) so the nearest
// blade wins, and ps_grass_depth discards a blade pixel that the copied scene depth says is hidden. Clusters within
// depth_distance (PostFX's AO is done by then: a dense lawn's own would turn it black). The caller's streams and vertex
// constants stay.
IDirect3DTexture9* g_depth_copy = nullptr;   // default pool: released on reset
IDirect3DSurface9* g_depth_ds = nullptr;     // default pool: released on reset
UINT               g_depth_w = 0, g_depth_h = 0;
std::atomic<int>   g_depth_state{ 0 };       // the panel: 0 off, 1 drawn, -1 couldn't
void release_depth() {
    release(g_depth_copy);
    release(g_depth_ds);
    g_depth_w = g_depth_h = 0;
}

void draw_depth(IDirect3DDevice9* dev, IDirect3DTexture9* depth, const std::vector<const Cluster*>& visible, const float eye[3]) {
    IDirect3DSurface9* target = nullptr;
    IDirect3DSurface9* copy = nullptr;
    IDirect3DSurface9* scene = nullptr;
    IDirect3DSurface9* ds = nullptr;
    D3DSURFACE_DESC td{};
    D3DVIEWPORT9 vp{};
    dev->GetViewport(&vp);
    bool ok = SUCCEEDED(depth->GetSurfaceLevel(0, &target)) && SUCCEEDED(target->GetDesc(&td)) &&
              SUCCEEDED(dev->GetRenderTarget(0, &scene));
    dev->GetDepthStencilSurface(&ds);
    if (ok && (!g_depth_copy || !g_depth_ds || g_depth_w != td.Width || g_depth_h != td.Height)) {
        release_depth();
        ok = SUCCEEDED(dev->CreateTexture(td.Width, td.Height, 1, D3DUSAGE_RENDERTARGET, td.Format, D3DPOOL_DEFAULT,
                                          &g_depth_copy, nullptr)) &&
             SUCCEEDED(dev->CreateDepthStencilSurface(td.Width, td.Height, D3DFMT_D24X8, D3DMULTISAMPLE_NONE, 0, TRUE,
                                                      &g_depth_ds, nullptr));
        if (ok) { g_depth_w = td.Width; g_depth_h = td.Height; }
        else release_depth();
    }
    ok = ok && SUCCEEDED(g_depth_copy->GetSurfaceLevel(0, &copy)) &&
         SUCCEEDED(dev->StretchRect(target, nullptr, copy, nullptr, D3DTEXF_NONE));
    if (ok) {
        dev->SetRenderTarget(0, target);
        dev->SetDepthStencilSurface(g_depth_ds);
        const D3DVIEWPORT9 full{ 0, 0, td.Width, td.Height, 0.0f, 1.0f };
        dev->SetViewport(&full);
        dev->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
        dev->SetTexture(1, g_depth_copy);   // the scene's depth (point, as the colour pass set s1)
        const float c4[4] = { 1.0f / td.Width, 1.0f / td.Height, 0.0f, 0.0f };
        dev->SetPixelShaderConstantF(4, c4, 1);
        dev->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
        dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        dev->SetPixelShader(g_ps_depth);
        for (const Cluster* c : visible) {
            if (box_distance(c->lo, c->hi, eye) > g_tune.depth_distance) continue;
            dev->SetVertexShaderConstantF(10, c->box, 2);
            dev->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | (c->vcount / 8));
            dev->SetStreamSource(1, g_vbs[c->piece], c->first * kBladeStride, kBladeStride);
            dev->SetStreamSourceFreq(1, D3DSTREAMSOURCE_INSTANCEDATA | 1u);
            dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 8, 0, 6);
        }
        dev->SetTexture(1, nullptr);
        dev->SetRenderTarget(0, scene);
        dev->SetDepthStencilSurface(ds);
        dev->SetViewport(&vp);
    }
    if (g_depth_state.exchange(ok ? 1 : -1) != (ok ? 1 : -1))
        spdlog::info("Grass: depth pass {} ({}x{})", ok ? "drawn" : "couldn't be drawn", td.Width, td.Height);
    release(target);
    release(copy);
    release(scene);
    release(ds);
}

void draw(IDirect3DDevice9* dev) {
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
    update_press(dev);

    const float time = wind::time();             // the wind clock: the gusts and flutter stop with the game
    const wind::Global air = wind::global();
    const float yaw = air.yaw * 3.14159265f / 180.0f;
    float push[kMaxPush][4];
    int push_count = 0;
    {
        std::lock_guard lock(g_push_mutex);
        std::memcpy(push, g_push, sizeof push);
        push_count = g_push_count;
    }
    const float c4[4] = { eye[0], eye[1], eye[2], time };
    const float c5[4] = { std::cos(yaw), std::sin(yaw), air.speed * kBendPerCms, 1.0f };
    const float c6[4] = { air.wavelength, air.travel, g_tune.flutter, g_tune.flutter_rate };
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
    // the press map (vertex texture 0)
    const float c32[4] = { g_press_origin[0], g_press_origin[1], 1.0f / kPressSize, (g_press_on || g_cut_on) ? 1.0f : 0.0f };
    const float c33[4] = { g_tune.press_bend, 150.0f, g_cut_on ? 1.0f : 0.0f, g_press_on ? 1.0f : 0.0f };
    dev->SetVertexShaderConstantF(32, c32, 1);
    dev->SetVertexShaderConstantF(33, c33, 1);
    dev->SetTexture(D3DVERTEXTEXTURESAMPLER0, g_press_on ? g_press[g_press_cur] : nullptr);
    dev->SetTexture(D3DVERTEXTEXTURESAMPLER1, g_cut_on ? g_cut[g_press_cur] : nullptr);
    for (const DWORD s : { D3DVERTEXTEXTURESAMPLER0, D3DVERTEXTEXTURESAMPLER1 }) {
        dev->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        dev->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    }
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
    if (g_tune.depth && g_ps_depth) draw_depth(dev, depth, visible, eye);
    dev->SetStreamSourceFreq(0, 1);
    dev->SetStreamSourceFreq(1, 1);
    dev->SetStreamSource(1, nullptr, 0, 0);
    dev->SetTexture(0, nullptr);   // (the state block below puts back the game's own)
    dev->SetTexture(1, nullptr);
    dev->SetTexture(D3DVERTEXTEXTURESAMPLER0, nullptr);
    dev->SetTexture(D3DVERTEXTEXTURESAMPLER1, nullptr);
    g_state->Apply();
    ++g_frames;
    g_draw_ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

} // namespace

namespace {
bool g_off = false;         // test switch DMC4_GRASS=0
bool g_has_grass = false;   // the room's file was read (game thread)
} // namespace

std::optional<std::string> Grass::on_initialize() {
    const char* const off_switch = test_switch("DMC4_GRASS");
    g_off = off_switch && std::atoi(off_switch) == 0;
    if (g_off) return Mod::on_initialize();
    post_fx::add_opaque_callback(&draw);
    if (frame_hooks::install()) frame_hooks::add(frame_hooks::FRAME_END, &make_fx, nullptr, "Grass");
    else spdlog::warn("Grass: no FRAME_END hook: cut grass effects are off");
    return Mod::on_initialize();
}

void Grass::on_frame(fmilliseconds& dt) {
    if (g_off) return;
    sArea* area = devil4_sdk::get_sArea();
    aRoom* room = area ? area->aRoomPtr : nullptr;
    const int room_no = room ? room->room_no : -1;
    if (room_no != g_room || g_reload.exchange(false)) {
        if (room_no != g_room) {
            g_press_clear = true;
            g_falls.clear();
            g_gusts.clear();
            g_cut_fx.clear();
            std::error_code ec;
            g_fx_cut = std::filesystem::exists(std::string("nativePC\\") + kFxCut + ".efl", ec);
            g_fx_burst = std::filesystem::exists(std::string("nativePC\\") + kFxBurst + ".efl", ec);
            if (const char* fx = test_switch("DMC4_GRASS_FX")) {
                g_fx_override = fx;
                g_fx_cut = g_fx_burst = true;
            }
        }
        g_room = room_no;
        std::shared_ptr<GrassFile> f = room_no >= 0 ? load_file(room_no) : std::make_shared<GrassFile>();
        g_has_grass = room_no >= 0 && f->error.empty();
        static bool s_compile_asked = false;
        if (g_has_grass && !s_compile_asked) s_compile_asked = g_want_compile = true;
        if (room_no >= 0) {
            if (f->error.empty())
                spdlog::info("Grass: {}: {} blades in {} clusters", f->path, f->vcount / 8, f->clusters.size());
            // the room's wind: its grass's breeze, else calm (only undoing what grass set)
            if (f->error.empty()) {
                wind::set_global(kRoomWind);
                g_set_wind = true;
                spdlog::info("Grass: the room's wind: {:.0f} cm/s toward {:.0f} deg (shared with cloth)", kRoomWind.speed, kRoomWind.yaw);
            }
            else if (g_set_wind) { wind::Global calm = wind::global(); calm.speed = 0.0f; wind::set_global(calm); g_set_wind = false; }
            else if (f->error != "no file")
                spdlog::error("Grass: {}: {}", f->path, f->error);
        }
        g_cells = std::move(f->cells);   // (game thread only)
        f->cells.clear();
        std::lock_guard lock(g_file_mutex);
        g_pending = f;
        g_shown = f;
    }
    if (g_want_compile && !g_compiling) start_compile();
    if (!g_has_grass) return;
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
    std::vector<std::pair<uintptr_t, bool>> actors;   // the press map's: players first, then the enemies
    for (int i = 0; i < n; ++i)
        if (const uintptr_t p = player_info::player(i)) actors.push_back({ p, true });
    if ((g_tune.enemies || g_tune.press) && count > 0) {
        if (!g_dti_looked) {
            g_dti_player = debug_server::mem::find_dti("uPlayer");
            g_dti_enemy = debug_server::mem::find_dti("uEnemy");
            g_dti_looked = true;
        }
        struct Near { float d2; float p[3]; uintptr_t u; };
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
                        enemies.push_back({ dx * dx + dy * dy + dz * dz, { q[0], q[1], q[2] }, u });
                    }
                }
                u = next;
            }
        }
        std::sort(enemies.begin(), enemies.end(), [](const Near& a, const Near& b) { return a.d2 < b.d2; });
        for (const Near& e : enemies) actors.push_back({ e.u, false });
        for (const Near& e : enemies) {
            if (!g_tune.enemies || count >= kMaxPush) break;
            push[count][0] = e.p[0];
            push[count][1] = e.p[1];
            push[count][2] = e.p[2];
            push[count][3] = g_tune.push_radius;
            ++count;
        }
    }
    if (g_tune.press) gather_press(actors);
    // test switch DMC4_GRASS_FX_TEST: the cut effect 1.5 m along +x of player 1 (turned so it throws along game +x) and the burst 1.5 m
    // along -x, in turn every 60 frames, so a camera can watch them alone
    static const bool fx_test = test_switch("DMC4_GRASS_FX_TEST") != nullptr;
    static uint32_t fx_test_frame = 0;
    if (fx_test && !actors.empty() && ++fx_test_frame % 60 == 0) {
        const float* p = reinterpret_cast<const float*>(actors[0].first + 0x30);
        if ((fx_test_frame / 60) % 2) spawn_fx(kFxCut, p[0] + 150.0f, p[1], p[2], 1.5707963f);   // turned to fly along +x
        else spawn_fx(kFxBurst, p[0] - 150.0f, p[1], p[2], 0.0f);
    }
    std::lock_guard lock(g_push_mutex);
    std::memcpy(g_push, push, sizeof push);
    g_push_count = count;
}

void Grass::on_reset() {
    // the blades are in default-pool buffers: they go with the device, and the file is read again for the new one
    if (!g_vbs.empty()) g_reload = true;
    release_blades();
    release_press();
    release_depth();
    release(g_copy);
    release(g_state);
    g_copy_w = g_copy_h = 0;
}

void Grass::on_gui_frame(int display) {   // tuning, with Dev tools on (GuiFunctions); not saved
    if (g_off) {
        ImGui::TextDisabled(_("Off for this run (DMC4_GRASS=0)"));
        return;
    }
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
    {
        wind::Global air = wind::global();
        bool changed = ImGui::SliderFloat(_("Wind"), &air.speed, 0.0f, 1200.0f, "%.0f cm/s");
        ImGui::SameLine();
        help_marker(_("The room's wind, shared with cloth (chains with drag sway in it too). A room with grass starts with "
                      "a light breeze."));
        changed |= ImGui::SliderFloat(_("Wind direction"), &air.yaw, -180.0f, 180.0f, "%.0f deg");
        if (changed) wind::set_global(air);
    }
    ImGui::SliderFloat(_("Push by characters"), &g_tune.push, 0.0f, 2.5f, "%.2f");
    ImGui::Checkbox(_("Enemies push it too"), &g_tune.enemies);
    ImGui::Checkbox(_("Combat flattens the grass"), &g_tune.press);
    ImGui::SameLine();
    help_marker(_("Footsteps, attacks that sweep near the ground and landings press the grass flat, and it stands up "
                  "again over a second or two. Needs a graphics card that reads float textures in the vertex shader."));
    if (g_tune.press) {
        ImGui::SliderFloat(_("Stands up again in"), &g_tune.press_recover, 0.1f, 3.0f, "%.2f s");
        ImGui::TextDisabled(_("Press map: %s, %d splats last frame"), g_press_on ? _("on") : _("off"), g_press_splats.load());
    }
    ImGui::Checkbox(_("Seen by outlines and soft particles"), &g_tune.depth);
    ImGui::SameLine();
    help_marker(_("Draws the near blades into the frame's depth too, so ink outlines are drawn round them and smoke fades "
                  "softly where it meets them. Ambient occlusion and contact shadows always leave the grass out."));
    if (g_tune.depth) {
        ImGui::SliderFloat(_("Up to"), &g_tune.depth_distance, 300.0f, 4000.0f, "%.0f cm");
        if (g_depth_state.load() < 0) ImGui::TextDisabled(_("Not drawn: couldn't make its targets"));
    }
    ImGui::Checkbox(_("Swords cut the grass"), &g_tune.cut);
    ImGui::SameLine();
    help_marker(_("Sword swings low enough to reach the grass cut it short, and it grows back; cut grass flies away if the "
                  "effects nativePC\\effect\\efl\\grass\\grass_cut.efl / grass_burst.efl are there."));
    if (g_tune.cut) {
        ImGui::SliderFloat(_("Grows back in"), &g_tune.regrow, 1.0f, 60.0f, "%.0f s");
        ImGui::TextDisabled(_("Cut map: %s, %d cuts last frame; effects: cut %s, burst %s"), g_cut_on ? _("on") : _("off"),
                            g_cut_splats_drawn.load(), g_fx_cut ? _("found") : _("missing"), g_fx_burst ? _("found") : _("missing"));
    }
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

void Grass::on_config_load(const utility::Config&) {   // (no settings: an old cfg's `grass` key isn't read)
    // test runs write the tuning through the debug server (logged here, as PbrLite does: the same line from on_initialize didn't reach the server's log)
    static bool s_logged = false;
    if (!s_logged) spdlog::info("Grass: tuning at {} ({} bytes)", static_cast<void*>(&g_tune), sizeof g_tune);
    s_logged = true;
}
