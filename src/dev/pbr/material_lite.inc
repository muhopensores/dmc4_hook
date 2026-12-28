// The "vanilla materials" pixel shader's source (VanillaLite.cpp includes it as one string). Edit it here; it's split into
// raw strings under 16 KB each (MSVC's limit for one literal). In the game, Shader files > Write file puts a copy in
// nativePC\shader\pbr\material_lite.hlsl, which is then used instead (Reload recompiles it).
R"hlsl(// material_lite.hlsl: dmc4_hook PbrMaterials, "PBR-lite" for the game's own materials: the pixel shader of XfMaterialStandard's
// lit SPECULAR_STANDARD permutations. Plan, the stock shaders it copies and the numbers: Vibed\PBR\README.md "Vanilla
// PBR-lite". No file changes: the material records, textures, vertex shaders and parameter uploads are the game's.
//
// Everything but the specular is the stock shader, term for term (gamma-space light, the same ambient, fog and output), so
// a material keeps its brightness. `LITE_STOCK 1` compiles the stock specular too: that build must equal the game's own
// shader (Vibed\PBR\check_lite.py runs both).
//
// The stock specular: (cube x EnvMapPower + sum of light x (N.H)^SpecularPow) x mask x T.w x (1 - sat(FresnelFactor x
// (1 + N.V)^5 + FresnelBias)): Blinn-Phong without N.L, without a Fresnel of the light's own, nothing from the 4 point
// lights, nothing from the ambient light.
// The lite specular keeps the cube term as it is and replaces the lights' term by a GGX surface:
//   - the material's own highlight: roughness from SpecularPow by the Blinn-Phong equivalence, alpha^2 = 2 /
//     (SpecularPow + 2), and reflectance F0 = 4 alpha^2 x mask x the stock Fresnel weight, which makes the highlight's
//     peak for a light and eye along the normal the stock one's (GGX's D x Vis there is 1 / (4 pi alpha^2); lights are
//     in the stock units, no 1 / pi);
//   - a base under it (LITE_BASE): the game's masks are black on cloth, skin, hair and wood (in the game only buttons
//     and buckles shine, seen in room 6, 2026-11-30), so the authored highlight alone changes next to nothing. Every
//     surface reflects at least LITE_BASE x 4 % (what any non-metal reflects), at the roughness LITE_BASE_ROUGH where
//     its own reflectance is below that. 0 = the authored highlight only;
//   - N.L, Smith visibility, Schlick Fresnel (highlights grow toward grazing angles; none below 2 % reflectance, as
//     Unreal), widened where the normal changes within a pixel (Tokuyoshi & Kaplanyan 2019);
//   - the 4 point lights get highlights too (LITE_POINT);
//   - the ambient light is reflected from the reflection direction, by the same surface's split sum (LITE_AMBIENT); a
//     material with a cube reflection of its own keeps that for its own strength and reflects the ambient by the base;
//   - it is added in linear light (LITE_GAMMA): the game sums light in gamma space, where a reflection of a few percent
//     can't be seen (room 6, 2026-11-30: a 4 % base changed nothing). The game's own sum (diffuse, ambient, its cube
//     term) is taken to linear, the lite specular of the lights' and the ambient's linear values added, and the total
//     brought back. Without specular that's the game's value again.
// The permutation comes in as LIGHTING (1 4SPOT, 2 SH4SPOT, 3 EMITSH4SPOT, 4 THINSH4SPOT), NORMALMAP (0 / 1), LIGHTMAP
// (0 NONE, 1 STANDARD, 2 SHADOW, 5 VCOLOR); every parameter's register as REG_<name> / HAS_<name>, from the replaced
// shader's constant table.

