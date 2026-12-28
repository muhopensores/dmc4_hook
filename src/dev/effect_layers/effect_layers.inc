R"hlsl(// effect_layers.hlsl: dmc4_hook EffectLayers, the layered particle shader (format and maths: Vibed\RE\efl_layered_shader.md
// "Format v1"). It replaces XfPrim's pixel shader for the particles a .efl's XLYR block lists. One compile per stock
// permutation it stands in for: the replaced shader's registers come from its constant table (REG_<name>), so the
// game's own record binds the textures and constants (base map s1, normal map / mask as the variant has them,
// gXfLDR2Offset, gXfBaseMapScale). The layer settings are the slot's constants, set when the shader is bound.
// LAYERS_FOG: the variant fogs (lerp toward COLOR0 by its w).
// LAYERS_VOLUME: the variant's soft fade against the scene depth (VolumeBlendRate), as XfPrim does it: 1 VOLUME (alpha x
// min(|scene - particle depth| x range, 1)), 2 DEPTH_VOLUME (the texture alpha is a thickness: how much of it lies in front
// of the scene). The depth comes in LAYERS_DEPTH_INPUT.z, the range in TEXCOORD1.w, the scene depth from the depth texture.

#ifndef LAYERS_FOG
#define LAYERS_FOG 0
#endif
#ifndef LAYERS_VOLUME
#define LAYERS_VOLUME 0
#endif
#if LAYERS_VOLUME && !(defined(HAS_XfPrimDepthPointSampler) && defined(HAS_gXfProj) && defined(HAS_gXfScreen))
#error soft fade variant without its depth sampler / projection / screen constants
#endif

float4 gLayer1   : register(c176);     // offset u, v (frac of frames x scroll), tile u, v
float4 gLayerM   : register(c177);     // mask
float4 gLayer2   : register(c178);     // layer 2
float4 gLayerN   : register(c179);     // noise
float4 gLayerMix : register(c180);     // noise strength, layer 2 strength, mask contrast, mask bias
float4 gDissolve : register(c181);     // edge width, 1 / softness, edge intensity, alpha_full
float4 gEdge     : register(c182);     // edge colour (vertex colour space)
float4 gGrid     : register(c183);     // origin u, v, 1 / cell u, 1 / cell v
float4 gOn       : register(c184);     // mask on, layer 2 on, layer 2 mode, dissolve on
float4 gNoiseTo  : register(c185);     // noise on mask, on layer 1, on layer 2, card uv on
float4 gMaskSel  : register(c186);     // mask channel weights r g b a
float4 gMaskMax  : register(c187);     // brightest of rgb, noise on, noise from its own texture (s9)

#ifdef HAS_gXfLDR2Offset
float gXfLDR2Offset : register(REG_gXfLDR2Offset);
#else
static const float gXfLDR2Offset = 0.0;
#endif
#ifdef HAS_gXfBaseMapScale
float4 gXfBaseMapScale : register(REG_gXfBaseMapScale);
#endif

#if defined(HAS_XfPrimBasePointSampler)
sampler2D sBase : register(REG_XfPrimBasePointSampler);
#define LAYERS_BASE 1
#elif defined(HAS_XfPrimBaseLinearSampler)
sampler2D sBase : register(REG_XfPrimBaseLinearSampler);
#define LAYERS_BASE 1
#else
#define LAYERS_BASE 0
#endif
#ifdef HAS_XfPrimMaskLinearSampler
sampler2D sMask : register(REG_XfPrimMaskLinearSampler);
#define LAYERS_MASK 1
#else
#define LAYERS_MASK 0
#endif
#ifdef HAS_XfPrimNormalLinearSampler
sampler2D sSecond : register(REG_XfPrimNormalLinearSampler);   // layer 2, or the noise without layer 2
#define LAYERS_SECOND 1
#else
#define LAYERS_SECOND 0
#endif

#if LAYERS_VOLUME
sampler2D sDepth : register(REG_XfPrimDepthPointSampler);
float4 gXfProjRow2 : register(REG_gXfProj_2);
float4 gXfScreen : register(REG_gXfScreen);
// the scene's linear depth at this pixel (the depth texture packed as XfPrim reads it)
float scene_depth(float2 vpos) {
    const float4 packed = tex2Dlod(sDepth, float4(vpos * gXfScreen.zw, 0, 0));
    const float d = dot(packed.xyw, float3(0.00389099144, 1.51991853e-005, 0.99609381));
    return gXfProjRow2.w / (d + gXfProjRow2.z);
}
#endif

sampler2D sNoise : register(s9);       // the record's own noise texture (noise_path): wrap, linear

// A wrapped read on a clamping sampler: frac'd coordinates, derivatives from the unwrapped card uv x tile (taken
// outside the branches, where gradients exist; no mip seam at the wrap)
static float2 gCardDx, gCardDy;
float4 wrapped(sampler2D s, float2 uv, float2 tile) {
    return tex2Dgrad(s, frac(uv), gCardDx * tile, gCardDy * tile);
}

