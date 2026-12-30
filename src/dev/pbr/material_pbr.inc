// The PBR pixel shader's source (PbrMaterials.cpp includes it as one string). Edit it here; it's split into raw
// strings under 16 KB each (MSVC's limit for one literal), joined by the compiler. In the game, Write Source puts a copy
// in nativePC\shader\pbr\material_pbr.hlsl, which is then used instead (Reload recompiles it).
R"hlsl(// material_pbr.hlsl: dmc4_hook PbrMaterials, the pixel shader of XfMaterialStandard's lit SPECULAR_RIM permutations.
// Plan and evidence: Vibed\PBR\README.md. The stock vertex shader and the engine's parameter uploads stay, so:
//   - the inputs below are the stock vertex shader's outputs, by semantic;
//   - every parameter's register comes from the replaced shader's constant table: the mod defines REG_<name> (b0, c16,
//     s2, ...) and HAS_<name> for each one it lists, and nothing else may be read;
//   - the permutation comes in as LIGHTING (1 4SPOT, 2 SH4SPOT, 3 EMITSH4SPOT, 4 THINSH4SPOT), NORMALMAP (0 / 1, or 3 = the
//     game's PARALLAX permutations, static models only: a normal map and a height map, see Parallax below), LIGHTMAP (0 NONE,
//     1 STANDARD, 2 SHADOW, 5 VCOLOR).
// Settings: PBR_SHADOW (1: the stage shadow is shaded here, see "the stage shadow" below; the Shadows mod binds its maps),
// PBR_LINEAR (light in linear space, the scene stays gamma), PBR_SIMPLE_SPEC (the 4 point lights get specular),
// PBR_REFLECT (what reflects: 0 the scene's ambient light, 1 the cube relit to it, 2 the cube as is; see below), PBR_DEBUG
// (0 off, 1 albedo, 2 normal, 3 roughness, 4 metal, 5 occlusion, 6 diffuse light, 7 specular, 8 sheen, 9 hair strands),
// PBR_ENERGY, PBR_SHEEN, PBR_HAIR, PBR_POM_STEPS (below).
//
// The material (Albam's PBR mode):
//   MaskMap = ORM: R occlusion, G roughness (perceptual), B metal, A 1 - sheen (cloth, velvet: 0 = full sheen; DXT1 masks
//     and the engine's NullWhite read 1, no sheen). The sheen's roughness, tint and strength are Tuning values (SHEEN_*).
//   gXfFresnelFactor = (roughness scale, metal scale, dielectric F0, reflection strength): the record's FresnelFactor,
//     FresnelBias, SpecularPow and EnvMapPower (x mColor2.w)
//   Hair = a negative metal scale (hair is never metal), its size the strands' direction from root to tip in the tangent
//     frame: 1 along the bitangent (the normal map's green axis), 2 against it, 3 along the tangent (its red axis), 4
//     against it. MaskMap B is then the strands' variation (1 = none, as without a mask; lower moves the texel's
//     highlights along the strands by up to HAIR_VARIATION); dielectric F0 0.046 is hair's (IOR 1.55). Needs a normal map
//     (the tangent frame) and not THIN: otherwise a hair material is shaded as plain PBR. See PBR_HAIR below.
//   gXfEnvMapFactor = the environment cube's last mip (envmap_bias 5): roughness 1 reads it
//   Parallax (normal map function PARALLAX; the game has those permutations for static models only, and no game file
//     uses them): AdditionalMap A = height, 1 = the surface as modelled .. 0 = deepest (a DXT1 map, or none, reads 1:
//     flat). gXfParallaxFactor.xy (the record's parallax_factor x, y) = how far the deepest point lies below the surface,
//     in UV units along u and v; a negative value where that UV axis runs against the tangent / bitangent (a mirrored
//     UV). The stock shader shifts the UVs once by height x factor; this one walks the eye ray through the height field
//     (parallax occlusion mapping, PBR_POM_STEPS).
// Subsurface scattering = lighting THINSH4SPOT (LIGHTING 4), the game's own "light through thin surfaces" permutation:
//   gXfLightMapScale (the record's lightmap_factor, the stock THIN colour) = the scatter colour: its largest channel is how
//     far light spreads past the shadow line (0 none .. 1 far), its hue (half desaturated) the colour of that light, and
//     it is the colour of light coming through. Skin ~ (0.5, 0.2, 0.12).
//   AdditionalMap R = thickness (0 thin: ears, fingers, nostrils, light comes through .. 1 thick: none), G = where it
//     scatters (0 = plain PBR: nails, eyebrows). No texture = the engine's NullWhite: scatters everywhere, transmits nowhere.

#ifndef PBR_LINEAR
#define PBR_LINEAR 1
#endif
// LIGHT_GAMMA: with Linear lighting on, the exponent textures and light colours are converted with on the way in (and back
// on the way out). 2.2 = true linear lighting; 1.0 = the game's own gamma-space lighting; in between trades the cleaner
// light falloff of linear for a closer match with the vanilla models and stages around (the user, 2026-11-14: linear
// looks better, gamma fits the surroundings better).
#ifndef LIGHT_GAMMA
#define LIGHT_GAMMA 2.2
#endif
#ifndef PBR_SIMPLE_SPEC
#define PBR_SIMPLE_SPEC 1
#endif
#ifndef PBR_DEBUG
#define PBR_DEBUG 0
#endif
#ifndef PBR_REFLECT
#define PBR_REFLECT 0
#endif
#ifndef PBR_SHADOW
#define PBR_SHADOW 1
#endif
#ifndef PBR_CUBE_CONE
#define PBR_CUBE_CONE 0         // 1: rough reflections averaged over a cone of a mid mip (see cube_radiance)
#endif
#ifndef PBR_SHADOW_TAPS
#define PBR_SHADOW_TAPS 16
#endif

// ---- subsurface scattering tuning (defaults; the PbrMaterials panel's Tuning sliders override them live) ----
// SSS_WIDTH: scales how far light reaches past the shadow line (1 = the material's scatter colour as authored).
// SSS_SATURATION: how much of the scatter colour's hue the extra light takes (0 = neutral, 1 = the full colour).
// SSS_STRENGTH: scales the extra light itself (0 = no scattering, plain PBR).
#ifndef SSS_WIDTH
#define SSS_WIDTH 0.7
#endif
#ifndef SSS_SATURATION
#define SSS_SATURATION 0.37
#endif
#ifndef SSS_STRENGTH
#define SSS_STRENGTH 1.0
#endif

// ---- reflection tuning ----
// REFLECT_STRENGTH: scales every PBR material's reflection of its surroundings (light highlights aren't affected). The
// stock character shaders reflect nothing (EnvMapPower 0), so in dim places, where nearly all light is ambient, PBR's
// reflection of that ambient made dark materials look glossy next to vanilla models.
// VERTEX_AO: how much the per-vertex occlusion (tangent.w, Albam's mtfw_tangent_w; the stock shaders darken direct light
// by it) also occludes the ambient light and its reflection (0 = direct light only, as the stock shaders).
#ifndef REFLECT_STRENGTH
#define REFLECT_STRENGTH 1.0
#endif
#ifndef VERTEX_AO
#define VERTEX_AO 1.0
#endif
// TRANSMISSION: scales the light coming through thin parts from behind (THINSH4SPOT, AdditionalMap R < 1).
#ifndef TRANSMISSION
#define TRANSMISSION 1.1
#endif

// ---- energy and sheen ----
// PBR_ENERGY 1: reflections from the split-sum of this shader's own GGX (exact height-correlated Smith, Schlick Fresnel;
// fitted in dfg_ab) and the energy single scattering loses on rough surfaces given back (multiple scattering, Fdez-Aguera
// 2019: specular x 1 + F0 (1 / E - 1)). Karis' analytic fit, used until 2026-11-29, is a fit of another BRDF: smooth
// reflections came out 11 % dark and rough ones at normal view 45 % bright (0.45 against 0.31), and a fully rough metal
// kept a third of its light. 0: that fit, no compensation (A / B comparisons).
// PBR_SHEEN 1: a sheen layer (cloth, velvet; Charlie distribution, Estevez & Kulla 2017, Neubelt visibility, as
// Filament / glTF KHR_materials_sheen) where the mask map's alpha is below 1, over the rest by its directional albedo.
// SHEEN_ROUGHNESS: its perceptual roughness (0.3 .. 1; low = a thin bright rim, high = a broad soft glow).
// SHEEN_TINT: its colour, 0 = white .. 1 = the albedo's hue. SHEEN_STRENGTH: scales it.
#ifndef PBR_ENERGY
#define PBR_ENERGY 1
#endif
#ifndef PBR_SHEEN
#define PBR_SHEEN 1
#endif
#ifndef SHEEN_ROUGHNESS
#define SHEEN_ROUGHNESS 0.5
#endif
#ifndef SHEEN_TINT
#define SHEEN_TINT 0.0
#endif
#ifndef SHEEN_STRENGTH
#define SHEEN_STRENGTH 1.0
#endif