#ifndef LITE_STOCK
#define LITE_STOCK 0
#endif
#ifndef LITE_DEBUG
#define LITE_DEBUG 0        // 1 the specular alone, 2 roughness as a colour ramp
#endif
// ---- tuning (defaults; the panel's sliders override them live through c221 / c222) ----
// LITE_GAIN: scales the lights' highlights. LITE_FRESNEL: how much they and the ambient reflection grow toward grazing
// angles (0 = none, 1 = Schlick). LITE_AMBIENT: scales the ambient reflection. LITE_POINT: scales the point lights'
// highlights (0 = none, as stock). LITE_ROUGH: scales the roughness (alpha) taken from SpecularPow. LITE_BASE: the base
// reflectance every surface has, in units of 4 % (0 = none). LITE_BASE_ROUGH: the base's perceptual roughness.
#ifndef LITE_GAIN
#define LITE_GAIN 1.0
#endif
#ifndef LITE_FRESNEL
#define LITE_FRESNEL 1.0
#endif
#ifndef LITE_AMBIENT
#define LITE_AMBIENT 1.0
#endif
#ifndef LITE_POINT
#define LITE_POINT 1.0
#endif
#ifndef LITE_ROUGH
#define LITE_ROUGH 1.0
#endif
#ifndef LITE_BASE
#define LITE_BASE 1.0
#endif
#ifndef LITE_BASE_ROUGH
#define LITE_BASE_ROUGH 0.65
#endif
#ifndef LITE_GAMMA
#define LITE_GAMMA 2.2      // the exponent between the game's light values and linear light
#endif
// LITE_AMBIENT_MAX: the most the ambient reflection adds to a pixel, in the game's scene values (1 = half of white). The
// game's albedos are very dark in linear terms (Nero's navy coat reflects under 2 %), so under a bright sky a physical
// 4 % reflection outweighs the cloth's own colour: in room 400 the coat turned grey (2026-11-30). The reflection is
// held to a sheen: what it adds bends over toward this limit. 0 = no limit.
#ifndef LITE_AMBIENT_MAX
#define LITE_AMBIENT_MAX 0.08     // the user's pick from the castle roof shots (0.08 / 0.16 / 0.32 / off)
#endif
// c200-c220 are the PBR shader's; no game pixel shader uses a float register above c61. c222.w = 1 = written by the panel.
float4 gLiteTune0 : register(c221);     // gain, Fresnel, ambient reflection, point-light highlights
float4 gLiteTune1 : register(c222);     // roughness scale, base, base roughness, written: 1 = these two, 2 = c223 too
float4 gLiteTune2 : register(c223);     // the ambient reflection's limit, -, -, -
#define LTUNE0 (gLiteTune1.w > 0.5 ? gLiteTune0 : float4(LITE_GAIN, LITE_FRESNEL, LITE_AMBIENT, LITE_POINT))
#define K_GAIN    (LTUNE0.x)
#define K_FRESNEL (LTUNE0.y)
#define K_AMBIENT (LTUNE0.z)
#define K_POINT   (LTUNE0.w)
#define K_ROUGH   (gLiteTune1.w > 0.5 ? gLiteTune1.x : LITE_ROUGH)
#define K_BASE    (gLiteTune1.w > 0.5 ? gLiteTune1.y : LITE_BASE)
#define K_BASE_ROUGH (gLiteTune1.w > 0.5 ? gLiteTune1.z : LITE_BASE_ROUGH)
#define K_AMB_MAX (gLiteTune1.w > 1.5 ? gLiteTune2.x : LITE_AMBIENT_MAX)

#ifndef NORMALMAP
#define NORMALMAP 1
#endif
#ifndef LIGHTMAP
#define LIGHTMAP 0
#endif
#ifndef LIGHTING
#define LIGHTING 2
#endif

// ---- parameters (registers from the replaced shader) ----
#ifdef HAS_gXfLightEnable0
bool gXfLightEnable0 : register(REG_gXfLightEnable0);
bool gXfLightEnable1 : register(REG_gXfLightEnable1);
bool gXfLightEnable2 : register(REG_gXfLightEnable2);
bool gXfLightEnable3 : register(REG_gXfLightEnable3);
float4 gXfLightParam[16] : register(REG_gXfLightParam);
#endif
#ifdef HAS_gXfSimpleLightEnable0
bool gXfSimpleLightEnable0 : register(REG_gXfSimpleLightEnable0);
bool gXfSimpleLightEnable1 : register(REG_gXfSimpleLightEnable1);
bool gXfSimpleLightEnable2 : register(REG_gXfSimpleLightEnable2);
bool gXfSimpleLightEnable3 : register(REG_gXfSimpleLightEnable3);
float4 gXfLightSimple[8] : register(REG_gXfLightSimple);
#endif
#ifdef HAS_gXfSHc
float4 gXfSHc[7] : register(REG_gXfSHc);
#endif
float3 gXfEyePos : register(REG_gXfEyePos);
float gXfLDR2Offset : register(REG_gXfLDR2Offset);
float gXfFogEnable : register(REG_gXfFogEnable);
float4 gXfFogFactor : register(REG_gXfFogFactor);
float4 gXfFogPlane : register(REG_gXfFogPlane);
float4 gXfFogColor : register(REG_gXfFogColor);
float4 gXfBaseMapScale : register(REG_gXfBaseMapScale);
float gXfBlendFactor : register(REG_gXfBlendFactor);
#ifdef HAS_gXfDetailFactor
float4 gXfDetailFactor : register(REG_gXfDetailFactor);
#endif
float4 gXfFresnelFactor : register(REG_gXfFresnelFactor);
float gXfEnvMapFactor : register(REG_gXfEnvMapFactor);
#ifdef HAS_gXfLightMapScale
float3 gXfLightMapScale : register(REG_gXfLightMapScale);
#endif
sampler2D XfSamplerAlbedoMap : register(REG_XfSamplerAlbedoMap);
#if NORMALMAP == 1
sampler2D XfSamplerNormalMap : register(REG_XfSamplerNormalMap);
#endif
sampler2D XfSamplerMaskMap : register(REG_XfSamplerMaskMap);
samplerCUBE XfSamplerEnvironmentMap : register(REG_XfSamplerEnvironmentMap);
#if LIGHTMAP == 1 || LIGHTMAP == 2
sampler2D XfSamplerLightMap : register(REG_XfSamplerLightMap);
#endif
#if LIGHTMAP == 2
sampler2D XfSamplerShadowMap : register(REG_XfSamplerShadowMap);
#endif
#if LIGHTING == 3 || LIGHTING == 4
sampler2D XfSamplerAdditionalMap : register(REG_XfSamplerAdditionalMap);
#endif

