#include "Decals.hpp"
#include "../postfx/PostFX.hpp"
#include "../postfx/Tags.hpp"
#include "../shader_file.hpp"
#include "../debug_server/Memory.hpp"
#include "../../ModFramework.hpp"
#include "../../sdk/Devil4.hpp"
#include "../../sdk/FrameHooks.hpp"
#include "../../sdk/Schedulers.hpp"
#include "../../sdk/sMediator.hpp"
#include <d3d9.h>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

namespace decals {
namespace {

template <class T> T& at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

constexpr uintptr_t kRenderInstance = 0x00E552D8;   // sRender::mpInstance
constexpr uintptr_t kDepthTexture = 0x1700C, kTexD3D = 0x10;
constexpr uintptr_t kModelResource = 0xA30;         // uModel::mpRModel
constexpr uintptr_t kJointCount = 0x2E0, kJoints = 0x2E4, kJointTable = 0x2E8, kJointSize = 0x90, kJointWorld = 0x50;
constexpr uintptr_t kTextureDti = 0xEAD680, kResourceTexture = 0xCC;   // rTexture::DTI; rTexture::mpTexture (cTrans::Texture)
constexpr const char* kSourcePath = "nativePC\\shader\\decals\\decals.hlsl";
constexpr float kSeen = 4500.0f, kSeenFade = 1500.0f;   // cm: farther marks aren't drawn, the last stretch fading (fog comes over them)
constexpr float kPushedOut = 30.0f;                     // frames the oldest takes to go when there are too many
const char kEmbedded[] =
#include "decals.inc"
    ;

// a model's joint as its latest draws had it: the first and last draw (tags) with that pose
struct Pose { uint32_t first = 0, last = 0; float world[16] = {}; };
struct Mark {
    Decal decal;                     // on a model: pos, normal, along (side, up) are the joint's, else the world's
    Pose poses[4];                   // on a model: the newest at `newest`
    int newest = 0;
    uintptr_t dti = 0;               // on a model: its class, to see it still is that
    float side[3], up[3];
    IDirect3DTexture9* picture;
    float age;
    int id;
};
std::mutex g_mutex;                  // the marks: the game thread adds and ages them, the drawing thread reads
std::deque<Mark> g_marks;
int g_next = 1;
std::atomic<int> g_on_models{0};     // marks on models, for the draw listener's quick way out
uint32_t g_room = 0xFFFFFFFF;
std::unordered_map<std::string, uintptr_t> g_pictures;   // rTexture by path, held for good (a few)

// ---- the shaders ----
struct Blob : IUnknown {
    virtual void* STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
};
using Compile = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, Blob**, Blob**);
std::mutex g_code_mutex;
std::vector<uint8_t> g_code_vs, g_code_ps;
std::atomic<bool> g_want_compile{true}, g_compiling{false}, g_fresh{false};

bool compile_one(Compile fn, const std::string& source, const char* entry, const char* profile, std::vector<uint8_t>& out) {
    Blob *code = nullptr, *errors = nullptr;
    const HRESULT result = fn(source.data(), source.size(), "decals.hlsl", nullptr, nullptr, entry, profile, 1u << 15, 0, &code, &errors);
    if (FAILED(result)) spdlog::error("Decals: {}: {}", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "D3DCompile failed");
    if (errors) errors->Release();
    if (FAILED(result) || !code) return false;
    const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
    out.assign(bytes, bytes + code->GetBufferSize());
    code->Release();
    return true;
}
void start_compile() {
    g_want_compile = false;
    g_compiling = true;
    std::thread([] {
        const HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
        const auto fn = dll ? reinterpret_cast<Compile>(GetProcAddress(dll, "D3DCompile")) : nullptr;
        std::string source = kEmbedded;
        if (std::ifstream file(kSourcePath, std::ios::binary); file) {
            std::stringstream text;
            text << file.rdbuf();
            if (!text.str().empty()) source = text.str();
        }
        std::vector<uint8_t> vs, ps;
        if (fn && compile_one(fn, source, "vs_decal", "vs_3_0", vs) && compile_one(fn, source, "ps_decal", "ps_3_0", ps)) {
            std::lock_guard lock(g_code_mutex);
            g_code_vs = std::move(vs);
            g_code_ps = std::move(ps);
            g_fresh = true;
        }
        g_compiling = false;
    }).detach();
}
const bool g_listed = shader_file::add({"Decals", kSourcePath, kEmbedded, [] { g_want_compile = true; }, 6});

// ---- the drawing thread ----
IDirect3DVertexShader9* g_vs = nullptr;
IDirect3DPixelShader9* g_ps = nullptr;
IDirect3DVertexDeclaration9* g_decl = nullptr;
IDirect3DTexture9* g_takes = nullptr;               // 256 x 1, managed
IDirect3DStateBlock9* g_state = nullptr;            // released on reset
uint8_t g_takes_now[256] = {};
template <class T> void release(T*& object) { if (object) { object->Release(); object = nullptr; } }

bool ready(IDirect3DDevice9* dev) {
    if (g_fresh) {
        std::lock_guard lock(g_code_mutex);
        g_fresh = false;
        release(g_vs);
        release(g_ps);
        dev->CreateVertexShader(reinterpret_cast<const DWORD*>(g_code_vs.data()), &g_vs);
        dev->CreatePixelShader(reinterpret_cast<const DWORD*>(g_code_ps.data()), &g_ps);
    }
    if (g_want_compile && !g_compiling) start_compile();
    if (!g_decl) {
        const D3DVERTEXELEMENT9 elements[] = {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0}, D3DDECL_END()};
        dev->CreateVertexDeclaration(elements, &g_decl);
    }
    if (!g_takes) dev->CreateTexture(256, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_takes, nullptr);
    return g_vs && g_ps && g_decl && g_takes;
}

