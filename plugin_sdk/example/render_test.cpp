// render_test.cpp: checks api->render (version 9). Logs the device, whether it is DXVK (ID3D9VkInteropDevice), the
// first frame's view-projection and depth texture, and draws a test marker: a magenta square 2 m above the player's feet
// projected with api->render->view_proj, drawn in on_opaque (so the scene hides it where something stands in front),
// plus a small green square in the top-left corner from on_present (over everything but the hook's menu).
// Build: build_render_test.bat. Install: plugins\render_test.dll.
#include "dmc4_plugin.h"
#include <d3d9.h>
#include <cstdio>
#include <cstring>

static const dmc4_api* api;
static dmc4_plugin* self;
static float feet[3] = {};
static volatile long have_feet = 0;
static bool logged_vp = false;

// DXVK's interop on the device (src/d3d9/d3d9_interfaces.h)
static const GUID IID_D3D9VkInteropDevice = {0x2eaa4b89, 0x0107, 0x4bdb, {0x87, 0xf7, 0x0f, 0x54, 0x1c, 0x49, 0x3c, 0xe0}};

static void on_frame(void*) {   // game thread: where the player stands
    if (api->version < 3) return;
    void* p = api->players->get(0);
    if (!p) { have_feet = 0; return; }
    std::memcpy(feet, static_cast<const char*>(p) + 0x30, sizeof feet);   // uActor mPos
    have_feet = 1;
}

static void on_device(void*, void* device) {
    auto* dev = static_cast<IDirect3DDevice9*>(device);
    IUnknown* interop = nullptr;
    const bool dxvk = SUCCEEDED(dev->QueryInterface(IID_D3D9VkInteropDevice, reinterpret_cast<void**>(&interop)));
    if (interop) interop->Release();
    char line[128];
    snprintf(line, sizeof line, "device %p: %s", device, dxvk ? "DXVK (Vulkan interop available)" : "Microsoft D3D9 (no DXVK)");
    api->log(self, DMC4_LOG_INFO, line);
}

struct V { float x, y, z, rhw; D3DCOLOR c; };

static void draw_quad(IDirect3DDevice9* dev, float x0, float y0, float x1, float y1, float z, D3DCOLOR c, bool depth) {
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    const V v[4] = {{x0, y0, z, 1, c}, {x1, y0, z, 1, c}, {x0, y1, z, 1, c}, {x1, y1, z, 1, c}};
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    dev->SetTexture(0, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetRenderState(D3DRS_ZENABLE, depth ? D3DZB_TRUE : D3DZB_FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
    sb->Apply();
    sb->Release();
}

static void on_opaque(void*, void* device) {
    auto* dev = static_cast<IDirect3DDevice9*>(device);
    float vp[16];
    if (!api->render->view_proj(vp) || !have_feet) return;
    const float p[4] = {feet[0], feet[1] + 200.0f, feet[2], 1.0f};
    float c[4];
    for (int r = 0; r < 4; ++r) c[r] = p[0] * vp[r * 4] + p[1] * vp[r * 4 + 1] + p[2] * vp[r * 4 + 2] + p[3] * vp[r * 4 + 3];
    if (c[3] <= 1.0f) return;
    IDirect3DSurface9* rt = nullptr;
    D3DSURFACE_DESC d{};
    if (FAILED(dev->GetRenderTarget(0, &rt))) return;
    rt->GetDesc(&d);
    rt->Release();
    const float sx = (c[0] / c[3] * 0.5f + 0.5f) * d.Width, sy = (0.5f - c[1] / c[3] * 0.5f) * d.Height, z = c[2] / c[3];
    const float h = d.Height * 0.02f;
    draw_quad(dev, sx - h, sy - h, sx + h, sy + h, z, D3DCOLOR_ARGB(255, 255, 0, 255), true);
    if (!logged_vp) {
        logged_vp = true;
        char line[200];
        snprintf(line, sizeof line, "on_opaque: view_proj row3 (%.3f %.3f %.3f %.1f), marker at %.0f, %.0f of %ux%u, depth texture %p",
                 vp[12], vp[13], vp[14], vp[15], sx, sy, d.Width, d.Height, api->render->depth_texture());
        api->log(self, DMC4_LOG_INFO, line);
    }
}

static void on_present(void*, void* device) {
    auto* dev = static_cast<IDirect3DDevice9*>(device);
    draw_quad(dev, 20.0f, 20.0f, 60.0f, 60.0f, 0.0f, D3DCOLOR_ARGB(255, 0, 255, 0), false);
}

DMC4_PLUGIN_ABI_EXPORT()

DMC4_PLUGIN_EXPORT int dmc4_plugin_init(const dmc4_api* a, dmc4_plugin* s, dmc4_plugin_info* info) {
    api = a;
    self = s;
    info->name = "Render test";
    info->version = "1.0";
    info->author = "dmc4_hook";
    info->description = "Checks api->render: device / DXVK, a marker over the player from on_opaque, a corner square from on_present.";
    if (api->version < 9) {
        api->log(self, DMC4_LOG_ERROR, "needs plugin API version 9 (api->render)");
        return 1;
    }
    api->on_frame(self, on_frame, nullptr);
    api->render->on_device(self, on_device, nullptr);
    api->render->on_opaque(self, on_opaque, nullptr);
    api->render->on_present(self, on_present, nullptr);
    return 0;
}