float4 main(float4 vertex_colour : TEXCOORD0
#if LAYERS_VOLUME
            , float4 vertex_uv : TEXCOORD1, float4 depth_in : LAYERS_DEPTH_INPUT, float2 vpos : VPOS
#else
            , float3 vertex_uv : TEXCOORD1
#endif
#if LAYERS_FOG
            , float4 fog : COLOR0
#endif
            ) : COLOR0 {
    const float2 uv = vertex_uv.xy;
    const float2 card = gNoiseTo.w > 0.5 ? frac((uv - gGrid.xy) * gGrid.zw) : uv;
    const float2 unwrapped = gNoiseTo.w > 0.5 ? (uv - gGrid.xy) * gGrid.zw : uv;
    gCardDx = ddx(unwrapped);
    gCardDy = ddy(unwrapped);

    // noise: its own texture (noise_path), else the second texture when layer 2 is off
    float2 warp = 0;
    [branch] if (gMaskMax.y > 0.5) {
        const float2 noise_uv = card * gLayerN.zw + gLayerN.xy;
        if (gMaskMax.z > 0.5) {
            warp = (wrapped(sNoise, noise_uv, gLayerN.zw).rg - 0.5) * gLayerMix.x;
        }
#if LAYERS_SECOND
        else {
            warp = (wrapped(sSecond, noise_uv, gLayerN.zw).rg - 0.5) * gLayerMix.x;
        }
#endif
    }

    // layer 1: the vertex uv as the game reads it under a flipbook (CARD_UV), else scrolled and tiled
    float4 base = float4(1, 1, 1, 1);
#if LAYERS_BASE
    if (gNoiseTo.w > 0.5) {
        base = tex2D(sBase, uv + warp * gNoiseTo.y);
    } else {
        base = wrapped(sBase, card * gLayer1.zw + gLayer1.xy + warp * gNoiseTo.y, gLayer1.zw);
    }
#endif
#ifdef HAS_gXfBaseMapScale
    {
        const float4 raw = base;
        base.rgb = raw.rgb * max(raw.a, gXfBaseMapScale.w) * gXfBaseMapScale.rgb;
        base.a = max(raw.a, 1.0 - gXfBaseMapScale.w);
    }
#endif
    float3 colour = base.rgb * vertex_colour.rgb;
    float texture_alpha = base.a;

    // layer 2
#if LAYERS_SECOND
    [branch] if (gOn.y > 0.5) {
        const float4 second = wrapped(sSecond, card * gLayer2.zw + gLayer2.xy + warp * gNoiseTo.z, gLayer2.zw);
        const float strength = gLayerMix.y;
        if (gOn.z < 0.5) {                          // multiply
            colour *= lerp(1.0, second.rgb, strength);
            texture_alpha *= lerp(1.0, second.a, strength);
        } else if (gOn.z < 1.5) {                   // add
            colour += second.rgb * second.a * strength;
        } else {                                    // lerp
            colour = lerp(colour, second.rgb, second.a * strength);
        }
    }
#endif

    // mask
    float mask = 1.0;
#if LAYERS_MASK
    [branch] if (gOn.x > 0.5) {
        const float4 m = wrapped(sMask, card * gLayerM.zw + gLayerM.xy + warp * gNoiseTo.x, gLayerM.zw);
        const float channel = gMaskMax.x > 0.5 ? max(m.r, max(m.g, m.b)) : dot(m, gMaskSel);
        mask = saturate(channel * gLayerMix.z + gLayerMix.w);
    }
#endif
    float a0 = texture_alpha * mask;
#if LAYERS_VOLUME == 2
    {   // DEPTH_VOLUME: a0 is a thickness of a0 / range around the particle; keep the share in front of the scene
        const float half_depth = 0.5 / vertex_uv.w;
        const float near = depth_in.z - a0 * half_depth;
        const float far = depth_in.z + a0 * half_depth;
        const float behind = clamp(scene_depth(vpos) - half_depth, near, far);
        a0 = saturate((behind - near) * vertex_uv.w);
    }
#endif

    // dissolve: the vertex alpha erodes the texture alpha; a burning edge where it is being eaten
    float alpha;
    [branch] if (gOn.w > 0.5) {
        const float alpha_full = max(gDissolve.w, 1e-4);
        const float t = saturate(vertex_colour.a / alpha_full);
        const float k = gDissolve.y;
        alpha = alpha_full * a0 * saturate(k * (a0 - (1.0 - t)));
        if (gDissolve.x > 0.0) {
            const float width = min(gDissolve.x, 1.0 - t);
            const float edge = saturate(k * ((1.0 - t) - a0 + width));
            colour = lerp(colour, gEdge.rgb * gDissolve.z, edge);
        }
    } else {
        alpha = a0 * vertex_colour.a;
    }

#if LAYERS_VOLUME == 1
    alpha *= min(abs(scene_depth(vpos) - depth_in.z) * vertex_uv.w, 1.0);
#endif
#if LAYERS_FOG
    colour = lerp(colour, fog.rgb, fog.w);
#endif
    return float4(colour * 0.5 + gXfLDR2Offset, alpha);
}
)hlsl"