// Which object IDs marks may lie on: what has none, and the stage's own models, by the folder their file is in (a room's
// floor and walls are plain uDevil4Models, the class coats and weapons have too)
bool takes_marks(uintptr_t unit) {
    if (!unit) return true;
    std::string path = schedulers::path_of(debug_server::mem::rd_ptr(unit + kModelResource));
    for (char& letter : path) letter = letter == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
    return path.rfind("scr\\", 0) == 0;
}
void update_takes() {
    uint8_t takes[256];
    for (int id = 0; id < 256; ++id) takes[id] = takes_marks(tags::unit_of(static_cast<uint8_t>(id))) ? 255 : 0;
    if (std::memcmp(takes, g_takes_now, sizeof takes) == 0) return;
    D3DLOCKED_RECT locked;
    if (FAILED(g_takes->LockRect(0, &locked, nullptr, 0))) return;
    for (int id = 0; id < 256; ++id) static_cast<uint32_t*>(locked.pBits)[id] = 0x01010101u * takes[id];
    g_takes->UnlockRect(0);
    std::memcpy(g_takes_now, takes, sizeof takes);
}

bool inverse(const float* m, float* out) {
    float a[4][8];
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 8; ++column) a[row][column] = column < 4 ? m[row * 4 + column] : (column - 4 == row ? 1.0f : 0.0f);
    for (int column = 0; column < 4; ++column) {
        int pivot = column;
        for (int row = column + 1; row < 4; ++row) if (std::fabs(a[row][column]) > std::fabs(a[pivot][column])) pivot = row;
        if (std::fabs(a[pivot][column]) < 1e-12f) return false;
        std::swap_ranges(a[pivot], a[pivot] + 8, a[column]);
        const float scale = 1.0f / a[column][column];
        for (float& value : a[column]) value *= scale;
        for (int row = 0; row < 4; ++row) {
            if (row == column) continue;
            const float share = a[row][column];
            for (int k = 0; k < 8; ++k) a[row][k] -= share * a[column][k];
        }
    }
    for (int row = 0; row < 4; ++row) for (int column = 0; column < 4; ++column) out[row * 4 + column] = a[row][column + 4];
    return true;
}

float dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// a joint's world matrix (rows, the place last), by its number; nullptr = the model has none such
const float* joint_world(uintptr_t model, int number) {
    const uint8_t* table = at<const uint8_t*>(model, kJointTable);
    const uintptr_t joints = at<uintptr_t>(model, kJoints);
    if (number < 0 || number > 254 || !table || !joints || table[number] >= at<uint32_t>(model, kJointCount)) return nullptr;
    return reinterpret_cast<const float*>(joints + table[number] * kJointSize + kJointWorld);
}
void to_joint(const float* world, const float* way, float* out) {     // a direction
    float local[3];
    for (int row = 0; row < 3; ++row) local[row] = dot(way, world + 4 * row) / std::max(dot(world + 4 * row, world + 4 * row), 1e-6f);
    std::copy(local, local + 3, out);
}
void from_joint(const float* world, const float* way, float* out) {   // a direction, unit
    for (int axis = 0; axis < 3; ++axis) out[axis] = way[0] * world[axis] + way[1] * world[4 + axis] + way[2] * world[8 + axis];
    const float length = std::max(std::sqrt(dot(out, out)), 1e-6f);
    for (int axis = 0; axis < 3; ++axis) out[axis] /= length;
}

// a model draws (the thread that builds its commands): its marks' joints as they are in this draw
void on_drawn(uintptr_t unit, uint32_t number) {
    if (g_on_models.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard lock(g_mutex);
    for (Mark& mark : g_marks) {
        if (mark.decal.model != unit) continue;
        const float* world = joint_world(unit, mark.decal.joint);
        if (!world) continue;
        Pose& now = mark.poses[mark.newest];
        if (now.last != 0 && std::memcmp(now.world, world, sizeof now.world) == 0) { now.last = number; continue; }
        mark.newest = (mark.newest + 1) % 4;
        Pose& next = mark.poses[mark.newest];
        std::memcpy(next.world, world, sizeof next.world);
        next.first = next.last = number;
    }
}
// the pose the picture shows: the one whose draws hold the replayed one, else the nearest before it
const Pose* shown_pose(const Mark& mark, uint32_t replayed) {
    const Pose* best = nullptr;
    for (const Pose& pose : mark.poses) {
        if (pose.last == 0 || static_cast<int32_t>(replayed - pose.first) < 0) continue;
        if (!best || static_cast<int32_t>(pose.first - best->first) > 0) best = &pose;
    }
    return best;
}

void draw(IDirect3DDevice9* dev) {
    static std::vector<Mark> marks;
    {
        std::lock_guard lock(g_mutex);
        marks.assign(g_marks.begin(), g_marks.end());
    }
    if (marks.empty() || !ready(dev)) return;
    const uintptr_t render = *reinterpret_cast<uintptr_t*>(kRenderInstance);
    const uintptr_t depth_object = render ? at<uintptr_t>(render, kDepthTexture) : 0;
    IDirect3DTexture9* depth = depth_object ? at<IDirect3DTexture9*>(depth_object, kTexD3D) : nullptr;
    // this frame's view-projection: the last opaque draw's gXfViewProj
    float vp[16], back[16];
    if (!depth || FAILED(dev->GetVertexShaderConstantF(0, vp, 4)) || (vp[12] == 0.0f && vp[13] == 0.0f && vp[14] == 0.0f)) return;
    if (!inverse(vp, back)) return;
    if (!g_state && FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_state))) return;
    D3DSURFACE_DESC size{};
    IDirect3DSurface9* scene = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &scene)) || !scene) return;
    scene->GetDesc(&size);
    scene->Release();
    g_state->Capture();
    update_takes();
    static bool told = false;
    if (!told) {
        told = true;
        spdlog::info("Decals: drawing, {} object IDs take marks", std::count(g_takes_now + 1, g_takes_now + 256, uint8_t{255}));
    }

    dev->SetVertexDeclaration(g_decl);
    dev->SetVertexShader(g_vs);
    dev->SetPixelShader(g_ps);
    for (const auto& [state, value] : std::initializer_list<std::pair<D3DRENDERSTATETYPE, DWORD>>{
             {D3DRS_ZENABLE, D3DZB_FALSE}, {D3DRS_ZWRITEENABLE, FALSE}, {D3DRS_STENCILENABLE, FALSE}, {D3DRS_CULLMODE, D3DCULL_NONE},
             {D3DRS_ALPHATESTENABLE, FALSE}, {D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_SRGBWRITEENABLE, FALSE}, {D3DRS_FOGENABLE, FALSE},
             {D3DRS_CLIPPLANEENABLE, 0}, {D3DRS_FILLMODE, D3DFILL_SOLID}, {D3DRS_COLORWRITEENABLE, 7}, {D3DRS_ALPHABLENDENABLE, TRUE},
             {D3DRS_SEPARATEALPHABLENDENABLE, FALSE}, {D3DRS_BLENDOP, D3DBLENDOP_ADD}, {D3DRS_SRCBLEND, D3DBLEND_DESTCOLOR},   // twice the product
            
             {D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR}})
        dev->SetRenderState(state, value);
    for (DWORD stage = 0; stage < 3; ++stage) {
        const bool picture = stage == 1;
        dev->SetSamplerState(stage, D3DSAMP_MINFILTER, picture ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        dev->SetSamplerState(stage, D3DSAMP_MAGFILTER, picture ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        dev->SetSamplerState(stage, D3DSAMP_MIPFILTER, D3DTEXF_NONE);   // (the uv jumps at a mark's edge: mips would show a seam)
        dev->SetSamplerState(stage, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(stage, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(stage, D3DSAMP_SRGBTEXTURE, FALSE);
    }
    dev->SetTexture(0, depth);
    dev->SetTexture(2, g_takes);
    dev->SetPixelShaderConstantF(0, back, 4);
    const float screen[4] = {1.0f / size.Width, 1.0f / size.Height, 0.0f, 0.0f};
    dev->SetPixelShaderConstantF(4, screen, 1);
    const float far_eye = back[14];                         // the eye: what the clip point (0, 0, 1, 0) comes from
    const float eye[4] = {back[2] / far_eye, back[6] / far_eye, back[10] / far_eye, 0.0f};
    dev->SetPixelShaderConstantF(11, eye, 1);

    for (Mark& mark : marks) {
        Decal& decal = mark.decal;
        float only = -1.0f;                                 // the one object ID it lies on
        if (decal.model) {
            const uint8_t id = tags::id_of(decal.model);
            const Pose* pose = id ? shown_pose(mark, tags::replayed(id)) : nullptr;
            if (!pose) continue;
            only = id / 255.0f;
            const float* world = pose->world;
            float place[3];
            for (int axis = 0; axis < 3; ++axis)
                place[axis] = decal.pos[0] * world[axis] + decal.pos[1] * world[4 + axis] + decal.pos[2] * world[8 + axis] + world[12 + axis];
            std::copy(place, place + 3, decal.pos);
            float side[3], up[3], out[3];
            from_joint(world, mark.side, side);
            from_joint(world, mark.up, up);
            from_joint(world, decal.normal, out);
            std::copy(side, side + 3, mark.side);
            std::copy(up, up + 3, mark.up);
            std::copy(out, out + 3, decal.normal);
        }
        const float left = decal.life - mark.age;
        float opacity = decal.opacity * std::clamp(left / std::max(decal.fade, 1.0f), 0.0f, 1.0f);
        const float grown = decal.grow > 0.0f ? std::min(mark.age / decal.grow, 1.0f) : 1.0f;
        const float spread = decal.start_size + (1.0f - decal.start_size) * (1.0f - (1.0f - grown) * (1.0f - grown));
        const float half[3] = {decal.half[0] * spread, decal.half[1] * spread, decal.depth};
        const float* axes[3] = {mark.side, mark.up, decal.normal};
        // the part of the screen its box covers
        float low[2] = {1.0f, 1.0f}, high[2] = {-1.0f, -1.0f}, nearest = 1e9f;
        bool behind = false;
        for (int corner = 0; corner < 8; ++corner) {
            float point[4] = {decal.pos[0], decal.pos[1], decal.pos[2], 1.0f};
            for (int axis = 0; axis < 3; ++axis)
                for (int k = 0; k < 3; ++k) point[k] += axes[axis][k] * half[axis] * ((corner >> axis) & 1 ? 1.0f : -1.0f);
            const float w = dot(point, vp + 12) + vp[15];
            nearest = std::min(nearest, w);
            if (w < 5.0f) { behind = true; continue; }
            for (int k = 0; k < 2; ++k) {
                const float place = (dot(point, vp + 4 * k) + vp[4 * k + 3]) / w;
                low[k] = std::min(low[k], place);
                high[k] = std::max(high[k], place);
            }
        }
        if (behind) {
            if (nearest < -kSeen || (low[0] > high[0])) continue;   // all of it is behind the camera
            low[0] = low[1] = -1.0f;
            high[0] = high[1] = 1.0f;
        }
        for (int k = 0; k < 2; ++k) { low[k] = std::max(low[k], -1.0f); high[k] = std::min(high[k], 1.0f); }
        opacity *= std::clamp((kSeen - nearest) / kSeenFade, 0.0f, 1.0f);
        if (low[0] >= high[0] || low[1] >= high[1] || opacity < 0.004f) continue;

        float rows[6][4];
        for (int axis = 0; axis < 3; ++axis) {
            for (int k = 0; k < 3; ++k) rows[axis][k] = axes[axis][k] / half[axis];
            rows[axis][3] = dot(decal.pos, rows[axis]);
        }
        const float uv[4] = {decal.uv[0], decal.uv[1], decal.uv[2] - decal.uv[0], decal.uv[3] - decal.uv[1]};
        std::memcpy(rows[3], uv, sizeof uv);
        const float colour[4] = {decal.colour[0], decal.colour[1], decal.colour[2], opacity};
        std::memcpy(rows[4], colour, sizeof colour);
        const float normal[4] = {decal.normal[0], decal.normal[1], decal.normal[2], only};
        std::memcpy(rows[5], normal, sizeof normal);
        dev->SetPixelShaderConstantF(5, rows[0], 6);
        dev->SetTexture(1, mark.picture);
        const float quad[4][4] = {{low[0], high[1], 0.5f, 1.0f}, {high[0], high[1], 0.5f, 1.0f}, {low[0], low[1], 0.5f, 1.0f}, {high[0], low[1], 0.5f, 1.0f}};
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof quad[0]);
    }
    g_state->Apply();
}

// ---- the game thread ----
void on_frame(void*) {
    const sMediator* mediator = devil4_sdk::get_sMediator();
    const uint32_t room = mediator ? mediator->roomID : 0xFFFFFFFF;
    std::lock_guard lock(g_mutex);
    if (room != g_room) {
        g_room = room;
        g_marks.clear();
    }
    for (Mark& mark : g_marks) {
        mark.age += 1.0f;
        if (mark.decal.model && debug_server::mem::dti_of(mark.decal.model) != mark.dti) mark.age = mark.decal.life;   // it is gone
    }
    while (!g_marks.empty() && g_marks.front().age >= g_marks.front().decal.life) g_marks.pop_front();
    g_marks.erase(std::remove_if(g_marks.begin(), g_marks.end(), [](const Mark& mark) { return mark.age >= mark.decal.life; }), g_marks.end());
    g_on_models = static_cast<int>(std::count_if(g_marks.begin(), g_marks.end(), [](const Mark& mark) { return mark.decal.model != 0; }));
}

IDirect3DTexture9* picture_of(const std::string& path) {
    auto found = g_pictures.find(path);
    if (found == g_pictures.end()) {
        std::string name = path;
        const uintptr_t resource = reinterpret_cast<uintptr_t>(devil4_sdk::get_stuff_from_files(reinterpret_cast<MtDTI*>(kTextureDti), name.data(), 1));
        if (!resource) spdlog::warn("Decals: no texture {}", path);
        found = g_pictures.emplace(path, resource).first;
    }
    const uintptr_t texture = found->second ? at<uintptr_t>(found->second, kResourceTexture) : 0;
    return texture ? at<IDirect3DTexture9*>(texture, kTexD3D) : nullptr;
}

} // namespace

bool install() {
    static const bool installed = [] {
        if (!frame_hooks::install() || frame_hooks::add(frame_hooks::FRAME_END, &on_frame, nullptr, "Decals") <= 0) return false;
        post_fx::add_opaque_callback(&draw);
        tags::on_drawn(&on_drawn);
        return true;
    }();
    return installed;
}

int add(const Decal& wanted) {
    if (!install()) return 0;
    Mark mark{wanted};
    Decal& decal = mark.decal;
    mark.picture = picture_of(decal.texture);
    if (!mark.picture) return 0;
    const float length = std::sqrt(dot(decal.normal, decal.normal));
    if (length < 1e-4f) return 0;
    for (float& value : decal.normal) value /= length;
    const float lean = dot(decal.along, decal.normal);
    for (int k = 0; k < 3; ++k) mark.up[k] = decal.along[k] - decal.normal[k] * lean;
    float up_length = std::sqrt(dot(mark.up, mark.up));
    if (up_length < 1e-3f) {                                 // along the normal: any way
        const float other[3] = {std::fabs(decal.normal[0]) < 0.9f ? 1.0f : 0.0f, 0.0f, std::fabs(decal.normal[0]) < 0.9f ? 0.0f : 1.0f};
        const float off = dot(other, decal.normal);
        for (int k = 0; k < 3; ++k) mark.up[k] = other[k] - decal.normal[k] * off;
        up_length = std::sqrt(dot(mark.up, mark.up));
    }
    for (float& value : mark.up) value /= up_length;
    for (int k = 0; k < 3; ++k) mark.side[k] = mark.up[(k + 1) % 3] * decal.normal[(k + 2) % 3] - mark.up[(k + 2) % 3] * decal.normal[(k + 1) % 3];
    mark.age = 0.0f;
    if (decal.model) {
        mark.dti = debug_server::mem::dti_of(decal.model);
        if (!mark.dti || !debug_server::mem::dti_is_a(mark.dti, "umodel")) return 0;
        const float* world = joint_world(decal.model, decal.joint);
        if (!world) return 0;
        const float from[3] = {decal.pos[0] - world[12], decal.pos[1] - world[13], decal.pos[2] - world[14]};
        to_joint(world, from, decal.pos);
        to_joint(world, mark.side, mark.side);
        to_joint(world, mark.up, mark.up);
        to_joint(world, decal.normal, decal.normal);
    }
    std::lock_guard lock(g_mutex);
    if (decal.model) {                                       // the oldest on it makes room
        const auto on_it = [&](const Mark& other) { return other.decal.model == decal.model; };
        if (std::count_if(g_marks.begin(), g_marks.end(), on_it) >= kMostOnModel)
            g_marks.erase(std::find_if(g_marks.begin(), g_marks.end(), on_it));
        g_on_models.fetch_add(1);
    }
    mark.id = g_next++;
    if (static_cast<int>(g_marks.size()) >= kMost) g_marks.pop_front();
    if (static_cast<int>(g_marks.size()) >= kMost - 16) {    // nearly full: the oldest starts to go
        for (Mark& old : g_marks) {
            if (old.decal.life - old.age <= kPushedOut) continue;
            old.decal.life = old.age + kPushedOut;
            old.decal.fade = kPushedOut;
            break;
        }
    }
    g_marks.push_back(std::move(mark));
    return g_marks.back().id;
}

void clear() {
    std::lock_guard lock(g_mutex);
    g_marks.clear();
}

void forget_model(uintptr_t model) {
    std::lock_guard lock(g_mutex);
    g_marks.erase(std::remove_if(g_marks.begin(), g_marks.end(), [&](const Mark& mark) { return model && mark.decal.model == model; }), g_marks.end());
}

void on_reset() { release(g_state); }

} // namespace decals