// ---- hair ----
// PBR_HAIR 1: hair materials (a negative metal scale, see the material above) get hair highlights instead of GGX's round
// one: Marschner et al. 2003's three lobes along the strands, in the approximation of Karis 2016 ("Physically Based Hair
// Shading in Unreal", Unreal's HairShading): R, the white reflection off the strands' surface, a band moved toward the
// roots; TRT, light that went in and reflected off the strand's far side, coloured by the hair, moved toward the tips; TT,
// light through the hair from behind, kept to the silhouettes (hair cards sit on a head, which blocks it elsewhere). The
// material's roughness is the bands' width. R and TRT fade past the cards' shadow line (no self-shadowing otherwise).
// The surroundings reflect by the lobes' albedo, from the longitudinal mirror of the view.
// HAIR_SHIFT: the strands' cuticle tilt, radians (Unreal's 0.035: R at -2x, TT at 1x, TRT at 4x).
// HAIR_VARIATION: how far the mask's B moves a texel's highlights along the strands (sine units).
// HAIR_BACKLIGHT: scales the light through the hair from behind (TT).
#ifndef PBR_HAIR
#define PBR_HAIR 1
#endif
#ifndef HAIR_SHIFT
#define HAIR_SHIFT 0.035
#endif
#ifndef HAIR_VARIATION
#define HAIR_VARIATION 0.2
#endif
#ifndef HAIR_BACKLIGHT
#define HAIR_BACKLIGHT 1.0
#endif

// ---- parallax ----
// PBR_POM_STEPS: the steps the eye ray takes through the height field at grazing angles (a quarter of them looking
// straight on); the crossing is then refined between the last two steps. More = fewer stair-steps on deep relief.
#ifndef PBR_POM_STEPS
#define PBR_POM_STEPS 24
#endif

// ---- live tuning ----
// The PbrMaterials panel's Tuning sliders write the values above into c200 / c201 / c220 every frame and whenever one of
// these shaders is bound, with c201.w = 1 (no game pixel shader uses a float register above c61, and the engine uploads
// each parameter to its own register only; other mods' shaders use c210-c223, hence the write at every bind). Until it has
// (a dmc4_hook without the sliders, the first frame after a device reset) the defines above apply.
float4 gPbrTune0 : register(c200);     // SSS width, SSS saturation, SSS strength, reflection strength
float4 gPbrTune1 : register(c201);     // vertex occlusion, light gamma, transmission, 1 = written by the panel
#define TUNE0 (gPbrTune1.w > 0.5 ? gPbrTune0 : float4(SSS_WIDTH, SSS_SATURATION, SSS_STRENGTH, REFLECT_STRENGTH))
#define TUNE1 (gPbrTune1.w > 0.5 ? gPbrTune1.xyz : float3(VERTEX_AO, LIGHT_GAMMA, TRANSMISSION))
#define K_SSS_WIDTH        (TUNE0.x)
#define K_SSS_SATURATION   (TUNE0.y)
#define K_SSS_STRENGTH     (TUNE0.z)
#define K_REFLECT_STRENGTH (TUNE0.w)
#define K_VERTEX_AO        (TUNE1.x)
#define K_LIGHT_GAMMA      (TUNE1.y)
#define K_TRANSMISSION     (TUNE1.z)
float4 gPbrTune2 : register(c220);     // sheen roughness, sheen tint, sheen strength, hair backlight
#define TUNE2 (gPbrTune1.w > 0.5 ? gPbrTune2 : float4(SHEEN_ROUGHNESS, SHEEN_TINT, SHEEN_STRENGTH, HAIR_BACKLIGHT))
#define K_SHEEN_ROUGHNESS  (TUNE2.x)
#define K_SHEEN_TINT       (TUNE2.y)
#define K_SHEEN_STRENGTH   (TUNE2.z)
#define K_HAIR_BACKLIGHT   (TUNE2.w)
#ifndef NORMALMAP
#define NORMALMAP 1
#endif
#ifndef LIGHTMAP
#define LIGHTMAP 0
#endif
#ifndef LIGHTING
#define LIGHTING 2
#endif
// hair needs the tangent frame (a normal map); a THIN material (subsurface) isn't hair (hair's TT is its light through)
#define HAIR_ON (PBR_HAIR && NORMALMAP == 1 && LIGHTING != 4)
// a tangent frame comes in with a normal map, plain or PARALLAX
#define TBN (NORMALMAP == 1 || NORMALMAP == 3)
#if NORMALMAP == 3 && defined(HAS_gXfParallaxFactor) && defined(HAS_XfSamplerAdditionalMap) && defined(HAS_gXfEyePos)
#define POM_ON 1
#else
#define POM_ON 0
#endif

#define PI 3.14159265
)hlsl"
R"hlsl(
// ---- parameters (registers from the replaced shader) ----
#ifdef HAS_gXfLightEnable0
bool gXfLightEnable0 : register(REG_gXfLightEnable0);
#endif
#ifdef HAS_gXfLightEnable1
bool gXfLightEnable1 : register(REG_gXfLightEnable1);
#endif
#ifdef HAS_gXfLightEnable2
bool gXfLightEnable2 : register(REG_gXfLightEnable2);
#endif
#ifdef HAS_gXfLightEnable3
bool gXfLightEnable3 : register(REG_gXfLightEnable3);
#endif
#ifdef HAS_gXfSimpleLightEnable0
bool gXfSimpleLightEnable0 : register(REG_gXfSimpleLightEnable0);
#endif
#ifdef HAS_gXfSimpleLightEnable1
bool gXfSimpleLightEnable1 : register(REG_gXfSimpleLightEnable1);
#endif
#ifdef HAS_gXfSimpleLightEnable2
bool gXfSimpleLightEnable2 : register(REG_gXfSimpleLightEnable2);
#endif
#ifdef HAS_gXfSimpleLightEnable3
bool gXfSimpleLightEnable3 : register(REG_gXfSimpleLightEnable3);
#endif
#ifdef HAS_gXfLightParam
float4 gXfLightParam[16] : register(REG_gXfLightParam);
#endif
#ifdef HAS_gXfSHc
float4 gXfSHc[7] : register(REG_gXfSHc);
#endif
#ifdef HAS_gXfLightSimple
float4 gXfLightSimple[8] : register(REG_gXfLightSimple);
#endif
#ifdef HAS_gXfEyePos
float3 gXfEyePos : register(REG_gXfEyePos);
#endif
#ifdef HAS_gXfLDR2Offset
float gXfLDR2Offset : register(REG_gXfLDR2Offset);
#endif
#ifdef HAS_gXfFogEnable
float gXfFogEnable : register(REG_gXfFogEnable);
#endif
#ifdef HAS_gXfFogFactor
float4 gXfFogFactor : register(REG_gXfFogFactor);
#endif
#ifdef HAS_gXfFogPlane
float4 gXfFogPlane : register(REG_gXfFogPlane);
#endif
#ifdef HAS_gXfFogColor
float4 gXfFogColor : register(REG_gXfFogColor);
#endif
#ifdef HAS_gXfBaseMapScale
float4 gXfBaseMapScale : register(REG_gXfBaseMapScale);
#endif
#ifdef HAS_gXfBlendFactor
float gXfBlendFactor : register(REG_gXfBlendFactor);
#endif
#ifdef HAS_gXfDetailFactor
float4 gXfDetailFactor : register(REG_gXfDetailFactor);
#endif
#ifdef HAS_gXfFresnelFactor
float4 gXfFresnelFactor : register(REG_gXfFresnelFactor);
#endif
#ifdef HAS_gXfEnvMapFactor
float gXfEnvMapFactor : register(REG_gXfEnvMapFactor);
#endif
#ifdef HAS_gXfLightMapScale
float3 gXfLightMapScale : register(REG_gXfLightMapScale);
#endif
#ifdef HAS_gXfParallaxFactor
float4 gXfParallaxFactor : register(REG_gXfParallaxFactor);
#endif
#ifdef HAS_XfSamplerAlbedoMap
sampler2D XfSamplerAlbedoMap : register(REG_XfSamplerAlbedoMap);
#endif
#ifdef HAS_XfSamplerNormalMap
sampler2D XfSamplerNormalMap : register(REG_XfSamplerNormalMap);
#endif
#ifdef HAS_XfSamplerMaskMap
sampler2D XfSamplerMaskMap : register(REG_XfSamplerMaskMap);
#endif
#ifdef HAS_XfSamplerEnvironmentMap
samplerCUBE XfSamplerEnvironmentMap : register(REG_XfSamplerEnvironmentMap);
#endif
#ifdef HAS_XfSamplerLightMap
sampler2D XfSamplerLightMap : register(REG_XfSamplerLightMap);
#endif
#ifdef HAS_XfSamplerShadowMap
sampler2D XfSamplerShadowMap : register(REG_XfSamplerShadowMap);
#endif
#ifdef HAS_XfSamplerAdditionalMap
sampler2D XfSamplerAdditionalMap : register(REG_XfSamplerAdditionalMap);
#endif

