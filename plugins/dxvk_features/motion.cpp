#include "motion.hpp"
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace motion {
namespace {

const char kSource[] = R"hlsl(
float4 gInvVP[4]  : register(c0);   // rows of inverse(view-projection): world = (dot(clip, r0), ...)
float4 gPrevVP[4] : register(c4);   // rows of last frame's view-projection
float4 gHalf      : register(c9);   // VS: half a target pixel in clip units (x -, y +)

sampler2D sDepth : register(s0);    // the frame's depth texture (packed A8R8G8B8, Vibed\RE\depth_texture.md)
sampler2D sCur   : register(s1);    // test: this frame
sampler2D sPrev  : register(s2);    // test: last frame
sampler2D sVel   : register(s3);    // test: the velocity

struct VsOut { float4 pos : POSITION; float2 uv : TEXCOORD0; };

VsOut vs_quad(float4 pos : POSITION, float2 uv : TEXCOORD0) {
    VsOut o;
    o.pos = float4(pos.xy + gHalf.xy, 0.5, 1.0);
    o.uv = uv;
    return o;
}

float4 ps_velocity(VsOut i) : COLOR {
    const float4 d = tex2Dlod(sDepth, float4(i.uv, 0.0, 0.0));
    const float z = dot(d.rga, float3(0.00389099144, 1.51991853e-5, 0.99609381));
    const float4 clip = float4(i.uv.x * 2.0 - 1.0, 1.0 - i.uv.y * 2.0, min(z, 0.99999), 1.0);
    float4 w = float4(dot(clip, gInvVP[0]), dot(clip, gInvVP[1]), dot(clip, gInvVP[2]), dot(clip, gInvVP[3]));
    w /= w.w;
    const float4 pc = float4(dot(w, gPrevVP[0]), dot(w, gPrevVP[1]), dot(w, gPrevVP[2]), dot(w, gPrevVP[3]));
    const float2 prev = float2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5);
    return float4(prev - i.uv, 0.0, 1.0);
}

float lum(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

float4 ps_error(VsOut i) : COLOR {
    const float3 c = tex2Dlod(sCur, float4(i.uv, 0.0, 0.0)).rgb;
    const float3 p0 = tex2Dlod(sPrev, float4(i.uv, 0.0, 0.0)).rgb;
    const float2 v = tex2Dlod(sVel, float4(i.uv, 0.0, 0.0)).xy;
    const float2 uv1 = i.uv + v;
    const float3 p1 = tex2Dlod(sPrev, float4(uv1, 0.0, 0.0)).rgb;
    const float inside = all(uv1 >= 0.0) && all(uv1 <= 1.0) ? 1.0 : 0.0;
    return float4(lum(abs(c - p0)), lum(abs(c - p1)), inside, min(length(v) * 20.0, 1.0));
}
)hlsl";

struct Blob : IUnknown {
    virtual void* STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
};
using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT,
                                   Blob**, Blob**);

void (*g_log)(int, const char*) = nullptr;
bool  g_test = false;
float g_vp[16] = {}, g_prev_vp[16] = {};
bool  g_have_vp = false, g_have_prev_vp = false;
bool  g_failed = false;

IDirect3DVertexShader9* g_vs = nullptr;
IDirect3DPixelShader9*  g_ps_vel = nullptr;
IDirect3DPixelShader9*  g_ps_err = nullptr;
IDirect3DTexture9*      g_vel = nullptr;          // G16R16F, screen size
IDirect3DTexture9*      g_frame[2] = {};          // test: A8R8G8B8 copies of the back buffer
IDirect3DTexture9*      g_err = nullptr;          // test: 160 x 90
IDirect3DSurface9*      g_err_sys = nullptr;      // test: its system-memory copy
int                     g_cur = 0;
bool                    g_have_prev_frame = false;
UINT                    g_w = 0, g_h = 0;
unsigned                g_frames = 0;
constexpr UINT kErrW = 160, kErrH = 90;

template <class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

void log(int level, const char* text) { if (g_log) g_log(level, text); }

