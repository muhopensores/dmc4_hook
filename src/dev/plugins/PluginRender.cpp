#include "PluginRender.hpp"
#include "PluginHost.hpp"
#include "../../../plugin_sdk/include/dmc4_plugin.h"
#include "../postfx/PostFX.hpp"
#include "../decals/Decals.hpp"
#include "../../ModFramework.hpp"
#include "../../sdk/Cam.hpp"
#include <d3d9.h>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

// api->render (version 9). Callbacks are kept here, run on the drawing thread through run_guarded (a crash stops the
// plugin, which drops its callbacks: a stopped plugin's are skipped and pruned). Points:
//   on_device:  the first Present with a device (or at once on registration if that has passed);
//   on_reset:   ModFramework's reset (before the device resets);
//   on_opaque:  PostFX's opaque callback (the first main-scene tag of the TRANSPARENT pass): the view-projection is
//               read there from vertex constants c0-c3, as Grass does (the last opaque draw's gXfViewProj);
//   on_present: Plugins::on_frame, in the Present hook before dmc4_hook's menu draws.

namespace plugins {
namespace {

constexpr uintptr_t kRenderInstance = 0x00E552D8;   // sRender::mpInstance
constexpr uintptr_t kCameraInstance = 0x00E552D4;   // sCamera::mpInstance
constexpr uintptr_t kDevice = 0x34;                 // sRender: IDirect3DDevice9*
constexpr uintptr_t kDepthTexture = 0x1700C;        // sRender: the frame's depth texture (a cTrans texture)
constexpr uintptr_t kTexD3D = 0x10;                 // cTrans texture: IDirect3DTexture9*

enum Kind { kDevice_ = 0, kReset, kOpaque, kPresent };

struct Cb {
    int id;
    dmc4_plugin* owner;
    Kind kind;
    dmc4_render_callback fn;
    void* user;
    bool device_sent = false;   // on_device: called already
};

std::mutex g_mutex;
std::vector<Cb> g_cbs;
int g_next = 1;
float g_vp[16] = {};
bool g_vp_valid = false;         // g_vp is this frame's (reset at each Present)

template <class T> T at(uintptr_t base, uintptr_t off) { return *reinterpret_cast<T*>(base + off); }

IDirect3DDevice9* current_device() {
    if (g_framework) {
        if (IDirect3DDevice9* d = g_framework->get_d3d9_device()) return d;
    }
    const uintptr_t r = *reinterpret_cast<uintptr_t*>(kRenderInstance);
    return r ? at<IDirect3DDevice9*>(r, kDevice) : nullptr;
}

struct Call {
    dmc4_render_callback fn;
    void* user;
    void* device;
};
void thunk(void* p) {
    const Call* c = static_cast<const Call*>(p);
    c->fn(c->user, c->device);
}

const char* what_of(Kind k) {
    return k == kDevice_ ? "a render on_device callback" : k == kReset ? "a render on_reset callback"
         : k == kOpaque  ? "a render on_opaque callback"  : "a render on_present callback";
}

// runs every callback of `kind` (a copy of the list: callbacks may add or remove)
void run(Kind kind, IDirect3DDevice9* dev) {
    std::vector<Cb> list;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_cbs.erase(std::remove_if(g_cbs.begin(), g_cbs.end(), [](const Cb& c) { return !running(c.owner); }), g_cbs.end());
        for (const Cb& c : g_cbs)
            if (c.kind == kind) list.push_back(c);
    }
    for (const Cb& c : list) {
        Call call{c.fn, c.user, dev};
        run_guarded(c.owner, thunk, &call, what_of(kind));
    }
}

// on_device callbacks not yet sent, once a device exists
void send_device(IDirect3DDevice9* dev) {
    std::vector<Cb> list;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (Cb& c : g_cbs)
            if (c.kind == kDevice_ && !c.device_sent && running(c.owner)) {
                c.device_sent = true;
                list.push_back(c);
            }
    }
    for (const Cb& c : list) {
        Call call{c.fn, c.user, dev};
        run_guarded(c.owner, thunk, &call, what_of(kDevice_));
    }
}