// ---- inputs: the stock vertex shader's outputs (Vibed\PBR\README.md: TEXCOORD3 is the lightmap UV when there is one,
// then the tangent frame, or the normal alone) ----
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
    float3 wpos : TEXCOORD1;    // world position
    float2 uv2  : TEXCOORD2;    // normal / mask / additional map UV
#if LIGHTMAP == 1 || LIGHTMAP == 2
    float2 uv3  : TEXCOORD3;    // lightmap / shadow map UV
#endif
#if LIGHTMAP == 5
    float3 vcol : COLOR0;       // vertex colour: rgb ambient, r specular occlusion
#endif
#if TBN
    float3 tan  : TC_N0;
    float3 bin  : TC_N1;
    float3 nrm  : TC_N2;
#else
    float3 nrm  : TC_N0;
#endif
#if PBR_SHADOW
    float2 vpos : VPOS;         // the pixel's screen position: the shadow filter's per-pixel turn
#endif
};

// ---- helpers ----
float3 to_lin(float3 c) {
#if PBR_LINEAR
    return pow(max(c, 0.0), K_LIGHT_GAMMA);
#else
    return c;
#endif
}

float3 to_out(float3 c) {
#if PBR_LINEAR
    return pow(max(c, 0.0), 1.0 / K_LIGHT_GAMMA);
#else
    return c;
#endif
}

struct Surf {
    float3 N, V, f0;
    float  nv, a, a2;
    float3 Ng;          // the vertex normal (no normal map)
    float3 Nb;          // the normal seen by scattered light: the normal map's detail blurred toward Ng
    float  wrap;        // how far scattered light reaches past the shadow line (0 = Lambert)
    float3 tint;        // the colour of that extra light (the scatter colour, half desaturated)
    float3 ms;          // the specular's multiple-scattering gain, 1 + F0 (1 / E - 1) (PBR_ENERGY)
    float3 sheen;       // the sheen's colour x amount (0 = none, PBR_SHEEN)
    float  sa;          // its roughness (alpha = perceptual squared)
    float  base;        // what the sheen leaves of the layers under it, 1 - max(sheen) x its albedo
    float  hair;        // 1 = a hair material (PBR_HAIR)
    float3 T;           // hair: the strands' direction, root to tip
    float  hshift;      // hair: this texel's highlight offset along the strands (sine units)
    float3 col;         // hair: the albedo, the colour light takes inside the strands (pow: kept above 0)
};

#if HAIR_ON
// ---- hair (PBR_HAIR, see the defines above; Karis 2016's form of Marschner's lobes) ----
// a normalized Gaussian of width b (the lobes' spread along the strands), and Schlick's Fresnel
float hair_g(float b, float t) { return exp(-0.5 * t * t / (b * b)) / (2.5066283 * b); }
float hair_f(float f0, float c) { return f0 + (1.0 - f0) * pow(1.0 - saturate(c), 5.0); }

// how much a texel shows the light through the hair: the silhouettes (cards seen edge on)
float hair_rim(Surf s) { return (1.0 - saturate(s.nv)) * (1.0 - saturate(s.nv)); }

// The hair's specular for light L, as a BRDF x cosine (add_light scales it by pi as the GGX): R and TRT weighed by r_w,
// TT by tt_w.
float3 hair_spec(Surf s, float3 L, float r_w, float tt_w) {
    const float sl = dot(s.T, L), sv = dot(s.T, s.V);       // sines of the longitudinal angles
    const float cl = sqrt(saturate(1.0 - sl * sl)), cv = sqrt(saturate(1.0 - sv * sv));
    const float cos_d = max(sqrt(saturate(0.5 + 0.5 * (cl * cv + sl * sv))), 0.05);   // cos of half their difference
    const float3 Lp = L - sl * s.T, Vp = s.V - sv * s.T;
    const float cos_phi = dot(Lp, Vp) * rsqrt(dot(Lp, Lp) * dot(Vp, Vp) + 1e-4);       // the azimuth around the strand
    const float cos_hphi = sqrt(saturate(0.5 + 0.5 * cos_phi));
    const float t = sl + sv - s.hshift;
    const float b = max(s.a, 0.04);                         // roughness squared (with the specular anti-aliasing)
    const float f0 = s.f0.x;
    // R: off the surface, white; the tilted cuticle's shift as Unreal computes it
    const float sa = sin(-2.0 * HAIR_SHIFT), ca = cos(-2.0 * HAIR_SHIFT);
    const float shift_r = 2.0 * sa * (ca * cos_hphi * cv + sa * sv);
    float3 S = hair_g(max(b * 1.4142136 * cos_hphi, 0.01), t - shift_r) * (0.25 * cos_hphi)
             * hair_f(f0, sqrt(saturate(0.5 + 0.5 * dot(L, s.V))));
    // TRT: in, off the strand's far side, out: the hair's colour
    const float f2 = hair_f(f0, cos_d * 0.5);
    S += hair_g(b * 2.0, t - 4.0 * HAIR_SHIFT) * exp(17.0 * cos_phi - 16.78) * ((1.0 - f2) * (1.0 - f2) * f2)
       * pow(max(s.col, 1e-4), 0.8 / cos_d);
    S *= r_w;
    // TT: through the strand, from behind
    [branch] if (tt_w > 0.001) {
        const float a = 1.0 / (1.19 / cos_d + 0.36 * cos_d);
        const float h = cos_hphi * (1.0 + a * (0.6 - 0.8 * cos_phi));
        const float f = hair_f(f0, cos_d * sqrt(saturate(1.0 - h * h)));
        S += hair_g(b * 0.5, t - HAIR_SHIFT) * exp(-3.65 * cos_phi - 3.98) * ((1.0 - f) * (1.0 - f))
           * pow(max(s.col, 1e-4), 0.5 * sqrt(saturate(1.0 - h * h * a * a)) / cos_d) * tt_w;
    }
    return S;
}

// The hair's albedo toward the surroundings (an even light; checked against the lobes' integrals, Vibed/PBR/fit/
// hair_check.py): R ~ its Fresnel at 0.5 sqrt(cos theta_v) (the azimuths away from the mirror reflect more; within ~10 %),
// TRT ~ 0.76 x its Fresnel and colour (the azimuth integral of exp(17 cos - 16.78)); tt = TT's, from behind (~1 x its
// Fresnel and colour). TRT and TT match the integrals within a few percent.
float3 hair_env(Surf s, out float3 tt) {
    const float sv = dot(s.T, s.V);
    const float cv = max(sqrt(saturate(1.0 - sv * sv)), 0.05);
    const float ft = hair_f(s.f0.x, cv);
    const float f2 = hair_f(s.f0.x, cv * 0.5);
    tt = (1.0 - ft) * (1.0 - ft) * pow(max(s.col, 1e-4), 0.5 / cv);
    return hair_f(s.f0.x, 0.5 * sqrt(cv)) + 0.76 * (1.0 - f2) * (1.0 - f2) * f2 * pow(max(s.col, 1e-4), 0.8 / cv);
}
#endif