bool compile(IDirect3DDevice9* dev) {
    static CompileFn fn = [] {
        HMODULE m = LoadLibraryA("d3dcompiler_47.dll");
        return m ? reinterpret_cast<CompileFn>(GetProcAddress(m, "D3DCompile")) : nullptr;
    }();
    if (!fn) { log(2, "motion vectors: d3dcompiler_47.dll not found"); return false; }
    auto one = [&](const char* entry, const char* profile, Blob** out) {
        Blob* errors = nullptr;
        const HRESULT hr = fn(kSource, sizeof kSource - 1, "motion.hlsl", nullptr, nullptr, entry, profile, 1u << 15, 0, out, &errors);
        if (FAILED(hr)) {
            char line[512];
            snprintf(line, sizeof line, "motion vectors: %s: %s", entry,
                     errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
            log(2, line);
        }
        if (errors) errors->Release();
        return SUCCEEDED(hr);
    };
    Blob *vs = nullptr, *pv = nullptr, *pe = nullptr;
    bool ok = one("vs_quad", "vs_3_0", &vs) && one("ps_velocity", "ps_3_0", &pv) && one("ps_error", "ps_3_0", &pe);
    ok = ok && SUCCEEDED(dev->CreateVertexShader(static_cast<const DWORD*>(vs->GetBufferPointer()), &g_vs)) &&
         SUCCEEDED(dev->CreatePixelShader(static_cast<const DWORD*>(pv->GetBufferPointer()), &g_ps_vel)) &&
         SUCCEEDED(dev->CreatePixelShader(static_cast<const DWORD*>(pe->GetBufferPointer()), &g_ps_err));
    if (vs) vs->Release();
    if (pv) pv->Release();
    if (pe) pe->Release();
    return ok;
}

bool invert(const float m[16], float out[16]) {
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

bool make_rt(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT f, IDirect3DTexture9** t) {
    return SUCCEEDED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, f, D3DPOOL_DEFAULT, t, nullptr));
}

struct V { float x, y, z, w, u, v; };

void quad(IDirect3DDevice9* dev, IDirect3DTexture9* target, UINT w, UINT h) {
    IDirect3DSurface9* s = nullptr;
    target->GetSurfaceLevel(0, &s);
    dev->SetRenderTarget(0, s);
    s->Release();
    const D3DVIEWPORT9 vp{ 0, 0, w, h, 0.0f, 1.0f };
    dev->SetViewport(&vp);
    const float half[4] = { -1.0f / w, 1.0f / h, 0.0f, 0.0f };
    dev->SetVertexShaderConstantF(9, half, 1);
    const V v[4] = { { -1, 1, 0, 1, 0, 0 }, { 1, 1, 0, 1, 1, 0 }, { -1, -1, 0, 1, 0, 1 }, { 1, -1, 0, 1, 1, 1 } };
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}