void on_opaque(IDirect3DDevice9* dev) {
    float vp[16];
    if (SUCCEEDED(dev->GetVertexShaderConstantF(0, vp, 4)) && (vp[12] != 0.0f || vp[13] != 0.0f || vp[14] != 0.0f)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::memcpy(g_vp, vp, sizeof g_vp);
        g_vp_valid = true;
    }
    run(kOpaque, dev);
}

int add(dmc4_plugin* self, Kind kind, dmc4_render_callback fn, void* user) {
    if (!self || !fn || !running(self)) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    const int id = g_next++;
    g_cbs.push_back({id, self, kind, fn, user});
    return id;
}

void* __cdecl api_device() { return current_device(); }
int __cdecl api_on_device(dmc4_plugin* self, dmc4_render_callback fn, void* user) { return add(self, kDevice_, fn, user); }
int __cdecl api_on_reset(dmc4_plugin* self, dmc4_render_callback fn, void* user) { return add(self, kReset, fn, user); }
int __cdecl api_on_opaque(dmc4_plugin* self, dmc4_render_callback fn, void* user) { return add(self, kOpaque, fn, user); }
int __cdecl api_on_present(dmc4_plugin* self, dmc4_render_callback fn, void* user) { return add(self, kPresent, fn, user); }

void __cdecl api_remove(dmc4_plugin* self, int id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cbs.erase(std::remove_if(g_cbs.begin(), g_cbs.end(), [&](const Cb& c) { return c.owner == self && c.id == id; }),
                g_cbs.end());
}

void* __cdecl api_depth_texture() {
    const uintptr_t r = *reinterpret_cast<uintptr_t*>(kRenderInstance);
    const uintptr_t t = r ? at<uintptr_t>(r, kDepthTexture) : 0;
    return t ? at<void*>(t, kTexD3D) : nullptr;
}

int __cdecl api_view_proj(float out[16]) {
    if (!out) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_vp_valid) return 0;
    std::memcpy(out, g_vp, sizeof g_vp);
    return 1;
}

int __cdecl api_camera(float view[16], float proj[16]) {
    const uintptr_t s = *reinterpret_cast<uintptr_t*>(kCameraInstance);
    if (!s) return 0;
    const auto* cam = reinterpret_cast<const sCamera*>(s);
    if (view) std::memcpy(view, &cam->viewports[0].mViewMat, 16 * sizeof(float));
    if (proj) std::memcpy(proj, &cam->viewports[0].mProjMat, 16 * sizeof(float));
    return 1;
}

int __cdecl api_decal_add(dmc4_plugin* self, const dmc4_decal* in) {
    if (!self || !in || in->size < sizeof(dmc4_decal) || !in->texture) return 0;
    decals::Decal decal;
    decal.texture = in->texture;
    std::copy(in->uv, in->uv + 4, decal.uv);
    std::copy(in->pos, in->pos + 3, decal.pos);
    std::copy(in->normal, in->normal + 3, decal.normal);
    std::copy(in->along, in->along + 3, decal.along);
    std::copy(in->half, in->half + 2, decal.half);
    std::copy(in->colour, in->colour + 3, decal.colour);
    decal.depth = in->depth > 1.0f ? in->depth : 25.0f;
    decal.opacity = in->opacity;
    decal.grow = in->grow;
    decal.start_size = in->start_size;
    decal.life = in->life;
    decal.fade = in->fade;
    decal.model = reinterpret_cast<uintptr_t>(in->model);
    decal.joint = in->joint;
    return decals::add(decal);
}

const dmc4_render_api g_render = {
    api_device, api_on_device, api_on_reset, api_on_opaque, api_on_present, api_remove,
    api_depth_texture, api_view_proj, api_camera, api_decal_add,
};

} // namespace

const dmc4_render_api* render_api() { return &g_render; }

void render_install() { post_fx::add_opaque_callback(&on_opaque); }

void render_present(IDirect3DDevice9* dev) {
    if (!dev) return;
    send_device(dev);
    run(kPresent, dev);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_vp_valid = false;   // the next frame reads its own
}

void render_reset() {
    decals::on_reset();
    if (IDirect3DDevice9* dev = current_device()) run(kReset, dev);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_vp_valid = false;
}

} // namespace plugins
