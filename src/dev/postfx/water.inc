R"hlsl(// water.hlsl: dmc4_hook PostFX's reflections on water (Vibed\PostFX\README.md "Reflections on water"): the game's
// water surface pixel shaders, ported line by line from XfWater.bfx (ps 0, the plain surface; ps 1, the sea with
// refraction, scattering and caustics) and XfFlowingWater.bfx, each with the reflection's cube lookup replaced by the
// screen-space trace where it finds the scene. WATER_KIND picks the port (0 plain, 1 sea, 2 flowing); every parameter's
// register comes from the replaced shader's constant table (REG_<name>). Kind 3 (XfInteractiveWater) isn't about
// reflections: a fix for stretched units, on whatever the reflections switch says. With WATER_SSR 0 each computes exactly what the
// game's shader does (checked with an interpreter over 1,000 random inputs each: scratch validate_water.py).
#ifndef WATER_SSR
#define WATER_SSR 1
#endif

#if WATER_SSR
// PostFX binds these (post_fx::ssr::on_bind, as for the PBR / VanillaLite materials): the depth pyramid, last frame's
// picture, this frame's and the picture's view-projections. The trace is the same as material_lite.inc's (keep in step).
float4 gSsrVP[4]     : register(c190);
float4 gSsrPrevVP[4] : register(c194);
float4 gSsr          : register(c198);  // x 1 = on (main scene, picture ready), y strength, z thickness (cm), w reach (cm)
float4 gSsrProj      : register(c199);  // P22, P32, P23 of the projection, the picture's last mip
float4 gSsrPyr       : register(c189);  // the pyramid: width, height, last level, 1 = s11 is it
sampler2D gSsrDepth  : register(s11);
sampler2D gSsrScene  : register(s12);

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
float4 ssr_trace(float3 wpos, float3 R, float rough, float noise, float ofs) {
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
    const float3 c = tex2Dlod(gSsrScene, float4(puv, 0, min(rough * 8.0, gSsrProj.w))).rgb;
    return float4(max((c - ofs) * 2.0, 0.0), sure);
}
#endif

)hlsl" R"hlsl(#if WATER_KIND == 0
// water_ssr.hlsl: dmc4_hook's XfWater surface pixel shader (the simple one: normal map, cube, depth fade; XfWater.bfx ps 0)
// with screen-space reflections: the cube's reflection replaced where the trace finds the scene (PostFX's depth pyramid and
// last frame's picture, bound by post_fx::ssr::on_bind). Every parameter's register comes from the replaced shader's
// constant table (REG_<name>); with WATER_SSR 0 it computes what the stock shader does.

bool   XfWaterDepthEnable      : register(REG_XfWaterDepthEnable);
float3 gXfEyePos               : register(REG_gXfEyePos);
float4 gXfScreenOfs            : register(REG_gXfScreenOfs);
float4 gXfScreenScale          : register(REG_gXfScreenScale);
float  gXfLDR2Offset           : register(REG_gXfLDR2Offset);
float  gXfFogEnable            : register(REG_gXfFogEnable);
float4 gXfFogFactor            : register(REG_gXfFogFactor);
float4 gXfFogPlane             : register(REG_gXfFogPlane);
float4 gXfFogColor             : register(REG_gXfFogColor);
float4 gXfFresnelFactor        : register(REG_gXfFresnelFactor);
float  XfWaterHdrMultiplier    : register(REG_XfWaterHdrMultiplier);
float3 XfWaterDeepColor        : register(REG_XfWaterDeepColor);
float3 XfWaterShallowColor     : register(REG_XfWaterShallowColor);
float3 XfWaterReflectionColor  : register(REG_XfWaterReflectionColor);
float  XfWaterReflectionAmount : register(REG_XfWaterReflectionAmount);
float  XfWaterAmount           : register(REG_XfWaterAmount);
float3 XfWaterTransparency     : register(REG_XfWaterTransparency);
float  XfWaterCubeMapLod       : register(REG_XfWaterCubeMapLod);
sampler2D   XfWaterNormalMapSampler : register(REG_XfWaterNormalMapSampler);
samplerCUBE XfWaterCubeMapSampler   : register(REG_XfWaterCubeMapSampler);
sampler2D   XfWaterZBufferSampler   : register(REG_XfWaterZBufferSampler);


struct PS_IN {
    float3 t0  : TEXCOORD1;   // the tangent frame's rows: world normal = (dot(t0, n), dot(t1, n), dot(t2, n))
    float3 t1  : TEXCOORD2;
    float3 t2  : TEXCOORD3;
    float4 uv01 : TEXCOORD4;  // two normal map coordinates
    float2 uv2 : TEXCOORD5;   // the third
    float4 scr : TEXCOORD6;   // clip x, y, -, w (the stock shader reads xyw)
    float3 wpos : TEXCOORD7;  // world position
    float2 vpos : VPOS;
};

// DXT5nm-style decode as the stock shader does it (its biases are 0.517647 / 0.509804 / 0.5)
float3 water_normal(float2 uv) {
    const float4 t = tex2D(XfWaterNormalMapSampler, uv);
    const float x = 2.0 * (t.r - 0.517647088), y = 2.0 * (t.a - 0.5), z = 2.0 * (t.g - 0.509803951);
    const float nx = y * x;
    return float3(nx, z, sqrt(1.0 - nx * nx - z * z));
}

float4 main(PS_IN i) : COLOR0 {
    const float3 nt = water_normal(i.uv01.xy) + water_normal(i.uv01.zw) + water_normal(i.uv2);
    const float3 N = normalize(float3(dot(i.t0, nt), dot(i.t1, nt), dot(i.t2, nt)));
    const float3 toeye = gXfEyePos - i.wpos;
    const float dist = length(toeye);
    const float3 V = toeye / dist;
    const float vn = dot(V, N);
    const float3 R = 2.0 * vn * N - V;
    const float4 cube = texCUBElod(XfWaterCubeMapSampler, float4(R, XfWaterCubeMapLod));
    float3 refl = cube.rgb / cube.a * (1.0 + XfWaterHdrMultiplier);
#if WATER_SSR
    const float4 hit = ssr_trace(i.wpos, normalize(R), 0.0, frac(52.9829189 * frac(dot(i.vpos, float2(0.06711056, 0.00583715)))),
                                 gXfLDR2Offset);
    refl = lerp(refl, hit.rgb, hit.a * gSsr.y);
#endif
    const float x = 1.0 + vn, x2 = x * x;                // (1 + cos)^5, as the stock shader multiplies it out
    const float fres = 1.0 - saturate(x * x2 * x2 * gXfFresnelFactor.x + gXfFresnelFactor.y);
    const float3 body = lerp(XfWaterDeepColor, XfWaterShallowColor, 1.0 - max(vn, 0.0)) * XfWaterAmount;
    float3 col = lerp(body, refl * XfWaterReflectionColor * XfWaterReflectionAmount, fres);
    // fog: by distance and by the fog plane, the larger, capped at the fog colour's alpha
    float fog = max((dist - gXfFogFactor.x) * gXfFogFactor.z, dot(gXfFogPlane, float4(i.wpos, 1.0)) * gXfFogFactor.w);
    fog = max(min(gXfFogColor.w, fog), 0.0);
    fog = gXfFogEnable > 0.0 ? fog : 0.0;
    float alpha = 1.0;
    const float4 z = tex2D(XfWaterZBufferSampler, (i.scr.xy / i.scr.w + gXfScreenOfs.xy) * gXfScreenScale.xy);
    if (XfWaterDepthEnable) {
        const float d = dot(z.rga, float3(0.00389099144, 1.51991853e-005, 0.99609381));
        const float k = 1.0 / (XfWaterTransparency.x - XfWaterTransparency.y);
        const float below = k * XfWaterTransparency.y * XfWaterTransparency.x / (XfWaterTransparency.y * k + d) - i.scr.w;
        alpha = saturate(below / XfWaterTransparency.z);
    }
    return float4(lerp(col, gXfFogColor.rgb, fog) * 0.5 + gXfLDR2Offset, alpha);
}

)hlsl" R"hlsl(#elif WATER_KIND == 1
// water_ocean.hlsl: dmc4_hook's XfWater full surface pixel shader (the sea: refraction of the scene, depth scattering,
// caustics; XfWater.bfx ps 1, 215 slots) with screen-space reflections in place of the cube's where the trace finds the
// scene. Registers from the replaced shader's constant table (REG_<name>); WATER_SSR 0 = what the stock shader computes.

bool   XfWaterFilterEnable        : register(REG_XfWaterFilterEnable);
bool   XfWaterCausticsEnable      : register(REG_XfWaterCausticsEnable);
float4 gXfViewProjI[4]            : register(REG_gXfViewProjI);
float4 gXfView[2]                 : register(REG_gXfView);
float4 gXfWorld[2]                : register(REG_gXfWorld);
float3 gXfEyePos                  : register(REG_gXfEyePos);
float4 gXfScreenOfs               : register(REG_gXfScreenOfs);
float4 gXfScreenScale             : register(REG_gXfScreenScale);
float  gXfLDR2Offset              : register(REG_gXfLDR2Offset);
float  gXfFogEnable               : register(REG_gXfFogEnable);
float4 gXfFogFactor               : register(REG_gXfFogFactor);
float4 gXfFogPlane                : register(REG_gXfFogPlane);
float4 gXfFogColor                : register(REG_gXfFogColor);
float4 gXfFresnelFactor           : register(REG_gXfFresnelFactor);
float  XfWaterTime                : register(REG_XfWaterTime);
float  XfWaterHdrMultiplier       : register(REG_XfWaterHdrMultiplier);
float3 XfWaterDeepColor           : register(REG_XfWaterDeepColor);
float3 XfWaterShallowColor        : register(REG_XfWaterShallowColor);
float3 XfWaterReflectionColor     : register(REG_XfWaterReflectionColor);
float3 XfWaterCausticsColor       : register(REG_XfWaterCausticsColor);
float  XfWaterReflectionAmount    : register(REG_XfWaterReflectionAmount);
float  XfWaterAmount              : register(REG_XfWaterAmount);
float  XfWaterAmp                 : register(REG_XfWaterAmp);
float  XfWaterFreq                : register(REG_XfWaterFreq);
float3 XfWaterTransparency        : register(REG_XfWaterTransparency);
float2 XfWaterScattering          : register(REG_XfWaterScattering);
float  XfWaterCubeMapLod          : register(REG_XfWaterCubeMapLod);
float  XfWaterRefractionAmp       : register(REG_XfWaterRefractionAmp);
float  XfWaterRefractionScale     : register(REG_XfWaterRefractionScale);
float  XfWaterCausticsScale       : register(REG_XfWaterCausticsScale);
float  XfWaterCausticsFluctuation : register(REG_XfWaterCausticsFluctuation);
sampler2D   XfWaterNormalMapSampler   : register(REG_XfWaterNormalMapSampler);
samplerCUBE XfWaterCubeMapSampler     : register(REG_XfWaterCubeMapSampler);
sampler2D   XfWaterCausticsSampler    : register(REG_XfWaterCausticsSampler);
sampler2D   XfWaterSceneBufferSampler : register(REG_XfWaterSceneBufferSampler);
sampler2D   XfWaterZBufferSampler     : register(REG_XfWaterZBufferSampler);


struct PS_IN {
    float3 t0   : TEXCOORD1;
    float3 t1   : TEXCOORD2;
    float3 t2   : TEXCOORD3;
    float4 uv01 : TEXCOORD4;
    float2 uv2  : TEXCOORD5;
    float4 scr  : TEXCOORD6;   // clip x, y, -, w
    float3 wpos : TEXCOORD7;
    float2 vpos : VPOS;
};

float3 water_normal(float2 uv) {
    const float4 t = tex2D(XfWaterNormalMapSampler, uv);
    const float x = 2.0 * (t.r - 0.517647088), y = 2.0 * (t.a - 0.5), z = 2.0 * (t.g - 0.509803951);
    const float nx = y * x;
    return float3(nx, z, sqrt(1.0 - nx * nx - z * z));
}

// sin / cos of x turned into -pi .. pi as the stock shader does (frac(x / 2pi + 0.5) * 2pi - pi)
float wrap_angle(float x) { return frac(x * 0.159154937 + 0.5) * 6.28318548 - 3.14159274; }

float4 main(PS_IN i) : COLOR0 {
    const float3 nt = water_normal(i.uv01.xy) + water_normal(i.uv01.zw) + water_normal(i.uv2);
    const float3 N = normalize(float3(dot(i.t0, nt), dot(i.t1, nt), dot(i.t2, nt)));
    const float3 toeye = gXfEyePos - i.wpos;
    const float dist = length(toeye);
    const float3 V = toeye / dist;
    const float c = dot(-V, N);                                   // -cos
    const float3 R = N * (-2.0 * c) - V;
    const float4 cube = texCUBElod(XfWaterCubeMapSampler, float4(R, XfWaterCubeMapLod));
    float3 refl = cube.rgb / cube.a * (1.0 + XfWaterHdrMultiplier);
#if WATER_SSR
    const float4 hit = ssr_trace(i.wpos, normalize(R), 0.0, frac(52.9829189 * frac(dot(i.vpos, float2(0.06711056, 0.00583715)))),
                                 gXfLDR2Offset);
    refl = lerp(refl, hit.rgb, hit.a * gSsr.y);
#endif
    const float x = 1.0 - c, x2 = x * x;
    const float fres = 1.0 - saturate(x * x2 * x2 * gXfFresnelFactor.x + gXfFresnelFactor.y);

    // refraction: the refracted view ray (eta 0.75) against the incoming one, in view x / y, offsets the scene lookup
    const float k = sqrt((1.0 - c * c) * -0.562781334 + 1.0);
    const float3 T = normalize(V * -0.750187576 - N * (c * 0.750187576 + k));
    const float2 off = (float2(dot(T, gXfView[0].xyz), dot(T, gXfView[1].xyz)) -
                        float2(dot(-V, gXfView[0].xyz), dot(-V, gXfView[1].xyz))) * XfWaterRefractionAmp;
    const float iw = 1.0 / i.scr.w;
    const float2 ndc = i.scr.xy * iw * XfWaterRefractionScale + off * saturate(iw * 1000.0);
    const float2 suv = (ndc + gXfScreenOfs.xy) * gXfScreenScale.xy;
    const float4 zt = tex2D(XfWaterZBufferSampler, suv);
    const float z = dot(zt.rga, float3(0.00389099144, 1.51991853e-005, 0.99609381));
    const float kt = 1.0 / (XfWaterTransparency.x - XfWaterTransparency.y);
    const float below = max(kt * XfWaterTransparency.y * XfWaterTransparency.x / (XfWaterTransparency.y * kt + z) - i.scr.w, 0.0);
    float3 scene = tex2D(XfWaterSceneBufferSampler, suv).rgb * 2.0;
    // the refracted point in the world (row 1 / w = its height)
    const float4 cp = float4(ndc, z, 1.0);
    const float wq = 1.0 / dot(cp, gXfViewProjI[3]);
    const float2 wxz = float2(dot(cp, gXfViewProjI[0]), dot(cp, gXfViewProjI[2])) * wq;
    const float wy = dot(cp, gXfViewProjI[1]);
    // caustics: two scrolling taps in the world's x / z
    const float ics = 1.0 / XfWaterCausticsScale;
    const float a0 = wrap_angle(XfWaterTime * XfWaterCausticsFluctuation * 0.0159154944 * 6.28318548);
    const float a1 = wrap_angle(-XfWaterTime * XfWaterCausticsFluctuation * 0.00588873308 * 6.28318548);
    const float4 ca = tex2D(XfWaterCausticsSampler, wxz * ics + float2(cos(a0), sin(a0)));
    const float4 cb = tex2D(XfWaterCausticsSampler, wxz * ics * 0.769999981 + float2(cos(a1), sin(a1)));
    float3 body;
    if (XfWaterFilterEnable) {
        // the surface's height over the refracted point: the world's y plus two sine waves
        float h = gXfWorld[1].w;
        const float3 w0 = float3(XfWaterAmp * 100.0, -1.0, 0.0), w1 = float3(XfWaterAmp * 50.0, -0.699999988, 0.699999988);
        const float2 f0 = float2(XfWaterFreq * 0.00999999978, 0.5), f1 = float2(XfWaterFreq * 0.0199999996, 1.29999995);
        h += w0.x * sin(wrap_angle(dot(w0.yz, wxz) * f0.x + f0.y * XfWaterTime));
        h += w1.x * sin(wrap_angle(dot(w1.yz, wxz) * f1.x + f1.y * XfWaterTime));
        const float depth = max(h - wy * wq, 0.0);
        if (XfWaterCausticsEnable) scene += (ca.rgb + cb.rgb) * XfWaterCausticsColor;
        const float s = depth / XfWaterScattering.x;
        const float3 tint = lerp(1.0, XfWaterDeepColor, saturate(s));
        const float3 deep = lerp(scene * tint, XfWaterDeepColor, saturate(below / XfWaterScattering.x));
        const float3 shallow = XfWaterShallowColor * (1.0 - saturate(s * 0.5));
        body = saturate(shallow * saturate(below / XfWaterScattering.y) + deep);
    } else {
        const float3 col = lerp(XfWaterDeepColor, XfWaterShallowColor, 1.0 - max(dot(V, N), 0.0));
        body = lerp(scene, col, saturate(below / XfWaterTransparency.z));
    }
    float3 col = lerp(body * XfWaterAmount, refl * XfWaterReflectionColor * XfWaterReflectionAmount, fres);
    float fog = max((dist - gXfFogFactor.x) * gXfFogFactor.z, dot(gXfFogPlane, float4(i.wpos, 1.0)) * gXfFogFactor.w);
    fog = max(min(gXfFogColor.w, fog), 0.0);
    fog = gXfFogEnable > 0.0 ? fog : 0.0;
    return float4(lerp(col, gXfFogColor.rgb, fog) * 0.5 + gXfLDR2Offset, 1.0);
}

)hlsl" R"hlsl(#elif WATER_KIND == 2
// water_flowing.hlsl: dmc4_hook's XfFlowingWater pixel shader (rivers, the port's channels; XfFlowingWater.bfx, 114 slots)
// with screen-space reflections in place of the environment cube's where the trace finds the scene. Registers from the
// replaced shader's constant table (REG_<name>); WATER_SSR 0 = what the stock shader computes.

float3 gXfEyePos                   : register(REG_gXfEyePos);
float  gXfLDR2Offset               : register(REG_gXfLDR2Offset);
float  gXfFogEnable                : register(REG_gXfFogEnable);
float4 gXfFogFactor                : register(REG_gXfFogFactor);
float4 gXfFogPlane                 : register(REG_gXfFogPlane);
float4 gXfFogColor                 : register(REG_gXfFogColor);
float4 gXfFresnelFactor            : register(REG_gXfFresnelFactor);
float4 gXfFlowingWaterColor        : register(REG_gXfFlowingWaterColor);
float3 gXfFlowingWaterReflectColor : register(REG_gXfFlowingWaterReflectColor);
float4 gXfFlowingWaterHeight       : register(REG_gXfFlowingWaterHeight);
float  gXfFlowingWaterMipLevel     : register(REG_gXfFlowingWaterMipLevel);
samplerCUBE XfSamplerEnvironmentMap : register(REG_XfSamplerEnvironmentMap);
sampler2D   gXfFlowingWaterSampler  : register(REG_gXfFlowingWaterSampler);


struct PS_IN {
    float4 u    : TEXCOORD0;   // the four normal map taps' u
    float4 v    : TEXCOORD1;   // and v
    float3 tx   : TEXCOORD2;   // the frame: x, y, z axes of the normal map's space in the world
    float3 ty   : TEXCOORD3;
    float3 tz   : TEXCOORD4;
    float3 wpos : TEXCOORD5;
    float4 col  : COLOR0;
    float2 vpos : VPOS;
};

// one tap: the stock decode, its slope scaled by `h`
float3 flow_normal(float2 uv, float h) {
    const float4 t = tex2D(gXfFlowingWaterSampler, uv);
    const float x = 2.0 * (t.r - 0.517647088), y = 2.0 * (t.a - 0.5), z = 2.0 * (t.g - 0.509803951);
    const float nx = y * x;
    return float3(nx * h, z * h, sqrt(1.0 - nx * nx - z * z));
}

float4 main(PS_IN i) : COLOR0 {
    float3 n = normalize(flow_normal(float2(i.u.y, i.v.y), gXfFlowingWaterHeight.y));
    n += normalize(flow_normal(float2(i.u.x, i.v.x), gXfFlowingWaterHeight.x));
    n += normalize(flow_normal(float2(i.u.z, i.v.z), gXfFlowingWaterHeight.z));
    n += normalize(flow_normal(float2(i.u.w, i.v.w), gXfFlowingWaterHeight.w));
    n = normalize(n);
    const float3 N = normalize(i.tz) * n.y + normalize(i.ty) * n.x + normalize(i.tx) * n.z;
    const float3 fromeye = i.wpos - gXfEyePos;
    const float dist = length(fromeye);
    const float3 D = fromeye / dist;
    const float dn = dot(D, N);
    const float3 R = normalize(N * (-2.0 * dn) + D);
    const float4 envt = texCUBElod(XfSamplerEnvironmentMap, float4(R, gXfFlowingWaterMipLevel));
    float3 env = envt.rgb / max(envt.a, 0.00392156886);
#if WATER_SSR
    const float4 hit = ssr_trace(i.wpos, R, 0.0, frac(52.9829189 * frac(dot(i.vpos, float2(0.06711056, 0.00583715)))), gXfLDR2Offset);
    env = lerp(env, hit.rgb, hit.a * gSsr.y);
#endif
    const float x = 1.0 - dn, x2 = x * x;
    const float f = saturate(x * x2 * x2 * gXfFresnelFactor.x + gXfFresnelFactor.y);
    const float3 col = lerp(env * gXfFlowingWaterReflectColor, gXfFlowingWaterColor.rgb, f) * i.col.rgb;
    float fog = max((dist - gXfFogFactor.x) * gXfFogFactor.z, dot(gXfFogPlane, float4(i.wpos, 1.0)) * gXfFogFactor.w);
    fog = max(min(gXfFogColor.w, fog), 0.0);
    fog = gXfFogEnable > 0.0 ? fog : 0.0;
    return float4(lerp(col, gXfFogColor.rgb, fog) * 0.5 + gXfLDR2Offset, gXfFlowingWaterColor.w * i.col.a);
}

)hlsl" R"hlsl(#elif WATER_KIND == 3
// water_mirror.hlsl: XfInteractiveWater.bfx's surface shader (tXfInteractiveWaterGeometory, 0x1A58): a flat square with its
// own mirror and refraction pictures, both shifted by the normals of its 512 x 512 ripple map. The game's shader builds the
// world normal and the mirror's shift from the unit's axes with their scale in them, although the ripple map's slopes are
// in world units already: at mScale 1 (the game's own water) nothing, at 5.5 (NG3's Tokyo canal, 110 m) every tilt x 5.5
// and the mirror's shift x 5.5 twice more, so the picture broke into hard patches along the map's 21 cm texels ("water has
// squarish texture", the user 2026-12-28). A stretched unit (scale over 2, all of it from 3) gets unit axes, the map read
// smoothly, and small moving waves the map can't hold. Up to scale 2: exactly the game's shader.
float4 gXfViewProj[4]                 : register(REG_gXfViewProj);
float3 gXfEyePos                      : register(REG_gXfEyePos);
float  gXfLDR2Offset                  : register(REG_gXfLDR2Offset);
float  gXfFogEnable                   : register(REG_gXfFogEnable);
float4 gXfFogFactor                   : register(REG_gXfFogFactor);
float4 gXfFogPlane                    : register(REG_gXfFogPlane);
float4 gXfFogColor                    : register(REG_gXfFogColor);
float4 gXfFresnelFactor               : register(REG_gXfFresnelFactor);
float  XfInteractiveWaterReflectScale : register(REG_XfInteractiveWaterReflectScale);
float  XfInteractiveWaterRefractScale : register(REG_XfInteractiveWaterRefractScale);
float  XfInteractiveWaterBias         : register(REG_XfInteractiveWaterBias);
sampler2D SamplerMaskMap         : register(REG_SamplerMaskMap);
sampler2D SamplerNormalMapFilter : register(REG_SamplerNormalMapFilter);
sampler2D SamplerReflectionMap   : register(REG_SamplerReflectionMap);
sampler2D SamplerRefractionMap   : register(REG_SamplerRefractionMap);
float4 gMirrorTime                    : register(c168);   // x seconds of game time (WaterSSR's bind hook)

struct PS_IN {
    float4 col  : COLOR0;      // x how much of the ripples show (0 at the square's rim)
    float2 uv   : TEXCOORD0;
    float3 wpos : TEXCOORD1;
    float3 up   : TEXCOORD2;   // the unit's axes in the world, their lengths its scale
    float3 ax   : TEXCOORD3;
    float3 az   : TEXCOORD4;
};

#ifndef WATER_EXACT
// The ripple map (512 x 512, linear filter) through a cubic B-spline, four bilinear taps: no creases along its texels
float3 ripples_smooth(float2 uv) {
    const float2 p = uv * 512.0 - 0.5;
    const float2 f = frac(p), c = p - f;
    const float2 g = 1.0 - f;
    const float2 w0 = g * g * g / 6.0, w3 = f * f * f / 6.0;
    const float2 w1 = 2.0 / 3.0 - f * f * (1.0 - 0.5 * f), w2 = 1.0 - w0 - w1 - w3;
    const float2 s0 = w0 + w1, s1 = w2 + w3;
    const float2 u0 = (c - 0.5 + w1 / s0) / 512.0, u1 = (c + 1.5 + w3 / s1) / 512.0;
    return (tex2Dlod(SamplerNormalMapFilter, float4(u0.x, u0.y, 0, 0)).xyz * s0.x
          + tex2Dlod(SamplerNormalMapFilter, float4(u1.x, u0.y, 0, 0)).xyz * s1.x) * s0.y
         + (tex2Dlod(SamplerNormalMapFilter, float4(u0.x, u1.y, 0, 0)).xyz * s0.x
          + tex2Dlod(SamplerNormalMapFilter, float4(u1.x, u1.y, 0, 0)).xyz * s1.x) * s1.y;
}

// One small wave's slope (world x, z): `k` its direction x 2 pi / length (1 / cm), at the speed water waves of that length
// have; gone where it would be under two pixels long
float2 wave(float2 p, float2 k, float slope, float pixel) {
    const float n = length(k);
    return k / n * (slope * saturate(1.5 - n * pixel) * cos(dot(k, p) - sqrt(981.0 * n) * gMirrorTime.x));
}
float2 small_waves(float2 p, float pixel) {
    p += 9.0 * sin(p.yx * 0.021 + float2(0.0, 1.7)) + 5.0 * sin(p.yx * 0.047 + float2(2.1, 0.4));   // no straight crests
    float2 s = wave(p, float2(-0.058, 0.021), 0.050, pixel);
    s += wave(p, float2(-0.071, -0.043), 0.045, pixel);
    s += wave(p, float2(-0.034, 0.102), 0.040, pixel);
    s += wave(p, float2(-0.139, 0.037), 0.036, pixel);
    s += wave(p, float2(0.061, 0.151), 0.032, pixel);
    s += wave(p, float2(-0.167, -0.121), 0.028, pixel);
    s += wave(p, float2(0.093, -0.243), 0.024, pixel);
    return s;
}
#endif

float2 screen(float3 p) {
    const float4 v = float4(p, 1.0);
    const float2 ndc = float2(dot(v, gXfViewProj[0]), dot(v, gXfViewProj[1])) / dot(v, gXfViewProj[3]);
    const float2 s = ndc * XfInteractiveWaterBias * 0.5 + 0.5;
    return float2(s.x, 1.0 - s.y);
}

float4 main(PS_IN i) : COLOR0 {
    const float alpha = 1.0 - tex2D(SamplerMaskMap, i.uv).z;
    float3 n = tex2D(SamplerNormalMapFilter, i.uv).xyz;
    float3 ax = i.ax, az = i.az;
#ifndef WATER_EXACT
    const float lx = length(i.ax), lz = length(i.az);
    const float stretched = saturate(max(lx, lz) - 2.0);
    n = lerp(n, ripples_smooth(i.uv), stretched);
    ax /= lerp(1.0, lx, stretched);
    az /= lerp(1.0, lz, stretched);
#endif
    n = n * 2.0 - 1.0;
    float3 N = n.z * i.up + n.x * ax + n.y * az;
    N = normalize(N);
#ifndef WATER_EXACT
    const float2 fine = small_waves(i.wpos.xz, max(length(ddx(i.wpos)), length(ddy(i.wpos))));
    N = normalize(N - float3(fine.x, 0.0, fine.y) * stretched);
#endif
    N = i.up + i.col.x * (N - i.up);
    const float3 mirrored = i.wpos + (dot(N, az) * az + dot(N, ax) * ax) * XfInteractiveWaterReflectScale;
    const float3 refl = tex2D(SamplerReflectionMap, screen(mirrored)).rgb * 2.0;
    const float3 refr = tex2D(SamplerRefractionMap, screen(i.wpos - N * XfInteractiveWaterRefractScale)).rgb * 2.0;
    const float3 view = i.wpos - gXfEyePos;
    const float dist = length(view);
    const float x = 1.0 - dot(N, view / dist), x2 = x * x;
    const float3 col = lerp(refl, refr, saturate(x * (x2 * x2) * gXfFresnelFactor.x + gXfFresnelFactor.y));
    float fog = max((dist - gXfFogFactor.x) * gXfFogFactor.z, dot(gXfFogPlane, float4(i.wpos, 1.0)) * gXfFogFactor.w);
    fog = max(min(gXfFogColor.w, fog), 0.0);
    fog = gXfFogEnable > 0.0 ? fog : 0.0;
    return float4(lerp(col, gXfFogColor.rgb, fog) * 0.5 + gXfLDR2Offset, alpha);
}
#endif
)hlsl"