// One light: diffuse (before albedo, times 1 - F) and specular into the sums. Lights are in the stock shader's units, where a
// white Lambert surface shows the light's colour x N.L (no 1 / pi), so the specular BRDF is scaled by pi to match.
void add_light(inout float3 diff, inout float3 spec, Surf s, float3 L, float3 radiance, float dfac, bool with_spec) {
    const float nl = saturate(dot(s.N, L));
    const float3 H = normalize(L + s.V);
    const float nh = saturate(dot(s.N, H));
    const float vh = saturate(dot(s.V, H));
    const float3 F = s.f0 + (1.0 - s.f0) * pow(1.0 - vh, 5.0);
#if LIGHTING == 4
    // Subsurface scattering, the cheap form of pre-integrated skin: Lambert as for any material, plus the light that
    // scatters past the shadow line (wrapped Lambert on a blurred normal) where it exceeds Lambert, in the scatter tint.
    // The first version wrapped and blurred each channel by its own width, so red was lit apart from green and blue on
    // every shadow edge and normal-map bump, and linear lighting turned that into pink skin (2B, 2026-11-14).
    // Energy-conserving wrap, / (1 + w)^2: below Lambert on the lit side, so the extra light is only a band around the
    // shadow line (N.L < w / ((1 + w)^2 - 1), 0.4 for w = 0.5). The plain / (1 + w) form added up to a third of the light
    // over the whole lit side, and pale skin under a strong light clipped to pink (2B, 2026-11-14).
    const float lam = saturate(dot(s.N, L));
    const float scat = saturate((dot(s.Nb, L) + s.wrap) / ((1.0 + s.wrap) * (1.0 + s.wrap)));
    diff += radiance * (lam + max(scat - lam, 0.0) * K_SSS_STRENGTH * s.tint) * dfac * (1.0 - F) * s.base;
#else
    diff += radiance * (nl * dfac) * (1.0 - F) * s.base;
#endif
    if (with_spec) {
#if HAIR_ON
        // hair: R and TRT fade a little past the card's shadow line, TT only on the silhouettes
        [branch] if (s.hair > 0.5) {
            const float face = saturate((dot(s.N, L) + 0.3) / 1.3);
            spec += radiance * (PI * s.base) * hair_spec(s, L, face, hair_rim(s) * max(K_HAIR_BACKLIGHT, 0.0));
        } else
#endif
        {
            const float d = nh * nh * (s.a2 - 1.0) + 1.0;
            const float D = s.a2 / (PI * d * d);
            const float Vis = 0.5 / (nl * (s.nv * (1.0 - s.a) + s.a) + s.nv * (nl * (1.0 - s.a) + s.a) + 1e-5);
            spec += radiance * (nl * D * Vis * PI * s.base) * F * s.ms;
        }
#if PBR_SHEEN
        // the sheen: Charlie D = (2 + 1 / a) sin^(1 / a) / 2 pi, Neubelt V = 1 / 4 (N.L + N.V - N.L N.V); no Fresnel
        [branch] if (s.base < 1.0) {
            const float Ds = (2.0 + 1.0 / s.sa) * pow(max(1.0 - nh * nh, 1e-6), 0.5 / s.sa) * (0.5 / PI);
            const float Vs = 0.25 / (nl + s.nv - nl * s.nv + 1e-5);
            spec += radiance * (nl * Ds * Vs * PI) * s.sheen;
        }
#endif
    }
}
)hlsl"
R"hlsl(
#if LIGHTING == 4
// Light coming through from behind (DICE's fast translucency, Barre-Brisebois & Bouchard 2011): strongest where the light
// shines straight through toward the eye, plus a little from any light behind the surface. Times thinness and the scatter
// colour in main().
float transmit(Surf s, float3 L) {
    const float3 Lt = normalize(L + s.Ng * 0.3);
    return pow(saturate(dot(s.V, -Lt)), 6.0) * 1.5 + saturate(-dot(s.Ng, L)) * 0.3;
}
#endif

#ifdef HAS_gXfLightParam
// Spot light i (gXfLightParam[4i..4i+3]), as the stock shader attenuates it.
void spot(inout float3 diff, inout float3 spec, inout float3 back, Surf s, float3 wpos, int i) {
    const float4 p0 = gXfLightParam[4 * i], p1 = gXfLightParam[4 * i + 1], p2 = gXfLightParam[4 * i + 2], p3 = gXfLightParam[4 * i + 3];
    const float3 lv = p1.xyz - wpos;
    const float d2 = dot(lv, lv);
    const float inv = rsqrt(d2);
    const float3 L = lv * inv;
    const float fall = 1.0 - saturate((d2 * inv - p0.w) * p1.w);
    const float cone = min(max(p3.w, (dot(-p2.xyz, L) - p3.x) * p3.y), 1.0);
    const float3 radiance = to_lin(p0.rgb) * (fall * cone);
    add_light(diff, spec, s, L, radiance, p3.z, true);
#if LIGHTING == 4
    back += radiance * transmit(s, L);
#endif
}
#endif

#ifdef HAS_gXfLightSimple
// Point light i (gXfLightSimple[2i..2i+1]): diffuse only in the stock shader.
void simple(inout float3 diff, inout float3 spec, inout float3 back, Surf s, float3 wpos, int i) {
    const float4 p0 = gXfLightSimple[2 * i], p1 = gXfLightSimple[2 * i + 1];
    const float3 lv = p1.xyz - wpos;
    const float d2 = dot(lv, lv);
    const float inv = rsqrt(d2);
    const float3 L = lv * inv;
    const float3 radiance = to_lin(p0.rgb) * (1.0 - saturate((d2 * inv - p0.w) * p1.w));
    add_light(diff, spec, s, L, radiance, 1.0, PBR_SIMPLE_SPEC != 0);
#if LIGHTING == 4
    back += radiance * transmit(s, L);
#endif
}
#endif

#ifdef HAS_gXfSHc
float3 sh(float3 n) {
    const float4 n4 = float4(n, 1.0);
    const float4 q = n.yzzx * n.xyzz;
    const float3 a = float3(dot(gXfSHc[0], n4), dot(gXfSHc[1], n4), dot(gXfSHc[2], n4));
    const float3 b = float3(dot(gXfSHc[3], q), dot(gXfSHc[4], q), dot(gXfSHc[5], q));
    return max(a + b + gXfSHc[6].rgb * (n.x * n.x - n.y * n.y), 0.0);
}
#endif

// Debug views of one value: a dim colour ramp (0 dark blue, 0.25 blue, 0.5 cyan-green, 0.75 yellow, 1 dark red), not grey. The game's
// auto exposure and bloom scale grey: on a dark stage 0.75 came out white and glowing, and close values looked the same.
float3 ramp(float v) {
    v = saturate(v);
    const float3 c = saturate(1.5 - abs(4.0 * v - float3(3.0, 2.0, 1.0)));   // "jet": dark blue, blue, cyan, green, yellow, red
    return c * 0.18;
}

// Specular occlusion from ambient occlusion (Lagarde & de Rousiers 2014): occluded places reflect less of the
// surroundings, rough surfaces more so.
float spec_occlusion(float nv, float occlusion, float rough) {
    return saturate(pow(nv + occlusion, exp2(-16.0 * rough - 1.0)) - 1.0 + occlusion);
}

// The split-sum environment BRDF's scale and bias (reflection = F0 x A + B; A + B = E, the share of light a surface of F0 1
// reflects), no lookup texture. PBR_ENERGY 1: a least-squares fit of this shader's GGX (exact height-correlated Smith,
// Schlick Fresnel), computed by importance sampling over perceptual roughness 0.03 .. 1 and N.V 0.02 .. 1, as polynomials of
// degree 5 in u = 2 roughness - 1 and w = 2 sqrt(N.V) - 1; worst error 0.019, mean 0.002 (Vibed\PBR\README.md "Energy").
// 0: Karis' analytic fit, used until 2026-11-29.
float2 dfg_ab(float rough, float nv) {
#if PBR_ENERGY
    const float u = 2.0 * saturate(rough) - 1.0;
    const float w = 2.0 * sqrt(clamp(nv, 0.02, 1.0)) - 1.0;
    return saturate(mad(mad(mad(mad(mad(mad(mad(mad(mad(mad(float2(-1.5882581, 0.88001777), w, float2(1.6428305, -1.6831142)), w, float2(1.4773571, 0.35439285)), w, float2(-1.5337594, 0.89742107)), w, float2(-0.089525986, -0.48232693)), w, float2(0.11325159, 0.033176829)), u, mad(mad(mad(mad(mad(float2(0.68751472, 0.053083541), w, float2(-1.5302022, 0.58697015)), w, float2(0.28226493, -0.85903843)), w, float2(1.2008256, -0.12476406)), w, float2(-0.44826801, 0.47846736)), w, float2(-0.0011211103, -0.12452434))), u, mad(mad(mad(mad(mad(float2(1.962672, -1.376285), w, float2(-1.5855697, 2.1288395)), w, float2(-2.5113091, 0.1726075)), w, float2(1.8179318, -1.4065319)), w, float2(0.51964412, 0.42354671)), w, float2(-0.20272072, 0.051743993))), u, mad(mad(mad(mad(mad(float2(-0.79525318, 0.1532471), w, float2(1.6705017, -0.88271311)), w, float2(-0.090079906, 0.71982247)), w, float2(-1.6069117, 0.54186964)), w, float2(0.46262419, -0.69421648)), w, float2(-0.084744382, 0.15344725))), u, mad(mad(mad(mad(mad(float2(-0.45823014, 0.4289217), w, float2(-0.077163698, -0.29267056)), w, float2(1.1794472, -0.51197239)), w, float2(-0.045280102, 0.17212616)), w, float2(-0.97874801, 0.3969465)), w, float2(0.0069534255, -0.18756689))), u, mad(mad(mad(mad(mad(float2(0.16085111, -0.081139044), w, float2(-0.15249938, 0.060462967)), w, float2(-0.23007897, 0.1105449)), w, float2(0.23994716, -0.013724114)), w, float2(0.13798056, -0.15912246)), w, float2(0.75809835, 0.082591954))));
#else
    const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
    const float4 c1 = float4(1.0, 0.0425, 1.04, -0.04);
    const float4 r = rough * c0 + c1;
    const float a004 = min(r.x * r.x, exp2(-9.28 * nv)) * r.x + r.y;
    return float2(-1.04, 1.04) * a004 + r.zw;
#endif
}
float3 env_brdf(float3 f0, float rough, float nv) {
    const float2 ab = dfg_ab(rough, nv);
    return f0 * ab.x + ab.y;
}