void sampler(IDirect3DDevice9* dev, DWORD s, IDirect3DBaseTexture9* t, bool linear) {
    dev->SetTexture(s, t);
    dev->SetSamplerState(s, D3DSAMP_MINFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    dev->SetSamplerState(s, D3DSAMP_MAGFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    dev->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
}

void read_error(IDirect3DDevice9* dev) {
    IDirect3DSurface9* s = nullptr;
    g_err->GetSurfaceLevel(0, &s);
    const HRESULT hr = dev->GetRenderTargetData(s, g_err_sys);
    s->Release();
    D3DLOCKED_RECT lr;
    if (FAILED(hr) || FAILED(g_err_sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) return;
    double plain = 0.0, warped = 0.0, moving = 0.0;
    int n = 0;
    for (UINT y = 0; y < kErrH; ++y) {
        const auto* row = reinterpret_cast<const uint8_t*>(lr.pBits) + y * lr.Pitch;
        for (UINT x = 0; x < kErrW; ++x) {
            const uint8_t* p = row + x * 4;   // B G R A
            if (p[0] < 128) continue;         // warped point off screen
            plain += p[2] / 255.0;
            warped += p[1] / 255.0;
            moving += p[3] / 255.0;
            ++n;
        }
    }
    g_err_sys->UnlockRect();
    if (!n) return;
    char line[200];
    snprintf(line, sizeof line, "motion test: mean difference to last frame %.4f plain, %.4f warped (%d of %u points, mean motion %.4f of the screen)",
             plain / n, warped / n, n, kErrW * kErrH, moving / n / 20.0);
    log(0, line);
}

} // namespace

void set_log(void (*fn)(int, const char*)) { g_log = fn; }
void set_test(bool on) { g_test = on; }

void set_view_proj(const float vp[16]) {
    std::memcpy(g_vp, vp, sizeof g_vp);
    g_have_vp = true;
}

void reset() {
    release(g_vel);
    release(g_frame[0]);
    release(g_frame[1]);
    release(g_err);
    release(g_err_sys);
    g_have_prev_frame = false;
    g_w = g_h = 0;
}

IDirect3DTexture9* velocity() { return g_vel; }

void update(IDirect3DDevice9* dev, IDirect3DTexture9* depth) {
    if (g_failed || !g_have_vp || !depth) return;
    if (!g_vs && !compile(dev)) { g_failed = true; return; }
    IDirect3DSurface9* back = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &back)) || !back) return;
    D3DSURFACE_DESC bd;
    back->GetDesc(&bd);
    if (bd.Width != g_w || bd.Height != g_h || !g_vel) {
        reset();
        g_w = bd.Width;
        g_h = bd.Height;
        bool ok = make_rt(dev, g_w, g_h, D3DFMT_G16R16F, &g_vel);
        if (ok && g_test)
            ok = make_rt(dev, g_w, g_h, D3DFMT_A8R8G8B8, &g_frame[0]) && make_rt(dev, g_w, g_h, D3DFMT_A8R8G8B8, &g_frame[1]) &&
                 make_rt(dev, kErrW, kErrH, D3DFMT_A8R8G8B8, &g_err) &&
                 SUCCEEDED(dev->CreateOffscreenPlainSurface(kErrW, kErrH, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &g_err_sys, nullptr));
        if (!ok) { log(2, "motion vectors: can't make the targets"); reset(); back->Release(); g_failed = true; return; }
    }
    if (!g_have_prev_vp) { std::memcpy(g_prev_vp, g_vp, sizeof g_vp); g_have_prev_vp = true; }
    float inv[16];
    if (!invert(g_vp, inv)) { back->Release(); return; }

    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) { back->Release(); return; }
    IDirect3DSurface9* ds = nullptr;
    dev->GetDepthStencilSurface(&ds);
    D3DVIEWPORT9 old_vp;
    dev->GetViewport(&old_vp);

    if (g_test) {   // this frame as it will show (before our passes)
        IDirect3DSurface9* s = nullptr;
        g_frame[g_cur]->GetSurfaceLevel(0, &s);
        dev->StretchRect(back, nullptr, s, nullptr, D3DTEXF_NONE);
        s->Release();
    }
    dev->SetDepthStencilSurface(nullptr);
    dev->SetVertexShader(g_vs);
    dev->SetFVF(D3DFVF_XYZW | D3DFVF_TEX1);
    dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetPixelShaderConstantF(0, inv, 4);
    dev->SetPixelShaderConstantF(4, g_prev_vp, 4);
    sampler(dev, 0, depth, false);
    dev->SetPixelShader(g_ps_vel);
    quad(dev, g_vel, g_w, g_h);

    if (g_test && g_have_prev_frame && ++g_frames % 30 == 0) {
        sampler(dev, 1, g_frame[g_cur], true);
        sampler(dev, 2, g_frame[g_cur ^ 1], true);
        sampler(dev, 3, g_vel, false);
        dev->SetPixelShader(g_ps_err);
        quad(dev, g_err, kErrW, kErrH);
        read_error(dev);
    }
    for (DWORD s = 0; s < 4; ++s) dev->SetTexture(s, nullptr);
    dev->SetRenderTarget(0, back);
    dev->SetDepthStencilSurface(ds);
    dev->SetViewport(&old_vp);
    sb->Apply();
    sb->Release();
    if (ds) ds->Release();
    back->Release();
    if (g_test) {
        g_cur ^= 1;
        g_have_prev_frame = true;
    }
    std::memcpy(g_prev_vp, g_vp, sizeof g_vp);
}

} // namespace motion