// ---- inputs: the stock vertex shader's outputs (TEXCOORD3 is the lightmap UV when there is one, then the tangent frame
// or the normal alone) ----
#if LIGHTMAP == 1 || LIGHTMAP == 2
#define TC_N0 TEXCOORD4
#define TC_N1 TEXCOORD5
#define TC_N2 TEXCOORD6
#else
#define TC_N0 TEXCOORD3
#define TC_N1 TEXCOORD4
#define TC_N2 TEXCOORD5
#endif
struct PSIn {
    float4 uv0  : TEXCOORD0;    // xy albedo UV, z blend factor (output alpha), w direct-light occlusion (tangent.w)
    float3 wpos : TEXCOORD1;
    float2 vpos : VPOS;         // the pixel's screen position (the reflections' per-pixel offset)
    float2 uv2  : TEXCOORD2;    // normal / mask / additional map UV
#if LIGHTMAP == 1 || LIGHTMAP == 2
    float2 uv3  : TEXCOORD3;    // lightmap / shadow map UV
#endif
#if LIGHTMAP == 5
    float3 vcol : COLOR0;       // vertex colour: rgb ambient, r specular occlusion
#endif
#if NORMALMAP == 1
    float3 tan  : TC_N0;
    float3 bin  : TC_N1;
    float3 nrm  : TC_N2;
#else
    float3 nrm  : TC_N0;
#endif
};

// A light value in linear light. The game's lights go well above 1 (a sky ambient of 2.2, suns of 3), and the plain
// power makes 5.7 and 11 of those: in room 400 (open sky) Nero's navy coat turned pale grey (2026-11-30). Above 1 the
// curve goes on straight, at its slope there: 2.2 -> 3.6, 3 -> 5.4.
float3 to_lin(float3 c) {
    c = max(c, 0.0);
    return c < 1.0 ? pow(c, LITE_GAMMA) : 1.0 + LITE_GAMMA * (c - 1.0);
}

// the surface, for the lights
struct Surf {
    float3 N, I;        // the normal; the eye-to-point direction
    float  nv;
    float  power;       // SpecularPow
    float  a, a2;       // GGX alpha and alpha^2, widened by the normal's change within the pixel
    float3 f0;          // the reflectance facing the surface: the material's own or the base's
    float  f90;         // and at grazing angles
};

// The highlight of a light from L (H its half vector). Stock mode: (N.H)^SpecularPow, to be scaled by the mask and the
// stock weights. Lite: GGX's D x Vis x pi x N.L x F, whole (the reflectance holds the mask and the stock weight).
float3 highlight(Surf s, float3 L, float nl, float3 H) {
    const float nh = max(dot(s.N, H), 0.0);
#if LITE_STOCK
    return pow(nh, s.power);
#else
    const float n = saturate(nl);
    const float d = min(nh * nh, 1.0) * (s.a2 - 1.0) + 1.0;
    const float g4 = 2.0 * n / (n * (s.nv * (1.0 - s.a) + s.a) + s.nv * (n * (1.0 - s.a) + s.a) + 1e-5);
    const float vh = saturate(dot(-s.I, H));
    const float3 F = s.f0 + max(s.f90 - s.f0, 0.0) * pow(1.0 - vh, 5.0);
    return (s.a2 / (4.0 * d * d) * g4) * F;
#endif
}

struct Lit { float3 diff, spec, back; };