#if PBR_SHEEN
// The sheen's directional albedo (Charlie D x Neubelt V over the hemisphere) for its perceptual roughness 0.3 .. 1: a fit of
// degree 3 in u = 2 roughness - 1 and w = 2 sqrt(N.V) - 1, worst error 0.015. The layers below get 1 - max(sheen) x this,
// and the surroundings' light reflects by sheen x this.
float sheen_albedo(float srough, float nv) {
    const float u = 2.0 * clamp(srough, 0.3, 1.0) - 1.0;
    const float w = 2.0 * sqrt(clamp(nv, 0.02, 1.0)) - 1.0;
    return max(mad(mad(mad(mad(mad(mad(0.066149298, w, -0.38125715), w, 0.19386639), w, 0.052377754), u, mad(mad(mad(-0.028363909, w, 0.66324224), w, -0.49680604), w, -0.064657904)), u, mad(mad(mad(-0.08236304, w, -0.36852405), w, 0.57659055), w, -0.023420938)), u, mad(mad(mad(0.048357912, w, 0.086696411), w, -0.53389322), w, 0.43218954)), 0.0);
}
#endif

#ifdef HAS_XfSamplerEnvironmentMap
// A cube texel: rgb gamma, alpha a linear HDR scale (rgb / a). Converting the decoded value instead turned DefaultCube_CM's
// hot spots (8 decoded) into 97 and lit the silhouettes in sparkles.
float3 cube_decode(float4 c) { return to_lin(c.rgb) / max(c.a, 1.0 / 255.0); }

// The cube's light from direction R for a roughness. Its mips blur it, but only down to 16 x 16 per face: D3D9 has no
// seamless cube filtering and the game's mips are box filtered, so the 1 x 1 .. 4 x 4 mips drew each face as a flat patch
// with hard edges on rough spheres (the PBR test spheres, 2026-11-14), and a cone of taps on the 8 x 8 mip still showed
// the texels' edges ("football patches": the engine samples the cube with point filtering; PbrMaterials' Smooth cube
// filtering makes it linear). Past that mip the blur is 16 taps of the 16 x 16 mip on a spiral (Vogel) disc around R,
// weighted toward the centre and wider with the roughness (half-angle up to ~68 deg), so it crosses the faces' edges
// smoothly. lod_range = the cube's last mip (gXfEnvMapFactor with envmap_bias 5).
float3 cube_radiance(float3 R, float rough, float lod_range) {
#if !PBR_CUBE_CONE
    // the plain way (the default since 2026-11-14, a friend of the user's: "just turn on filtering"): the mip for the
    // roughness, filtered by the sampler (PbrMaterials' Smooth cube filtering makes it trilinear)
    return cube_decode(texCUBElod(XfSamplerEnvironmentMap, float4(R, rough * lod_range)));
#endif
    const float cap = max(lod_range - 4.0, 0.0);            // the 16 x 16 mip
    const float lod = rough * lod_range;
    if (lod <= cap) return cube_decode(texCUBElod(XfSamplerEnvironmentMap, float4(R, lod)));
    const float spread = 2.5 * saturate((lod - cap) / max(lod_range - cap, 1e-3));   // tan of the cone's half-angle
    const float3 t1 = normalize(cross(R, abs(R.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0)));
    const float3 t2 = cross(R, t1);
    float3 sum = 0;
    float weight = 0;
    [loop] for (int k = 0; k < 16; ++k) {
        const float r = sqrt((k + 0.5) / 16.0);
        float2 sc;
        sincos(k * 2.3999632, sc.x, sc.y);
        const float w = 1.0 - 0.6 * r * r;                  // more of the centre, as a lobe has
        const float3 d = normalize(R + (t1 * sc.y + t2 * sc.x) * (r * spread));
        sum += w * cube_decode(texCUBElod(XfSamplerEnvironmentMap, float4(d, cap)));
        weight += w;
    }
    return sum / weight;
}
#endif

)hlsl"
R"hlsl(
// ---- the stage shadow (dmc4_hook Shadows step 3, Vibed\Shadows\README.md) ----
// The game draws the stage shadow as a pass of its own (tXfMaterialShadowReceiver) that pulls finished pixels toward a flat
// colour, so highlights and scattered light stayed visible inside shadows. With the Shadows mod's "Shadows in PBR
// materials" that pass skips these materials (hooks at its two material gates, 0x9F33B6 / 0x5287C2) and the shadow is
// shaded here: the same three cascade maps (s13-s15, bound by the mod, point sampled), the mod's contact-hardening filter,
// the stock CASTER receiver's darkening (toward the shadow colour by its darkness; faces turning from the shadow's light
// darken by XfShadowBorderGradation), and no direct highlights or light through thin parts where it darkens.
#if PBR_SHADOW
// [0] light size (penumbra cm per cm of gap), widest penumbra (cm), sharpest edge (texels), 1
// [1] x 1 = the values below are current, y the maps' size, z border gradation (0 = none), w darkness
// [2] XfShadowMapRange: where the near, middle, far cascades end (cm), [3] XfShadowMapRangeGrad (the far fade)
// [4] the shadow colour (XfShadowColorCaster), [5] the shadow's light direction (the way it travels)
// [6 + 4c .. 9 + 4c] cascade c's u, v, depth, w rows: dot(float4(world, 1), row)
float4 gPbrShadow[18] : register(c202);
sampler2D gPbrShadowNear : register(s13);
sampler2D gPbrShadowMiddle : register(s14);
sampler2D gPbrShadowFar : register(s15);

float3 shd_project(int c, float3 p) {
    const float4 P = float4(p, 1.0);
    const float w = dot(P, gPbrShadow[9 + 4 * c]);
    return float3(dot(P, gPbrShadow[6 + 4 * c]), dot(P, gPbrShadow[7 + 4 * c]), dot(P, gPbrShadow[8 + 4 * c])) / w;
}

// map units per cm at p: uv across the light, depth toward it (by differences)
void shd_scales(int c, float3 p, float3 L, out float uv_cm, out float z_cm) {
    const float s = 10.0;
    const float3 a = shd_project(c, p);
    const float3 t1 = normalize(cross(L, abs(L.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0)));
    const float3 t2 = cross(L, t1);
    const float3 b = shd_project(c, p + t1 * s);
    const float3 d = shd_project(c, p + t2 * s);
    const float3 e = shd_project(c, p - L * s);
    uv_cm = 0.5 * (length(b.xy - a.xy) + length(d.xy - a.xy)) / s;
    z_cm = max(abs(a.z - e.z) / s, 1e-12);
}

// tap k of n on a Vogel disc, turned by the pixel's angle
float2 shd_disc(float k, float n, float turn) {
    float2 sc;
    sincos(k * 2.3999632 + turn, sc.x, sc.y);
    return sqrt((k + 0.5) / n) * sc.yx;
}

// bilinear depth compare: shadowed where the pixel is at or behind the stored depth (the bias is in the cast pass)
float shd_pcf(sampler2D sm, float2 uv, float z, float size) {
    const float2 t = uv * size - 0.5;
    const float2 f = frac(t);
    const float2 c = (t - f + 0.5) / size;
    const float e = 1.0 / size;
    float4 d;
    d.x = tex2Dlod(sm, float4(c, 0, 0)).r;
    d.y = tex2Dlod(sm, float4(c + float2(e, 0), 0, 0)).r;
    d.z = tex2Dlod(sm, float4(c + float2(0, e), 0, 0)).r;
    d.w = tex2Dlod(sm, float4(c + float2(e, e), 0, 0)).r;
    const float4 s = step(d, z);
    return lerp(lerp(s.x, s.y, f.x), lerp(s.z, s.w, f.x), f.y);
}

