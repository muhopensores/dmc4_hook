// dxvk_features: dmc4_hook's DXVK-only graphics, as a plugin (Vibed\DXVK\README.md). Loaded from plugins\ like any
// plugin; it works only when the game runs on DXVK (dmc4_hook Graphics > Renderer = DXVK) and stays idle on plain D3D9
// or RTX Remix.
//
// Step 0 (this file so far): the Vulkan bridge (vk_bridge.*) on DXVK's device and queue. Its self-test, on with the
// environment variable DMC4_DXVK_BRIDGE_TEST=1: every frame a command buffer of ours clears a texture DXVK made for
// D3D9 to a colour cycling through the hues (vkCmdClearColorImage on DXVK's queue), and on_present draws that texture
// as a square in the top-left corner through plain D3D9, so the square's colour shows the Vulkan work reached D3D9.
// Low latency isn't here: DXVK has it built in (dxvk.conf, dxvk.latencySleep = True).
#include "dmc4_plugin.h"
#include "vk_bridge.hpp"
#include "motion.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>

static const dmc4_api* api;
static dmc4_plugin*    self;
static vk_bridge::Bridge bridge;
static vk_bridge::Image  test_image;
static bool              test_on = false;
static bool              test_logged = false;
static unsigned          frame_no = 0;
static bool              motion_on = false;   // nothing reads the velocity yet: only for its self-test

static void log(int level, const char* text) { api->log(self, level, text); }

static void on_device(void*, void* device) {
    if (!bridge.init(static_cast<IDirect3DDevice9*>(device))) {
        char line[200];
        snprintf(line, sizeof line, "idle: %s", bridge.why().c_str());
        log(DMC4_LOG_INFO, line);
        return;
    }
    log(DMC4_LOG_INFO, "DXVK: Vulkan bridge ready (DXVK's device and queue)");
}

static void on_reset(void*, void*) {   // (D3DPOOL_DEFAULT textures)
    test_image.release();
    motion::reset();
}

static void on_opaque(void*, void*) {
    float vp[16];
    if (motion_on && api->render->view_proj(vp)) motion::set_view_proj(vp);
}

static void hsv(float h, float out[3]) {
    const float k[3] = { 5.0f, 3.0f, 1.0f };
    for (int i = 0; i < 3; ++i) {
        const float x = std::fmod(k[i] + h * 6.0f, 6.0f);
        out[i] = 1.0f - std::fmax(0.0f, std::fmin(std::fmin(x, 4.0f - x), 1.0f));
    }
}

struct V { float x, y, z, rhw, u, v; };

static void draw_textured(IDirect3DDevice9* dev, IDirect3DTexture9* tex, float x0, float y0, float x1, float y1) {
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    const V v[4] = { { x0, y0, 0, 1, 0, 0 }, { x1, y0, 0, 1, 1, 0 }, { x0, y1, 0, 1, 0, 1 }, { x1, y1, 0, 1, 1, 1 } };
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    dev->SetTexture(0, tex);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
    sb->Apply();
    sb->Release();
}

static void on_present(void*, void* device) {
    auto* dev = static_cast<IDirect3DDevice9*>(device);
    if (motion_on) motion::update(dev, static_cast<IDirect3DTexture9*>(api->render->depth_texture()));
    if (!test_on || !bridge.ready()) return;
    if (!test_image.texture &&
        !bridge.create_image(64, 64, D3DFMT_A8R8G8B8, VK_IMAGE_USAGE_TRANSFER_DST_BIT, test_image)) {
        log(DMC4_LOG_ERROR, "bridge test: CreateImage failed");
        test_on = false;
        return;
    }
    float rgb[3];
    hsv(static_cast<float>(frame_no++ % 240) / 240.0f, rgb);
    const VkClearColorValue colour{ { rgb[0], rgb[1], rgb[2], 1.0f } };
    const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    const VkImage image = test_image.image;
    const bool ok = bridge.run({ &test_image }, [&](VkCommandBuffer cmd) {
        bridge.fn().CmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_GENERAL, &colour, 1, &range);
    });
    if (!ok) {
        char line[200];
        snprintf(line, sizeof line, "bridge test stopped: %s", bridge.why().c_str());
        log(DMC4_LOG_ERROR, line);
        test_on = false;
        return;
    }
    if (!test_logged) {
        test_logged = true;
        char line[200];
        snprintf(line, sizeof line, "bridge test: VkImage %p (format %d, DXVK layout %d), cleared on DXVK's queue each frame",
                 reinterpret_cast<void*>(test_image.image), static_cast<int>(test_image.format), static_cast<int>(test_image.layout));
        log(DMC4_LOG_INFO, line);
    }
    draw_textured(dev, test_image.texture, 20.0f, 80.0f, 84.0f, 144.0f);
}

DMC4_PLUGIN_ABI_EXPORT()

DMC4_PLUGIN_EXPORT int dmc4_plugin_init(const dmc4_api* a, dmc4_plugin* s, dmc4_plugin_info* info) {
    api = a;
    self = s;
    info->name = "DXVK features";
    info->version = "0.1";
    info->author = "dmc4_hook";
    info->description = "Graphics that need DXVK (Graphics > Renderer = DXVK); idle on plain Direct3D 9 and RTX Remix.";
    if (api->version < 9) {
        log(DMC4_LOG_ERROR, "needs plugin API version 9 (api->render)");
        return 1;
    }
    const char* t = std::getenv("DMC4_DXVK_BRIDGE_TEST");
    test_on = t && *t && *t != '0';
    const char* m = std::getenv("DMC4_DXVK_MV_TEST");
    motion_on = m && *m && *m != '0';
    motion::set_log([](int level, const char* text) { log(level, text); });
    motion::set_test(motion_on);
    api->render->on_opaque(self, on_opaque, nullptr);
    api->render->on_device(self, on_device, nullptr);
    api->render->on_reset(self, on_reset, nullptr);
    api->render->on_present(self, on_present, nullptr);
    return 0;
}