// Spot light (gXfLightParam[4i .. 4i + 3]), as the stock shader: its falloff, cone and diffuse factor (p3.z)
void spot(inout Lit o, Surf s, float3 wpos, float4 p0, float4 p1, float4 p2, float4 p3) {
    const float3 lv = p1.xyz - wpos;
    const float d2 = dot(lv, lv);
    const float inv = rsqrt(d2);
    const float3 L = lv * inv;
    const float fall = 1.0 - saturate((d2 * inv - p0.w) * p1.w);
    const float cone = min(max(p3.w, (dot(-p2.xyz, L) - p3.x) * p3.y), 1.0);
    const float3 col = p0.rgb * (fall * cone);
    const float nl = dot(s.N, L);
#if LITE_STOCK
    const float3 hl = col * highlight(s, L, nl, normalize(L - s.I));
#else
    const float3 hl = to_lin(p0.rgb) * (fall * cone) * highlight(s, L, nl, normalize(L - s.I));
#endif
#if LIGHTING == 4
    // THINSH4SPOT: a light behind the surface lights its back (no highlight then)
    o.diff += (nl >= 0.0 ? col * nl : 0.0) * p3.z;
    o.back += nl >= 0.0 ? 0.0 : col * -nl;
    o.spec += nl >= 0.0 ? hl : 0.0;
#else
    o.diff += col * max(nl, 0.0) * p3.z;
    o.spec += hl;
#endif
}

// Point light (gXfLightSimple[2i .. 2i + 1]): diffuse only in the stock shader
void simple(inout Lit o, Surf s, float3 wpos, float4 p0, float4 p1) {
    const float3 lv = p1.xyz - wpos;
    const float d2 = dot(lv, lv);
    const float inv = rsqrt(d2);
    const float3 L = lv * inv;
    const float fall = 1.0 - saturate((d2 * inv - p0.w) * p1.w);
    const float3 col = p0.rgb * fall;
    const float nl = dot(s.N, L);
#if LIGHTING == 4
    o.diff += nl >= 0.0 ? col * nl : 0.0;
    o.back += nl >= 0.0 ? 0.0 : col * -nl;
#else
    o.diff += col * max(nl, 0.0);
#endif
#if !LITE_STOCK
    o.spec += to_lin(p0.rgb) * highlight(s, L, nl, normalize(L - s.I)) * (fall * K_POINT);
#endif
}

#ifdef HAS_gXfSHc
// the game's 9-coefficient ambient for a direction, as the stock shader evaluates it (no clamp)
float3 sh(float3 n) {
    const float4 n4 = float4(n, 1.0);
    const float4 q = n.yzzx * n.xyzz;
    const float3 a = float3(dot(gXfSHc[0], n4), dot(gXfSHc[1], n4), dot(gXfSHc[2], n4));
    const float3 b = float3(dot(gXfSHc[3], q), dot(gXfSHc[4], q), dot(gXfSHc[5], q));
    return a + b + gXfSHc[6].rgb * (n.x * n.x - n.y * n.y);
}
#endif

float3 ramp(float v) {
    v = saturate(v);
    return saturate(1.5 - abs(4.0 * v - float3(3.0, 2.0, 1.0))) * 0.18;
}
)hlsl"
R"hlsl(
)hlsl"
R"hlsl(// ---- screen-space reflections on cube-reflecting materials (PostFX binds what they read: post_fx::ssr::on_bind; the
// same trace as material_pbr.inc's, returning the picture's gamma-space colour, the space this shader lights in) ----
#ifndef LITE_SSR
#define LITE_SSR 1
#endif
#if LITE_SSR
float4 gSsrVP[4]     : register(c190);  // this frame's view-projection (rows: clip = dot(float4(world, 1), row))
float4 gSsrPrevVP[4] : register(c194);  // the one last frame's picture (s12) was drawn with
float4 gSsr          : register(c198);  // x 1 = on (main scene, picture ready), y strength, z thickness (cm), w reach (cm)
float4 gSsrProj      : register(c199);
float4 gLiteCube     : register(c188);  // x 1 = the cube slot holds the game's DefaultCube_CM (VanillaLite's texture hook)  // P22, P32, P23 of the projection (the depth's decode), the picture's last mip
sampler2D gSsrDepth  : register(s11);   // the depth pyramid (gSsrPyr.w 1: linear distance, mips) or the frame's depth texture
                                        // (clip z packed in A, R, G), point
float4 gSsrPyr       : register(c189);  // the pyramid: width, height (level 0), last level, 1 = s11 is it (Hi-Z trace)
sampler2D gSsrScene  : register(s12);   // last frame's picture before the tone map, effects included (linear, mips)