// cascade c's shadow at p (0 lit .. 1 shadowed): blocker search, penumbra from the gap, a disc of bilinear compares
float shd_cascade(int c, sampler2D sm, float3 p, float3 L, float turn, float min_texels) {
    const float3 q = shd_project(c, p);
    const float size = gPbrShadow[1].y;
    const float texel = 1.0 / size;
    float uv_cm, z_cm;
    shd_scales(c, p, L, uv_cm, z_cm);
    const float narrow = min_texels * texel;
    const float wide = clamp(gPbrShadow[0].y * uv_cm, narrow, 48.0 * texel);
    float sum = 0, count = 0;
    [loop] for (int k = 0; k < 16; ++k) {
        const float d = tex2Dlod(sm, float4(q.xy + shd_disc(k, 16, turn) * wide, 0, 0)).r;
        const float hit = d < q.z ? 1.0 : 0.0;
        sum += d * hit;
        count += hit;
    }
    if (count == 0) return 0;
    const float gap_cm = max(q.z - sum / count, 0) / z_cm;
    const float radius = clamp(gap_cm * gPbrShadow[0].x * uv_cm, narrow, wide);
    float s = 0;
    [loop] for (int j = 0; j < PBR_SHADOW_TAPS; ++j)
        s += shd_pcf(sm, q.xy + shd_disc(j, PBR_SHADOW_TAPS, turn) * radius, q.z, size);
    return s / PBR_SHADOW_TAPS;
}
#endif
)hlsl"
R"hlsl(
#if POM_ON
// ---- parallax occlusion mapping (see Parallax at the top) ----
// The eye ray I (toward the surface) is walked down from the modelled surface (depth 0) until it is under the height
// field (depth = 1 - height), then the crossing is placed between the last two steps by their distances to the field.
// T, B, Ng: the vertex tangent frame. Returns the UV shift for every map. The height is read with the surface's own UV
// gradients, so its mips still work inside the loop.
float2 pom_shift(float2 uv, float3 I, float3 T, float3 B, float3 Ng) {
    const float facing = saturate(-dot(I, Ng));
    // UV travelled by the time the ray is at full depth; the slope is limited so edge-on views don't smear without end
    const float2 across = float2(dot(I, T), dot(I, B)) / max(facing, 0.2) * gXfParallaxFactor.xy;
    const float2 dx = ddx(uv), dy = ddy(uv);
    const float inc = 1.0 / lerp(PBR_POM_STEPS, PBR_POM_STEPS * 0.25, facing);
    float depth = 0.0, above = 0.0;
    float field = 1.0 - tex2Dgrad(XfSamplerAdditionalMap, uv, dx, dy).a;
    [loop] for (int k = 0; k < PBR_POM_STEPS; ++k) {
        if (depth >= field) break;
        above = field - depth;
        depth += inc;
        field = 1.0 - tex2Dgrad(XfSamplerAdditionalMap, uv + across * depth, dx, dy).a;
    }
    const float below = max(depth - field, 0.0);
    return across * (depth - inc * saturate(below / max(below + above, 1e-5)));
}
#endif

)hlsl"
R"hlsl(// ---- screen-space reflections (PostFX binds what they read: post_fx::ssr::on_bind) ----
#ifndef PBR_SSR
#define PBR_SSR 1
#endif
#if PBR_SSR
float4 gSsrVP[4]     : register(c190);  // this frame's view-projection (rows: clip = dot(float4(world, 1), row))
float4 gSsrPrevVP[4] : register(c194);  // the one last frame's picture (s12) was drawn with
float4 gSsr          : register(c198);  // x 1 = on (main scene, picture ready), y strength, z thickness (cm), w reach (cm)
float4 gSsrProj      : register(c199);  // P22, P32, P23 of the projection (the depth's decode), the picture's last mip
sampler2D gSsrDepth  : register(s11);   // the depth pyramid (gSsrPyr.w 1: linear distance, mips) or the frame's depth texture
                                        // (clip z packed in A, R, G), point
float4 gSsrPyr       : register(c189);  // the pyramid: width, height (level 0), last level, 1 = s11 is it (Hi-Z trace)
sampler2D gSsrScene  : register(s12);   // last frame's picture before the tone map, effects included (linear, mips)

// distance ahead at uv (huge where nothing was drawn)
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

// What lies along R from wpos, as far as the frame's depth shows it: rgb its light (linear, from last frame's picture at
// that world point, blurrier with roughness), a how sure (0 = not found: the probe / SH reflection stays). The ray is
// marched on screen in 20 steps that grow along it (perspective-correct depth), a step that ends up behind the depth by
// less than the thickness is a hit, refined by halving 4 times.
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
float4 ssr_trace(float3 wpos, float3 R, float rough, float noise, float ofs) {
    if (gSsr.x < 0.5 || rough > 0.75) return 0;
    const float4 c0 = ssr_clip(wpos, gSsrVP[0], gSsrVP[1], gSsrVP[2], gSsrVP[3]);
    if (c0.w < 1.0) return 0;
    float reach = gSsr.w;
    float4 c1 = ssr_clip(wpos + R * reach, gSsrVP[0], gSsrVP[1], gSsrVP[2], gSsrVP[3]);
    if (c1.w < 1.0) {                                   // toward the camera: stop the ray at its near side
        const float k = (c0.w - 1.0) / (c0.w - c1.w);
        reach *= k;
        c1 = lerp(c0, c1, k);
    }
    const float2 uv0 = ssr_uv(c0), uv1 = ssr_uv(c1);
    const float iw0 = 1.0 / c0.w, iw1 = 1.0 / c1.w;
    const float bias = 1.0 + c0.w * 0.003;              // off the surface itself: depth precision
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
    // the world point there (screen fraction b -> ray fraction), seen with the camera of last frame's picture
    const float s = b * iw1 / lerp(iw0, iw1, b);
    const float4 pc = ssr_clip(wpos + R * (reach * s), gSsrPrevVP[0], gSsrPrevVP[1], gSsrPrevVP[2], gSsrPrevVP[3]);
    if (pc.w <= 1.0) return 0;
    const float2 puv = ssr_uv(pc);
    if (any(puv != saturate(puv))) return 0;
    const float2 edge = saturate(min(puv, 1.0 - puv) * 12.0);      // fade in from the picture's borders
    float sure = edge.x * edge.y * saturate((1.0 - s) * 5.0) * saturate((0.75 - rough) / 0.3);
    const float3 c = tex2Dlod(gSsrScene, float4(puv, 0, min(rough * 8.0, gSsrProj.w))).rgb;
    return float4(to_lin(max((c - ofs) * 2.0, 0.0)), sure);
}
#endif
)hlsl"
R"hlsl(
float4 main(PSIn i) : COLOR0 {
    // ---- the material ----
#if POM_ON
    const float2 shift = pom_shift(i.uv2, normalize(i.wpos - gXfEyePos), normalize(i.tan), normalize(i.bin), normalize(i.nrm));
    // the maps at the crossing, with the surface's own UV gradients (the shift jumps at the relief's edges)
    const float2 uv0 = i.uv0.xy + shift, uv2 = i.uv2 + shift;
    const float2 dx0 = ddx(i.uv0.xy), dy0 = ddy(i.uv0.xy), dx2 = ddx(i.uv2), dy2 = ddy(i.uv2);
    const float4 base = tex2Dgrad(XfSamplerAlbedoMap, uv0, dx0, dy0);
#else
    const float2 uv2 = i.uv2;
    const float4 base = tex2D(XfSamplerAlbedoMap, i.uv0.xy);
#endif
#ifdef HAS_gXfBaseMapScale
    const float4 bms = gXfBaseMapScale;
#else
    const float4 bms = float4(1, 1, 1, 0);
#endif
    const float3 albedo = to_lin(base.rgb * max(base.a, bms.w) * bms.xyz);
    const float alpha = max(base.a, 1.0 - bms.w) * i.uv0.z;
    const float tw = i.uv0.w;

#ifdef HAS_XfSamplerMaskMap
#if POM_ON
    const float4 orm = tex2Dgrad(XfSamplerMaskMap, uv2, dx2, dy2);
#else
    const float4 orm = tex2D(XfSamplerMaskMap, i.uv2);
#endif
#else
    const float4 orm = float4(1.0, 0.5, 0.0, 1.0);
#endif
    const float sheen_amt = 1.0 - orm.a;    // the mask's alpha: 1 - sheen
#ifdef HAS_gXfFresnelFactor
    const float4 knobs = gXfFresnelFactor;
#else
    const float4 knobs = float4(1.0, 1.0, 0.04, 1.0);
#endif
    const float rough = clamp(orm.g * knobs.x, 0.03, 1.0);
    const float metal = saturate(orm.b * knobs.y);
    // ambient occlusion: the ORM map's R and the per-vertex occlusion (tangent.w)
    const float ao = orm.r * lerp(1.0, saturate(i.uv0.w), K_VERTEX_AO);

    // the normal, decoded as the stock shader does (DXT5nm: x = (2a - 1)(2r - 1.035), y = 2g - 1.02)
#if TBN
#if POM_ON
    const float4 nm = tex2Dgrad(XfSamplerNormalMap, uv2, dx2, dy2);
#else
    const float4 nm = tex2D(XfSamplerNormalMap, i.uv2);
#endif
    const float3 t = float3(nm.r, nm.g, nm.a) * 2.0 - float3(1.0352941, 1.0196078, 1.0);
    const float nx = t.z * t.x, ny = t.y;
    const float nz = sqrt(saturate(1.0 - nx * nx - ny * ny));
    const float3 N = normalize(nx * i.tan + ny * i.bin + nz * i.nrm);
#else
    const float3 N = normalize(i.nrm);
#endif

#ifdef HAS_gXfEyePos
    const float3 eye_to = i.wpos - gXfEyePos;
#else
    const float3 eye_to = float3(0, 0, 1);
#endif
    const float dist = length(eye_to);
    const float3 I = eye_to / dist;

    // Geometric specular anti-aliasing (Tokuyoshi & Kaplanyan 2019): widen the lobe where the normal changes quickly across
    // a pixel, so thin edges and normal-map detail don't sparkle as the model moves
    const float3 dndx = ddx(N), dndy = ddy(N);
    const float variance = 0.25 * (dot(dndx, dndx) + dot(dndy, dndy));
    const float a2 = saturate(rough * rough * rough * rough + min(2.0 * variance, 0.18));
    const float rough_aa = sqrt(sqrt(a2));          // perceptual, for the cube's blur

    Surf s;
    s.N = N;
    s.Ng = normalize(i.nrm);
    s.Nb = N;
    s.wrap = 0;
    s.tint = 1;
#if LIGHTING == 4
#ifdef HAS_XfSamplerAdditionalMap
    const float4 sss_map = tex2D(XfSamplerAdditionalMap, i.uv2);
#else
    const float4 sss_map = 1.0;
#endif
#ifdef HAS_gXfLightMapScale
    const float3 scatter = saturate(gXfLightMapScale);
#else
    const float3 scatter = float3(0.5, 0.2, 0.12);
#endif
    const float scatter_max = max(max(scatter.r, scatter.g), max(scatter.b, 1e-3));
    s.wrap = scatter_max * K_SSS_WIDTH * sss_map.g;
    s.tint = lerp(1.0, scatter / scatter_max, K_SSS_SATURATION);
    s.Nb = normalize(lerp(N, s.Ng, 0.5 * sss_map.g));
#endif
    s.V = -I;
    s.nv = abs(dot(N, s.V)) + 1e-4;                 // normal-mapped pixels that face away: not the grazing extreme
    s.a = sqrt(a2);
    s.a2 = a2;
    s.f0 = lerp(knobs.zzz, albedo, metal);
    // multiple scattering: what a single bounce of this roughness loses, given back in F0's colour
#if PBR_ENERGY
    const float2 dfg = dfg_ab(rough_aa, s.nv);
    s.ms = 1.0 + s.f0 * (1.0 / max(dfg.x + dfg.y, 0.05) - 1.0);
#else
    s.ms = 1.0;
#endif
    // the sheen over everything else
    s.sheen = 0;
    s.sa = 0.25;
    s.base = 1.0;
    float sheen_e = 0;
    const float sheen_r = clamp(K_SHEEN_ROUGHNESS, 0.3, 1.0);
#if PBR_SHEEN
    if (sheen_amt > 0.002) {
        const float3 hue = albedo / max(max(albedo.r, albedo.g), max(albedo.b, 1e-4));
        s.sheen = sheen_amt * max(K_SHEEN_STRENGTH, 0.0) * lerp(1.0, hue, saturate(K_SHEEN_TINT));
        s.sa = sheen_r * sheen_r;
        sheen_e = sheen_albedo(sheen_r, s.nv);
        s.base = saturate(1.0 - max(max(s.sheen.r, s.sheen.g), s.sheen.b) * sheen_e);
    }
#endif
    // hair: the strands' direction, root to tip, from the code in the metal scale (the material, above)
    s.hair = 0;
    s.T = 0;
    s.hshift = 0;
    s.col = albedo;
#if HAIR_ON
    const float hair_code = floor(0.5 - knobs.y);
    if (hair_code >= 1.0) {
        const float3 axis = (hair_code < 2.5 ? i.bin : i.tan) * (fmod(hair_code, 2.0) > 0.5 ? 1.0 : -1.0);
        const float3 Tp = axis - N * dot(N, axis);
        s.T = Tp * rsqrt(max(dot(Tp, Tp), 1e-8));
        s.hair = 1;
        s.hshift = (1.0 - orm.b) * HAIR_VARIATION;
        s.ms = 1.0;
    }
#endif

    // ---- direct light ----
    float3 diff = 0, spec = 0, back = 0;
    // The lights come on in order (the stock shader tests them nested): count them, then one loop each, so the lighting code
    // is in the shader twice, not eight times (with the hair it came to 3100 instruction slots, near some drivers' 4096)
#ifdef HAS_gXfLightParam
    // (the enables are bool registers, only usable as branch conditions)
    int spots = 0;
    if (gXfLightEnable0) { spots = 1; if (gXfLightEnable1) { spots = 2; if (gXfLightEnable2) { spots = 3; if (gXfLightEnable3) spots = 4; } } }
    [loop] for (int k = 0; k < 4; ++k) {
        if (k >= spots) break;
        spot(diff, spec, back, s, i.wpos, k);
    }
#endif
#ifdef HAS_gXfLightSimple
    int points = 0;
    if (gXfSimpleLightEnable0) {
        points = 1;
        if (gXfSimpleLightEnable1) { points = 2; if (gXfSimpleLightEnable2) { points = 3; if (gXfSimpleLightEnable3) points = 4; } }
    }
    [loop] for (int j = 0; j < 4; ++j) {
        if (j >= points) break;
        simple(diff, spec, back, s, i.wpos, j);
    }
#endif
    diff *= tw;
    spec *= tw;

    // ---- ambient ----
#ifdef HAS_gXfDetailFactor
    const float ao_bias = gXfDetailFactor.w;
#else
    const float ao_bias = 0.5;
#endif
#ifdef HAS_gXfLightMapScale
    const float3 lms = gXfLightMapScale;
#else
    const float3 lms = 1.0;
#endif
    float3 amb = 0;
    float spec_occ = 1.0;
#ifdef HAS_gXfSHc
    amb += to_lin(sh(N));
#endif
#if LIGHTMAP == 5
    amb += to_lin(i.vcol * lms) * (1.0 + ao_bias * (tw - 1.0));
    // the stock shaders' reading: the vertex colour as occlusion. A material with its own cube (a negative strength, see the
    // reflections) has the stage's baked light there instead, which says nothing about what the surface can see
    spec_occ = knobs.w < 0.0 ? 1.0 : i.vcol.r;
#elif LIGHTMAP == 1 || LIGHTMAP == 2
    const float4 lm = tex2D(XfSamplerLightMap, i.uv3);
    amb += to_lin(lm.rgb * lm.a * lms) * (1.0 + ao_bias * (tw - 1.0));
#if LIGHTMAP == 2
    spec_occ = tex2D(XfSamplerShadowMap, i.uv3).r;
#endif
#endif
    spec *= spec_occ;

    // ---- the stage shadow (see the functions above main) ----
    float shadow_dark = 0;      // how far the stage shadow darkens this pixel, before its darkness (0 .. 1)
#if PBR_SHADOW
    if (gPbrShadow[1].x > 0.5 && dist < gPbrShadow[2].z) {
        const float3 Ls = gPbrShadow[5].xyz;
        const float turn = 6.2831853 * frac(52.9829189 * frac(dot(i.vpos, float2(0.06711056, 0.00583715))));
        float min_texels = gPbrShadow[0].z;
#if LIGHTING == 4
        min_texels *= 1.0 + 3.0 * s.wrap;       // skin: the light scattering under it softens the shadow's edge
#endif
        // the cascade by distance from the eye (the stock pass uses view depth: a little coarser at the screen's edges)
        float sh, fade = 1.0;
        if (dist < gPbrShadow[2].x) {
            sh = shd_cascade(0, gPbrShadowNear, i.wpos, Ls, turn, min_texels);
        } else if (dist < gPbrShadow[2].y) {
            sh = shd_cascade(1, gPbrShadowMiddle, i.wpos, Ls, turn, min_texels);
        } else {
            sh = shd_cascade(2, gPbrShadowFar, i.wpos, Ls, turn, min_texels);
            fade = 1.0 - saturate(dist * gPbrShadow[3].x + gPbrShadow[3].y);
        }
        // the stock CASTER receiver: faces turning from the shadow's light darken gradually (none of the light's own)
        const float ndl = dot(s.Ng, -Ls);
        if (gPbrShadow[1].z > 0) sh = max(sh, 1.0 - saturate(ndl * gPbrShadow[1].z));
        else if (ndl < 0) sh = 0;
        shadow_dark = sh * fade;
    }
    spec *= 1.0 - shadow_dark;                  // no highlights where the shadow darkens
#endif

    float3 emit = 0;
#if LIGHTING == 3 || LIGHTING == 4
    const float add_r = tex2D(XfSamplerAdditionalMap, i.uv2).r;
#endif
#if LIGHTING == 3
    emit = to_lin(add_r * lms);                 // EMITSH4SPOT: emission in light units, times the albedo
#elif LIGHTING == 4
#ifdef HAS_gXfSHc
    back += to_lin(sh(-s.Ng)) * 0.25;           // a little of the ambient from behind
#endif
    // THINSH4SPOT: the light coming through, by thinness (1 - AdditionalMap R) and the scatter colour, times the albedo
    emit = back * (1.0 - add_r) * sss_map.g * K_TRANSMISSION * to_lin(lms);
#if PBR_SHADOW
    emit *= 1.0 - shadow_dark;                  // nor light through thin parts
#endif
#endif
)hlsl"
R"hlsl(
    // ---- reflections ----