float ssr_depth(float2 uv) {
    const float4 t = tex2Dlod(gSsrDepth, float4(uv, 0, 0));
    if (gSsrPyr.w > 0.5) return t.r;
    const float z = dot(t.rga, float3(0.00389099144, 1.51991853e-005, 0.99609381));
    return z >= 0.99999 ? 1e9 : abs(gSsrProj.y / (z * gSsrProj.z - gSsrProj.x));
}
float4 ssr_clip(float3 w, float4 r0, float4 r1, float4 r2, float4 r3) {
    const float4 p = float4(w, 1.0);
    return float4(dot(p, r0), dot(p, r1), dot(p, r2), dot(p, r3));
}
float2 ssr_uv(float4 c) { return float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5); }

// rgb the colour along R (gamma, the scene's units), a how sure (0 = not found: the cube stays)
// Hi-Z (DMC4_SSR_OLD off, gSsrPyr.w = 1): s11 is the depth pyramid (linear distance, nearest per cell; PostFX builds it).
// The ray (screen uv and 1 / distance, both linear in the screen fraction t) walks cell by cell: past a cell it's in front
// of everything in, a level up; where it may reach the cell's nearest surface, a level down (moved to where it does);
// at level 0 a hit when it's no further behind that surface than the thickness.
float ssr_cell(float2 cell, float level, float2 size) {
    return tex2Dlod(gSsrDepth, float4((cell + 0.5) / size, 0, level)).r;
}
float ssr_hiz(float2 uv0, float2 uv1, float iw0, float iw1, float noise, float bias) {
    const float2 duv = uv1 - uv0;
    const float2 full = gSsrPyr.xy;
    const float len_px = length(duv * full);
    if (len_px < 2.0) return -1.0;
    // where the ray leaves the screen
    const float2 dsafe = float2(abs(duv.x) < 1e-7 ? 1e-7 : duv.x, abs(duv.y) < 1e-7 ? 1e-7 : duv.y);
    const float2 tedge = (step(0.0, duv) - uv0) / dsafe;
    const float tmax = min(1.0, min(abs(duv.x) < 1e-7 ? 1.0 : tedge.x, abs(duv.y) < 1e-7 ? 1.0 : tedge.y));
    const float2 ahead = step(0.0, duv);
    const float eps = 0.02 / len_px;
    float t = (1.5 + noise) / len_px;
    float level = 0.0;
    [loop] for (int i = 0; i < 48; ++i) {
        if (t >= tmax) break;
        const float2 size = max(floor(full / exp2(level)), 1.0);
        const float2 uv = uv0 + duv * t;
        const float2 cell = floor(uv * size);
        const float2 tb = ((cell + ahead) / size - uv0) / dsafe;
        const float t_exit = min(min(abs(duv.x) < 1e-7 ? 1e9 : tb.x, abs(duv.y) < 1e-7 ? 1e9 : tb.y), tmax);
        const float zc = ssr_cell(cell, level, size);
        const float da = 1.0 / lerp(iw0, iw1, t), db = 1.0 / lerp(iw0, iw1, t_exit);
        const float near = min(da, db), far = max(da, db);
        const float front = zc + bias;                // nearer than this = in front (the surface itself included)
        if (far < front) {                            // in front of everything in this cell all the way through it
            t = t_exit + eps;
            level = min(level + 1.0, gSsrPyr.z);
        } else if (level > 0.0) {                     // it may go behind here: closer look, from where it does
            const float tc = (1.0 / front - iw0) / (iw1 - iw0 + 1e-12);
            if (tc > t && tc < t_exit) t = tc;
            level -= 1.0;
        } else if (near <= zc + gSsr.z + zc * 0.02) {
            return t;                                 // behind the surface by less than the thickness: a hit
        } else {
            t = t_exit + eps;                         // far behind a thin thing: go on past it
        }
    }
    return -1.0;
}
float4 ssr_trace(float3 wpos, float3 R, float rough, float noise, float ofs, float min_mip) {
    if (gSsr.x < 0.5 || rough > 0.75) return 0;
    const float4 c0 = ssr_clip(wpos, gSsrVP[0], gSsrVP[1], gSsrVP[2], gSsrVP[3]);
    if (c0.w < 1.0) return 0;
    float reach = gSsr.w;
    float4 c1 = ssr_clip(wpos + R * reach, gSsrVP[0], gSsrVP[1], gSsrVP[2], gSsrVP[3]);
    if (c1.w < 1.0) {
        const float k = (c0.w - 1.0) / (c0.w - c1.w);
        reach *= k;
        c1 = lerp(c0, c1, k);
    }
    const float2 uv0 = ssr_uv(c0), uv1 = ssr_uv(c1);
    const float iw0 = 1.0 / c0.w, iw1 = 1.0 / c1.w;
    const float bias = 1.0 + c0.w * 0.003;
    float before = 0.0, hit = -1.0;
    float b = -1.0;
    if (gSsrPyr.w > 0.5) {
        b = ssr_hiz(uv0, uv1, iw0, iw1, noise, bias);
        if (b < 0.0) return 0;
    } else {
    // 20 steps for sharp reflections, down to 10 for rough ones (read from a blurred mip: a near miss doesn't show)
    const float steps = floor(lerp(20.0, 10.0, saturate((rough - 0.3) / 0.3)));
    [loop] for (int k = 1; k <= 20; ++k) {
        if (k > steps) break;
        const float f = (k - 1.0 + noise) / steps;
        const float t = f * f;
        const float2 uv = lerp(uv0, uv1, t);
        if (any(uv != saturate(uv))) break;
        const float d_ray = 1.0 / lerp(iw0, iw1, t);
        const float behind = d_ray - ssr_depth(uv);
        if (behind > bias && behind < gSsr.z + d_ray * 0.02) { hit = t; break; }
        if (behind <= bias) before = t;
    }
    if (hit < 0.0) return 0;
    float a = before;
    b = hit;
    [unroll] for (int r = 0; r < 4; ++r) {
        const float m = 0.5 * (a + b);
        const float d_ray = 1.0 / lerp(iw0, iw1, m);
        if (d_ray - ssr_depth(lerp(uv0, uv1, m)) > bias) b = m; else a = m;
    }
    }
    const float s = b * iw1 / lerp(iw0, iw1, b);
    const float4 pc = ssr_clip(wpos + R * (reach * s), gSsrPrevVP[0], gSsrPrevVP[1], gSsrPrevVP[2], gSsrPrevVP[3]);
    if (pc.w <= 1.0) return 0;
    const float2 puv = ssr_uv(pc);
    if (any(puv != saturate(puv))) return 0;
    const float2 edge = saturate(min(puv, 1.0 - puv) * 12.0);
    const float sure = edge.x * edge.y * saturate((1.0 - s) * 5.0) * saturate((0.75 - rough) / 0.3);
    const float3 c = tex2Dlod(gSsrScene, float4(puv, 0, min(max(rough * 8.0, min_mip), gSsrProj.w))).rgb;
    return float4(max((c - ofs) * 2.0, 0.0), sure);
}
#endif
)hlsl"
R"hlsl(
float4 main(PSIn i) : COLOR0 {
    const float3 eye_to = i.wpos - gXfEyePos;
    const float dist = length(eye_to);
    const float3 I = eye_to / dist;

    const float4 base = tex2D(XfSamplerAlbedoMap, i.uv0.xy);
    const float3 albedo = base.rgb * (max(base.a, gXfBaseMapScale.w) * gXfBaseMapScale.xyz);
    const float alpha = max(base.a, 1.0 - gXfBaseMapScale.w) * i.uv0.z;
    const float tw = i.uv0.w;

    // the normal (DXT5nm: x = (2a - 1)(2r - 1.035), y = 2g - 1.02)
#if NORMALMAP == 1
    const float4 nm = tex2D(XfSamplerNormalMap, i.uv2);
    const float3 t = (float3(nm.r, nm.g, nm.a) + float3(-0.517647088, -0.509803951, -0.5)) * 2.0;
    const float nx = t.z * t.x, ny = t.y;
    const float nz = sqrt(abs(1.0 - nx * nx - ny * ny));
    const float3 N = normalize(nx * i.tan + ny * i.bin + nz * i.nrm);
#else
    const float3 N = normalize(i.nrm);
#endif

    const float f1 = (dist - gXfFogFactor.x) * gXfFogFactor.z;
    const float f2 = dot(gXfFogPlane, float4(i.wpos, 1.0)) * gXfFogFactor.w;
    float fog = max(min(max(f1, f2), gXfFogColor.w), 0.0) * gXfBlendFactor;
    fog = gXfFogEnable > 0.0 ? fog : 0.0;

    const float3 mask = tex2D(XfSamplerMaskMap, i.uv2).rgb;
    const float4 knobs = gXfFresnelFactor;      // FresnelFactor, FresnelBias, SpecularPow, EnvMapPower

    const float ni = dot(I, N);                 // -N.V
    // the stock Fresnel weight: with the mask, the material's own strength
    const float e = 1.0 - ni;
    const float e2 = e * e;
    const float wf = 1.0 - saturate(e * (e2 * e2) * knobs.x + knobs.y);

    Surf s;
    s.N = N;
    s.I = I;
    s.nv = abs(ni) + 1e-4;
    s.power = knobs.z;
    // The material's own highlight as a reflectance (the stock peak), over the base every surface has; the roughness goes
    // from SpecularPow's to the base's where the material's own reflectance is below the base's.
    const float ab2 = min(2.0 / (max(knobs.z, 0.0) + 2.0) * (K_ROUGH * K_ROUGH), 1.0);
    const float3 f_own = (4.0 * ab2 * K_GAIN * wf) * mask;
    const float f_base = 0.04 * K_BASE;
    const float own = saturate(max(max(f_own.r, f_own.g), f_own.b) / max(f_base, 1e-4));
    const float br = K_BASE_ROUGH * K_BASE_ROUGH;
    float a2 = lerp(br * br, ab2, own);
#if !LITE_STOCK
    // the lobe widened where the normal changes within the pixel: a wider, lower highlight instead of sparkles
    const float3 dndx = ddx(N), dndy = ddy(N);
    a2 = saturate(a2 + min(0.5 * (dot(dndx, dndx) + dot(dndy, dndy)), 0.18));
#endif
    s.a2 = a2;
    s.a = sqrt(a2);
    s.f0 = min(max(f_own, f_base), 1.0);
    s.f90 = saturate(50.0 * max(max(s.f0.r, s.f0.g), s.f0.b)) * K_FRESNEL;

    // ---- the lights, nested as the stock shader tests them ----
    Lit o;
    o.diff = 0;
    o.spec = 0;
    o.back = 0;
#ifdef HAS_gXfLightEnable0
    if (gXfLightEnable0) {
        spot(o, s, i.wpos, gXfLightParam[0], gXfLightParam[1], gXfLightParam[2], gXfLightParam[3]);
        if (gXfLightEnable1) {
            spot(o, s, i.wpos, gXfLightParam[4], gXfLightParam[5], gXfLightParam[6], gXfLightParam[7]);
            if (gXfLightEnable2) {
                spot(o, s, i.wpos, gXfLightParam[8], gXfLightParam[9], gXfLightParam[10], gXfLightParam[11]);
                if (gXfLightEnable3)
                    spot(o, s, i.wpos, gXfLightParam[12], gXfLightParam[13], gXfLightParam[14], gXfLightParam[15]);
            }
        }
    }
#endif
#ifdef HAS_gXfSimpleLightEnable0
    if (gXfSimpleLightEnable0) {
        simple(o, s, i.wpos, gXfLightSimple[0], gXfLightSimple[1]);
        if (gXfSimpleLightEnable1) {
            simple(o, s, i.wpos, gXfLightSimple[2], gXfLightSimple[3]);
            if (gXfSimpleLightEnable2) {
                simple(o, s, i.wpos, gXfLightSimple[4], gXfLightSimple[5]);
                if (gXfSimpleLightEnable3) simple(o, s, i.wpos, gXfLightSimple[6], gXfLightSimple[7]);
            }
        }
    }
#endif

    // ---- diffuse: direct x T.w + ambient, as stock ----
    float3 light = o.diff * tw;
    float3 around = 0;          // the ambient light, linear, for the lite reflection
    float spec_occ = tw;
#ifdef HAS_gXfSHc
    const float3 amb_sh = sh(N);
    light += amb_sh;
#endif
#ifdef HAS_gXfDetailFactor
    const float ao_fac = 1.0 + gXfDetailFactor.w * (tw - 1.0);
#else
    const float ao_fac = 1.0;
#endif
#if LIGHTMAP == 5
    const float3 amb_map = gXfLightMapScale * i.vcol * ao_fac;
    light += amb_map;
    around = to_lin(amb_map);
    spec_occ *= i.vcol.r;
#elif LIGHTMAP == 1 || LIGHTMAP == 2
    const float4 lm = tex2D(XfSamplerLightMap, i.uv3);
    const float3 amb_map = lm.rgb * lm.a * gXfLightMapScale * ao_fac;
    light += amb_map;
    around = to_lin(amb_map);
#if LIGHTMAP == 2
    spec_occ *= tex2D(XfSamplerShadowMap, i.uv3).r;
#endif
#endif
#if LIGHTING == 3
    // EMITSH4SPOT: the additional map's red x LightMapScale, as light
    light += tex2D(XfSamplerAdditionalMap, i.uv2).r * gXfLightMapScale;
#elif LIGHTING == 4
    // THINSH4SPOT: the light on the back (and the ambient from behind) through, by the additional map's red x LightMapScale
    light += (o.back + sh(-N)) * tex2D(XfSamplerAdditionalMap, i.uv2).r * gXfLightMapScale;
#endif

    // ---- specular ----
    const float3 R = I - 2.0 * ni * N;
    const float4 cube = texCUBElod(XfSamplerEnvironmentMap, float4(R, gXfEnvMapFactor));
    float3 env = cube.rgb / max(cube.a, 1.0 / 255.0) * knobs.w;
#if LITE_SSR
    // a shiny material's cube reflection: what's on screen in its place, where the ray finds it. Only where the reflection
    // is clearly visible (its weight, the cube's share of the final colour: none under 8 %, all from 25 %), so stone and
    // walls with a faint cube keep it (with the Hi-Z trace finding nearly every ray, they all turned into sharp mirrors,
    // the user 2026-12-03); and read at least as blurred as the game's cube there (its LOD + ~4.5 mips: a 64-128 texel
    // cube face against a 2560-pixel screen).
    // Only materials with a cube of their own (cars, windows, shop fronts): every other one gets the game's
    // DefaultCube_CM, a stock daylight sky, at the same strengths (room 12's paving: EnvMapPower 2.8, no Fresnel, so any
    // mask passed and the street reflected the facades like a mirror, the user 2026-12-28). gLiteCube.x is set where the
    // game binds the texture (the cube can't be told by its content: the sampler reads mip 0 whatever the lod).
    const float shiny = gLiteCube.x > 0.5 ? 0.0 : saturate((knobs.w * max(mask.r, max(mask.g, mask.b)) * wf * spec_occ - 0.08) / 0.17);
    if (shiny > 0.0) {
        const float4 ssr = ssr_trace(i.wpos, R, sqrt(s.a), frac(52.9829189 * frac(dot(i.vpos, float2(0.06711056, 0.00583715)))),
                                     gXfLDR2Offset, gXfEnvMapFactor + 4.5);
        env = lerp(env, ssr.rgb * knobs.w, ssr.a * saturate(gSsr.y) * shiny);
    }
#endif
#if LITE_STOCK
    float3 col = light * albedo + (env + o.spec) * mask * (wf * spec_occ);
#else
    // The ambient light from the reflection direction, by the surface's split sum (Karis' fit of GGX's, F0 x A + F90 x B).
    // With SH that's the room's light there; without, the lightmap's or vertex colour's. A material with a cube reflection
    // of its own (EnvMapPower above 0) keeps that for its own strength, as stock, and reflects the ambient by the base.
#ifdef HAS_gXfSHc
    around += to_lin(sh(R));
#endif
    const float rough = sqrt(s.a);
    const float4 r = rough * float4(-1.0, -0.0275, -0.572, 0.022) + float4(1.0, 0.0425, 1.04, -0.04);
    const float a004 = min(r.x * r.x, exp2(-9.28 * s.nv)) * r.x + r.y;
    const float2 ab_ = float2(-1.04, 1.04) * a004 + r.zw;
    const bool cubed = knobs.w > 0.0;
    const float3 f_amb = cubed ? min(s.f0, f_base) : s.f0;
    const float f90_amb = cubed ? saturate(50.0 * f_base) * K_FRESNEL : s.f90;
    const float3 amb_spec = around * ((f_amb * ab_.x + f90_amb * ab_.y) * (K_AMBIENT * spec_occ));
    // The game's own sum, in its gamma space; then the lite specular added in linear light, as what it adds to the game's
    // value (a value below 0 stays the game's). First the ambient's reflection, bent over toward its limit (by its
    // largest channel, so it keeps its colour); then the lights' highlights on top, unlimited.
    const float3 lit = light * albedo;
    float3 col = lit + env * mask * (wf * spec_occ);
    const float3 c0 = max(col, 0.0);
    float3 sheen = pow(pow(c0, LITE_GAMMA) + amb_spec, 1.0 / LITE_GAMMA) - c0;
    const float top = max(max(sheen.r, sheen.g), sheen.b) / max(K_AMB_MAX, 1e-4);
    sheen *= K_AMB_MAX > 0.0 ? rsqrt(1.0 + top * top) : 1.0;
    const float3 c1 = c0 + sheen;
    col += sheen + pow(pow(c1, LITE_GAMMA) + o.spec * spec_occ, 1.0 / LITE_GAMMA) - c1;
#if LITE_DEBUG == 1
    col -= lit;
#elif LITE_DEBUG == 2
    col = ramp(sqrt(s.a));
#endif
#endif

    col = lerp(col, gXfFogColor.rgb, fog);
    return float4(col * 0.5 + gXfLDR2Offset, alpha);
}

)hlsl"