#ifdef HAS_gXfEnvMapFactor
    const float lod_range = max(gXfEnvMapFactor, 0.0);
#else
    const float lod_range = 0.0;
#endif
    float3 R = I - 2.0 * dot(N, I) * N;
    float3 envf = env_brdf(s.f0, rough_aa, s.nv);  // the share of the surroundings' light reflected (the split sum)
    float3 hair_tt = 0;
#if HAIR_ON
    if (s.hair > 0.5) {
        R = s.V - 2.0 * dot(s.T, s.V) * s.T;        // hair: the view's longitudinal mirror, where R and TRT's light is from
        envf = hair_env(s, hair_tt);
    }
#endif
    const float so = spec_occlusion(s.nv, ao, rough_aa) * spec_occ;
#if PBR_SSR
#ifdef HAS_gXfLDR2Offset
    const float ssr_ofs = gXfLDR2Offset;
#else
    const float ssr_ofs = 0.0;
#endif
#if PBR_SHADOW
    const float ssr_noise = frac(52.9829189 * frac(dot(i.vpos, float2(0.06711056, 0.00583715))));
#else
    const float ssr_noise = 0.5;
#endif
    // (not traced where the reflection is too faint to see: under 1 % of the light it reflects. A whole stage with a cube of its
    // own: under 8 %, the cube does for the rest. Tracing every wall was over half of the NG4 rooftops' frame)
#if LIGHTMAP == 5
    const float ssr_least = knobs.w < 0.0 ? 0.08 : 0.01;
#else
    const float ssr_least = 0.01;
#endif
    // (a real branch: `?:` works out both sides, and until 2026-12-30 every PBR pixel traced)
    float4 ssr = 0;
    const float ssr_share = max(envf.r, max(envf.g, envf.b)) * abs(knobs.w) * so * saturate((0.75 - rough_aa) / 0.3);  // (ssr_trace's own fade)
    [branch] if (ssr_share > ssr_least) {
        ssr = ssr_trace(i.wpos, R, rough_aa, ssr_noise, ssr_ofs);
    }
#if HAIR_ON
    if (s.hair > 0.5) ssr = 0;
#endif
#endif
    float3 refl = 0;
    float3 sheen_rad = 0;       // the surroundings' light for the sheen: from R, at the sheen's roughness
#ifdef HAS_XfSamplerEnvironmentMap
    // A negative reflection strength (gXfFresnelFactor.w, the record's EnvMapPower) asks for the material's own cube as it
    // is, whatever PBR_REFLECT says: the PBR test spheres (PbrSpheres.cpp) put a stage cube there, since roughness only
    // shows in a reflection with detail (the scene's SH, the default, is equally smooth at every roughness).
    if (knobs.w < 0.0) {
        refl = cube_radiance(R, rough_aa, lod_range) * envf * (-knobs.w * so);
#if PBR_SHEEN
        if (sheen_e > 0.0) sheen_rad = cube_radiance(R, sheen_r, lod_range);
#endif
    } else
#endif
    {
    // What reflects. The cube is rarely of the place: every material without one gets DefaultCube_CM, a 64 x 64 daylight
    // sky (decoded mean ~0.6, hot spots up to 8), which made 2B look chrome on any stage.
    //   0: the scene's ambient light (the SH the game gives every SH4SPOT material), read in the reflection direction: the
    //      stage's own colours and level, smooth, no sky. Without SH (4SPOT) the cube relit as in 1.
    //   1: the cube divided by its own mean and scaled to the ambient light at this point: its shape, the scene's level.
    //   2: the cube as it is (a material with a cube made for its place).
#if PBR_REFLECT == 0 && defined(HAS_gXfSHc)
    sheen_rad = to_lin(sh(R));
    refl = sheen_rad * envf * (knobs.w * so);
#elif defined(HAS_XfSamplerEnvironmentMap)
    refl = cube_radiance(R, rough_aa, lod_range) * envf * (knobs.w * so);
#if PBR_SHEEN
    if (sheen_e > 0.0) sheen_rad = cube_radiance(R, sheen_r, lod_range);
#endif
#if PBR_REFLECT != 2
    // Relit: the cube over its own mean (its smallest mip, one lookup per face so no seam) times the ambient light this
    // point gets (SH / vertex colour / lightmap; in the stock shaders' units a white surface under uniform radiance L
    // shows L).
    float3 cube_mean = 0;
    const float3 dirs[6] = { float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1) };
    for (int k = 0; k < 6; ++k) {
        const float4 m = texCUBElod(XfSamplerEnvironmentMap, float4(dirs[k], 16.0));
        cube_mean += to_lin(m.rgb) / max(m.a, 1.0 / 255.0);
    }
    const float3 luma = float3(0.2126, 0.7152, 0.0722);
    const float relit = dot(amb, luma) / max(dot(cube_mean / 6.0, luma), 1e-3);
    refl *= relit;
    sheen_rad *= relit;
#endif
#endif
    }

#if PBR_SSR
    // what the ray found on screen replaces the probe / SH reflection where it's sure
    refl = lerp(refl, ssr.rgb * envf * (abs(knobs.w) * so), ssr.a * saturate(gSsr.y));
#endif
    // the specular's multiple scattering, and the sheen over the layers below
    refl *= s.ms * s.base;
#if HAIR_ON
    // hair: the surroundings' light through the strands from behind, on the silhouettes (TT)
    if (s.hair > 0.5) {
#ifdef HAS_gXfSHc
        const float3 behind = to_lin(sh(-s.V));
#else
        const float3 behind = amb;
#endif
        refl += behind * hair_tt * (hair_rim(s) * max(K_HAIR_BACKLIGHT, 0.0) * abs(knobs.w) * so * s.base);
    }
#endif
#if PBR_SHEEN
    refl += sheen_rad * s.sheen * (sheen_e * so);
#endif
    refl *= K_REFLECT_STRENGTH;
    const float3 kd = (1.0 - metal) * albedo;
    float3 col = kd * (diff + amb * ao * s.base) + albedo * emit + spec + refl;

#if PBR_DEBUG == 1
    col = albedo;
#elif PBR_DEBUG == 2
    col = to_lin(N * 0.5 + 0.5);
#elif PBR_DEBUG == 3
    col = to_lin(ramp(rough));
#elif PBR_DEBUG == 4
    col = to_lin(ramp(metal));
#elif PBR_DEBUG == 5
    col = to_lin(ramp(ao));
#elif PBR_DEBUG == 6
    col = diff + amb;
#elif PBR_DEBUG == 7
    col = spec + refl;
#elif PBR_DEBUG == 8
    col = to_lin(ramp(sheen_amt));
#elif PBR_DEBUG == 9
    // hair: stripes along the strands (4 cm apart), each 8 cm along them going blue -> red toward the tips; not hair: dark
    // blue
    if (s.hair > 0.5) {
        const float along = frac(dot(i.wpos, s.T) / 8.0);
        const float across = 0.5 + 0.5 * sin(dot(i.wpos, cross(N, s.T)) * 1.5);
        col = to_lin(ramp(along) * (0.4 + 0.6 * across));
    } else {
        col = to_lin(ramp(0.0));
    }
#endif

    // ---- out: gamma, fog, the "LDR x 2" encoding ----
    col = to_out(col);
#if PBR_SHADOW && PBR_DEBUG == 0
    // the stock receiver's blend, here: toward the shadow colour by shadow x darkness (fogged below with the pixel, as the
    // stock pass fogs its colour by the same factor)
    col = lerp(col, gPbrShadow[4].rgb, shadow_dark * gPbrShadow[1].w);
#endif
#if defined(HAS_gXfFogFactor) && defined(HAS_gXfFogPlane) && defined(HAS_gXfFogColor) && defined(HAS_gXfFogEnable)
    const float f1 = (dist - gXfFogFactor.x) * gXfFogFactor.z;
    const float f2 = dot(gXfFogPlane, float4(i.wpos, 1.0)) * gXfFogFactor.w;
    float fog = max(min(max(f1, f2), gXfFogColor.w), 0.0);
#ifdef HAS_gXfBlendFactor
    fog *= gXfBlendFactor;
#endif
    fog = gXfFogEnable > 0.0 ? fog : 0.0;
    col = lerp(col, gXfFogColor.rgb, fog);
#endif
#ifdef HAS_gXfLDR2Offset
    const float ofs = gXfLDR2Offset;
#else
    const float ofs = 0.0;
#endif
    return float4(col * 0.5 + ofs, alpha);
}

)hlsl"
