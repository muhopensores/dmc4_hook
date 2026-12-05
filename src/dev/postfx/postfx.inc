// The post effects' pixel shaders (PostFX.cpp includes them as one string). In the game, Write file puts a copy in
// nativePC\shader\postfx\postfx.hlsl, which is then used instead (Reload recompiles it).
R"hlsl(// postfx.hlsl: dmc4_hook PostFX (Vibed\PostFX\README.md). Pixel shaders over a full-screen triangle, drawn after the
// opaque scene and before anything transparent:
//   ps_ao       ambient occlusion from the frame's depth texture into an 8-bit target of its own;
//   ps_contact  contact shadows: a short march toward the sun through the depth, into the same target (times the AO);
//   ps_blur     a depth-aware 4 x 4 blur of it (the sample patterns repeat every 4 x 4 pixels), multiplied onto the scene;
//   ps_temporal with "steady over time": the blurred AO blended with last frame's at the same world point (reprojected
//               through last frame's view-projection; a different distance there = something else was there: not used),
//               and ps_apply multiplies that onto the scene;
//   ps_outline  ink lines from the depth (silhouettes and creases), multiplied onto the scene;
//   ps_fxaa     anti-aliasing (FXAA 3.11's quality algorithm, Lottes 2011) from a copy of the scene, written over it.
// The depth texture (sRender +0x1700C, Vibed\RE\depth_texture.md) holds clip z / w packed into A (top byte), R and G.
// Positions are rebuilt in a camera space of the screen's own axes (x right, y up, z = distance ahead), so the
// projection's sign conventions don't matter.

sampler2D gDepth : register(s0);    // point, clamp
sampler2D gAo    : register(s1);    // point, clamp (ps_blur)

float4 gProj   : register(c0);      // P00, P11, P22, P32 of the camera's projection (row vectors: clip = view x P)
float4 gProj2  : register(c1);      // P23, -, -, -
float4 gScreen : register(c2);      // 1 / width, 1 / height, width, height
float4 gAoParam: register(c3);      // radius (world units, cm), strength, bias, fade start (distance)
float4 gAoParam2: register(c4);     // fade end (distance), max screen radius (uv), view (0 picture, 1 AO, 2 depth), -
float4 gLine    : register(c5);     // offset (px), silhouette threshold, crease threshold, opacity
float4 gLineColor: register(c6);    // rgb, the distance (cm) where lines are gone
float4 gContact : register(c7);     // toward the sun in this camera space (x right, y up, z ahead), ray length (cm)
float4 gContact2: register(c8);     // thickness (cm), darkness, the distance (cm) where they're gone, -
float4 gAA      : register(c9);     // subpixel softening (0 .. 1), edge threshold, darkest edge threshold, -
float4 gSel     : register(c10);    // the selected object's ID / 255, line width (px), -, -
float4 gSelColor: register(c11);    // the highlight's colour
float4 gInvVP[4] : register(c12);   // temporal: rows of inverse(this frame's view-projection): world = (dot(clip, r0), ...)
float4 gPrevVP[4]: register(c16);   // temporal: rows of last frame's view-projection
float4 gHalf     : register(c21);   // x the AO / GI targets' texel in full-resolution pixels (2: half resolution), y the
                                    // shift (px) that puts a half-resolution pixel on a full-resolution texel's centre
float4 gTemporal : register(c20);   // temporal: x this frame's weight at rest (1 = no history), y distance tolerance
                                    // (fraction), z the weight when moving, w the move (px) that gets it
sampler2D gHist  : register(s3);    // temporal: last frame's result (r AO, g distance in cm), linear, clamp
sampler2D gScene : register(s2);    // the scene's copy (linear, clamp; ps_fxaa)

static const int kSamples = 16;

float raw_depth(float2 uv) {
    float4 t = tex2Dlod(gDepth, float4(uv, 0, 0));
    return dot(t.rga, float3(0.00389099144, 1.51991853e-005, 0.99609381));
}

// distance ahead of the camera for a stored depth
float distance_of(float z) { return abs(gProj.w / (z * gProj2.x - gProj.z)); }

float3 position(float2 uv, float z) {
    float d = distance_of(z);
    float2 ndc = uv * float2(2, -2) + float2(-1, 1);
    return float3(ndc.x * d / abs(gProj.x), ndc.y * d / abs(gProj.y), d);
}

float3 position_at(float2 uv) { return position(uv, raw_depth(uv)); }

// the surface normal from the nearer neighbour on each axis, so it doesn't smear across silhouettes; facing the camera
float3 normal_at(float2 uv, float3 p) {
    float3 px1 = position_at(uv + float2(gScreen.x, 0)), px0 = position_at(uv - float2(gScreen.x, 0));
    float3 py1 = position_at(uv - float2(0, gScreen.y)), py0 = position_at(uv + float2(0, gScreen.y));
    float3 dx = abs(px1.z - p.z) < abs(p.z - px0.z) ? px1 - p : p - px0;
    float3 dy = abs(py1.z - p.z) < abs(p.z - py0.z) ? py1 - p : p - py0;
    float3 n = normalize(cross(dx, dy));
    return dot(n, p) > 0 ? -n : n;
}

// a camera-space point to its screen uv
float2 uv_of(float3 q) {
    float2 ndc = float2(q.x * abs(gProj.x), q.y * abs(gProj.y)) / q.z;
    return float2(0.5 + 0.5 * ndc.x, 0.5 - 0.5 * ndc.y);
}

float4 ps_ao(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0 {
    uv -= gHalf.y * gScreen.xy;   // (a half-resolution pixel's centre is a texel border: the depth reads would flip)
    float z = raw_depth(uv);
    if (z >= 0.99999) return 1;                              // nothing drawn here (sky)
    float3 p = position(uv, z);
    float fade = saturate((gAoParam2.x - p.z) / max(gAoParam2.x - gAoParam.w, 1.0));
    if (fade <= 0) return 1;

    float3 n = normal_at(uv, p);

    float radius = gAoParam.x;
    float2 r_uv = radius * 0.5 * abs(gProj.xy) / p.z;        // the radius on screen at this distance
    float k = min(1.0, gAoParam2.y / max(r_uv.x, r_uv.y));   // near the camera the disk would cover the screen
    r_uv *= k;
    radius *= k;

    // a 16-point spiral, turned per pixel by a 4 x 4 pattern (the blur averages it out)
    float2 cell = fmod(vpos, 4.0);
    float turn = (cell.x * 4.0 + cell.y) * (6.2831853 / 16.0) + cell.x * 0.7 + gAoParam2.w * 2.3999632;   // w: frame (temporal)
    float sum = 0, count = 0;
    for (int i = 0; i < kSamples; ++i) {
        float a = i * 2.3999632 + turn;
        float s = sqrt((i + 0.5) / kSamples);
        float2 o = float2(cos(a), sin(a)) * s * r_uv * float2(1, -1);
        float2 t = uv + o;
        if (any(t != saturate(t))) continue;                 // off screen: the clamped edge would occlude
        count += 1;
        float3 q = position_at(t);
        float3 v = q - p;
        float dd = dot(v, v);
        float occ = max(0, dot(n, v) * rsqrt(dd + 1e-4) - gAoParam.z);
        sum += occ * saturate(1 - dd / (radius * radius));
    }
    float ao = saturate(1 - gAoParam.y * sum / max(count, 1));
    ao = lerp(1, ao, fade);
    return float4(ao, ao, ao, 1);
}

)hlsl" R"hlsl(// ---- GTAO (ground-truth ambient occlusion: Jimenez et al. 2016, as Intel's XeGTAO writes it) ----
// Per pixel, kSlices directions on screen (turned per pixel and frame; the blur and the temporal pass average them). In
// each direction's slice through the view vector, the highest horizon on both sides is searched (kSteps depth samples a
// side, closer ones denser), and the visible part of the hemisphere around the normal projected into the slice is
// integrated with the cosine weight. 1 = open, 0 = closed. gAoParam.y = strength (an exponent on the visibility).
static const int kSlices = 3;
static const int kSteps = 6;

float fast_acos(float x) {
    float a = abs(x);
    float r = (-0.156583 * a + 1.570796) * sqrt(max(1.0 - a, 0.0));
    return x >= 0 ? r : 3.14159265 - r;
}

float4 ps_gtao(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0 {
    uv -= gHalf.y * gScreen.xy;   // (a half-resolution pixel's centre is a texel border: the depth reads would flip)
    float z = raw_depth(uv);
    if (z >= 0.99999) return 1;                              // nothing drawn here (sky)
    float3 p = position(uv, z);
    float fade = saturate((gAoParam2.x - p.z) / max(gAoParam2.x - gAoParam.w, 1.0));
    if (fade <= 0) return 1;

    float3 n = normal_at(uv, p);
    float3 v = normalize(-p);

    float radius = gAoParam.x;
    float2 r_uv = radius * 0.5 * abs(gProj.xy) / p.z;        // the radius on screen at this distance
    float k = min(1.0, gAoParam2.y / max(r_uv.x, r_uv.y));   // near the camera the disk would cover the screen
    r_uv *= k;
    radius *= k;
    // samples fade out from 38 % of the radius to the radius
    float fall_mul = -1.0 / (0.615 * radius), fall_add = (1.0 - 0.615) / 0.615 + 1.0;

    float2 cell = fmod(vpos, 4.0);
    float noise_slice = frac((cell.x * 4.0 + cell.y) / 16.0 + gAoParam2.w * 0.618034);
    float noise_step = frac((cell.y * 4.0 + cell.x) / 16.0 * 7.0 + gAoParam2.w * 0.7548777 + 0.5 / 16.0);
    float min_step = 1.3 * max(gScreen.x, gScreen.y) * gHalf.x;   // past the pixel's own texel

    float vis = 0;
    [loop] for (int s = 0; s < kSlices; ++s) {
        float phi = (s + noise_slice) * (3.14159265 / kSlices);
        float2 omega = float2(cos(phi), sin(phi));
        float3 dir = float3(omega, 0);                       // camera space (x right, y up)
        float2 off_uv = omega * float2(1, -1) * r_uv;         // the same on screen (v down)
        float3 ortho = dir - dot(dir, v) * v;
        float3 axis = normalize(cross(ortho, v));
        float3 pn = n - axis * dot(n, axis);
        float pn_len = length(pn);
        float cos_n = saturate(dot(pn, v) / max(pn_len, 1e-4));
        float sign_n = dot(ortho, pn) >= 0 ? 1.0 : -1.0;
        float nang = sign_n * fast_acos(cos_n);
        float low0 = cos(nang + 1.5707963), low1 = cos(nang - 1.5707963);
        float hc0 = low0, hc1 = low1;
        [unroll] for (int i = 0; i < kSteps; ++i) {
            float t = (i + noise_step) / kSteps;
            t = t * t;
            float2 o = off_uv * t;
            o += normalize(off_uv + 1e-6) * min_step;
            float2 t0 = uv + o, t1 = uv - o;
            float3 d0 = position_at(t0) - p, d1 = position_at(t1) - p;
            float l0 = length(d0), l1 = length(d1);
            float c0 = dot(d0 / max(l0, 1e-3), v), c1 = dot(d1 / max(l1, 1e-3), v);
            float w0 = saturate(l0 * fall_mul + fall_add), w1 = saturate(l1 * fall_mul + fall_add);
            if (any(t0 != saturate(t0))) w0 = 0;              // off screen: no occluder
            if (any(t1 != saturate(t1))) w1 = 0;
            hc0 = max(hc0, lerp(low0, c0, w0));
            hc1 = max(hc1, lerp(low1, c1, w1));
        }
        float h0 = -fast_acos(hc1), h1 = fast_acos(hc0);
        h0 = nang + clamp(h0 - nang, -1.5707963, 1.5707963);
        h1 = nang + clamp(h1 - nang, -1.5707963, 1.5707963);
        float sn = sin(nang);
        float a0 = (cos_n + 2.0 * h0 * sn - cos(2.0 * h0 - nang)) * 0.25;
        float a1 = (cos_n + 2.0 * h1 * sn - cos(2.0 * h1 - nang)) * 0.25;
        vis += lerp(pn_len, 1.0, 0.05) * (a0 + a1);
    }
    vis = saturate(vis / kSlices);
    float ao = pow(vis, max(gAoParam.y, 0.0) * 0.5);
    ao = lerp(1, ao, fade);
    return float4(ao, ao, ao, 1);
}

)hlsl" R"hlsl(// ---- the depth pyramid (screen-space reflections' Hi-Z trace; built at the main scene's first solid tag) ----
// R32F, linear distance ahead (cm), every level the nearest of the 2 x 2 texels under it (the third row / column too at an
// odd edge). Level 0 from the packed depth (gDepth, s0); the others from the level above it, bound at s0 (point, mips).
float4 gHiz : register(c170);   // x the source level, y / z its size in texels

float4 ps_linz(float2 uv : TEXCOORD0) : COLOR0 {
    float z = raw_depth(uv);
    return float4(z >= 0.99999 ? 1e9 : distance_of(z), 0, 0, 1);
}

float4 ps_hiz(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0 {
    float2 src = floor(vpos) * 2.0;
    float2 inv = 1.0 / gHiz.yz;
    float2 last = gHiz.yz - 1.0;
    bool wide = src.x + 2.0 == last.x, tall = src.y + 2.0 == last.y;   // an odd size: this texel takes the edge too
    float m = 1e10;
    [unroll] for (int y = 0; y < 3; ++y) {
        [unroll] for (int x = 0; x < 3; ++x) {
            if ((x < 2 || wide) && (y < 2 || tall))
                m = min(m, tex2Dlod(gDepth, float4((src + float2(x, y) + 0.5) * inv, 0, gHiz.x)).r);
        }
    }
    return float4(m, 0, 0, 1);
}
float4 ps_blur(float2 uv : TEXCOORD0) : COLOR0 {
    float dc = distance_of(raw_depth(uv));
    if (gAoParam2.z > 1.5) { float g = frac(dc / 1000.0); return float4(g, g, g, 1); }   // depth: bands every 10 m
    float sum = 0, wsum = 0;
    for (int y = -2; y < 2; ++y) {
        for (int x = -2; x < 2; ++x) {
            float2 t = uv + float2(x, y) * gHalf.x * gScreen.xy;   // 4 x 4 AO texels: the pattern's whole cell
            float ds = distance_of(raw_depth(t));
            float w = 1.0 / (0.001 + abs(ds - dc) / dc * 50.0);   // samples on another surface count little
            sum += tex2Dlod(gAo, float4(t, 0, 0)).r * w;
            wsum += w;
        }
    }
    float ao = sum / wsum;
    return float4(ao, ao, ao, 1);
}
)hlsl" R"hlsl(// the blurred AO (gAo) blended with last frame's result at the same world point; out: r AO, g distance (cm)
float4 ps_temporal(float2 uv : TEXCOORD0) : COLOR0 {
    float cur = tex2Dlod(gAo, float4(uv, 0, 0)).r;
    float z = raw_depth(uv);
    float d = distance_of(z);
    if (z >= 0.99999 || gTemporal.x >= 1.0) return float4(cur, d, 0, 1);
    float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, z, 1.0);
    float4 w = float4(dot(clip, gInvVP[0]), dot(clip, gInvVP[1]), dot(clip, gInvVP[2]), dot(clip, gInvVP[3]));
    w /= w.w;
    float4 pc = float4(dot(w, gPrevVP[0]), dot(w, gPrevVP[1]), dot(w, gPrevVP[2]), dot(w, gPrevVP[3]));
    float expect = abs(pc.w);                                 // the point's distance ahead last frame
    float2 puv = float2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5);
    if (expect < 1.0 || any(puv != saturate(puv))) return float4(cur, d, 0, 1);
    float2 h = tex2Dlod(gHist, float4(puv, 0, 0)).rg;
    if (abs(h.y - expect) > gTemporal.y * expect) return float4(cur, d, 0, 1);   // another surface was there
    // a still pixel settles over many frames (the turning samples average out), a moving one follows faster
    float moved = length((puv - uv) * gScreen.zw);
    float weight = gTemporal.x >= 1.0 ? 1.0 : lerp(gTemporal.x, gTemporal.z, saturate(moved / gTemporal.w));
    return float4(lerp(h.x, cur, weight), d, 0, 1);
}

)hlsl" R"hlsl(// ---- motion echoes: the players' outlines left behind while they move fast, glowing and fading ----
sampler2D gEcho      : register(s5);   // echoes (r strength, g distance in cm, b hue)
float4 gEchoParam    : register(c22);  // x fade per frame, y the outline's share, z farthest (cm), w opacity
float4 gEchoTint     : register(c23);  // rgb the glow's colour, a the fill's share
float4 gEchoPrevVP[4]: register(c24);  // rows of last frame's view-projection
float4 gEchoEmit     : register(c28);  // x 1 = this frame leaves an echo
float4 gEchoIds[8]   : register(c29);  // the players' models' object IDs / 255 (0 = none): player i in 2i, 2i + 1
float4 gEchoSweep[4] : register(c37);  // per player: xy where his silhouette was last tick relative to now (uv), z 1 = on,
                                       // w his distance now (cm)
float4 gEchoCycle    : register(c41);  // x 1 = the Sandevistan colours, y the hue now
float4 gEchoVP[4]    : register(c42);  // rows of this frame's view-projection
float4 gEchoInvPrevVP[4] : register(c46);  // rows of inverse(last frame's view-projection)
float4 gEchoBody[4]  : register(c50);  // per player: xyz his feet now (game cm), w 1 = known
sampler2D gEchoJoints : register(s4);  // 24 x 4, point: player i's joint k at texel (k, i), xyz (game cm), w 1 = used
float4 gEchoArea[4]  : register(c152); // per player: the box (uv: x0 y0 x1 y1) his joints' reach covers now (none: empty)
float4 gEchoShift    : register(c54);  // xy where the trail was on screen last frame relative to now (uv), z its change
                                       // in distance (cm): the whole trail moves as one piece with the camera

// The world point on the ray through uv at view depth d (a camera's inverse view-projection's rows): two points on the
// ray and their depths (1 / the homogeneous w), view depth being linear along it.
float3 point_on_ray(float2 uv, float d, float4 r0, float4 r1, float4 r2, float4 r3) {
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 ca = float4(ndc, 0.5, 1.0), cb = float4(ndc, 0.99, 1.0);
    float4 ha = float4(dot(ca, r0), dot(ca, r1), dot(ca, r2), dot(ca, r3));
    float4 hb = float4(dot(cb, r0), dot(cb, r1), dot(cb, r2), dot(cb, r3));
    float wa = abs(1.0 / ha.w), wb = abs(1.0 / hb.w);
    float3 a = ha.xyz / ha.w, b = hb.xyz / hb.w;
    return lerp(a, b, (d - wa) / (wb - wa));
}
float3 point_now(float2 uv, float d) { return point_on_ray(uv, d, gInvVP[0], gInvVP[1], gInvVP[2], gInvVP[3]); }
float3 point_then(float2 uv, float d) {
    return point_on_ray(uv, d, gEchoInvPrevVP[0], gEchoInvPrevVP[1], gEchoInvPrevVP[2], gEchoInvPrevVP[3]);
}
float depth_now(float3 w) { return abs(dot(float4(w, 1.0), gEchoVP[3])); }
float2 uv_then(float3 w) {
    float4 p = float4(w, 1.0);
    float4 pc = float4(dot(p, gEchoPrevVP[0]), dot(p, gEchoPrevVP[1]), dot(p, gEchoPrevVP[2]), dot(p, gEchoPrevVP[3]));
    if (pc.w <= 0.0) return float2(-1.0, -1.0);
    return float2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5);
}
float4 echo_then(float2 puv) { return all(puv == saturate(puv)) ? tex2Dlod(gEcho, float4(puv, 0, 0)) : float4(0, 0, 0, 0); }

// player i's model at uv (its ID in the depth's blue byte)
bool is_player_i(float2 uv, int i) {
    float id = tex2Dlod(gDepth, float4(uv, 0, 0)).b;
    if (id < 0.5 / 255.0) return false;
    float4 t = float4(id, id, id, id);
    if (!(any(abs(gEchoIds[i * 2] - t) < 0.5 / 255.0) || any(abs(gEchoIds[i * 2 + 1] - t) < 0.5 / 255.0))) return false;
    // and inside a body-sized capsule around him: the ID byte alone isn't trustworthy (a model whose draw wasn't
    // recorded this frame can match an older frame's command range and come back with his ID: girders glowed)
    if (gEchoBody[i].w < 0.5) return false;
    float3 w = point_now(uv, distance_of(raw_depth(uv)));
    // within 45 cm of one of his joints (a girder beside him isn't, whatever its ID byte says). (From a texture: ps_3_0
    // has no computed constant index, and fxc emulated one with ~48 compare-selects a read.)
    [loop] for (int k = 0; k < 24; ++k) {
        float4 j = tex2Dlod(gEchoJoints, float4((k + 0.5) / 24.0, (i + 0.5) / 4.0, 0, 0));
        if (j.w < 0.5) break;
        float3 d = w - j.xyz;
        if (dot(d, d) < 45.0 * 45.0) return true;
    }
    return false;
}

float3 hue_rgb(float h) {
    float3 k = abs(frac(h + float3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0);
    return saturate(k - 1.0);
}

// The point at uv, last frame (through the camera alone): its place on screen and its distance then.
float2 reproject(float2 uv, float z, out float expect) {
    float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, min(z, 0.99999), 1.0);
    float4 w = float4(dot(clip, gInvVP[0]), dot(clip, gInvVP[1]), dot(clip, gInvVP[2]), dot(clip, gInvVP[3]));
    w /= w.w;
    float4 pc = float4(dot(w, gEchoPrevVP[0]), dot(w, gEchoPrevVP[1]), dot(w, gEchoPrevVP[2]), dot(w, gEchoPrevVP[3]));
    expect = abs(pc.w);
    return float2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5);
}

)hlsl" R"hlsl(// The echoes, carried with the camera and faded; while a player's trail is open, every pixel his silhouette swept over
// since the last tick (it covers uv when moved back toward where it was by s of the way), at the strength of s ago, with
// the hue of now.
float4 ps_echo_update(float2 uv : TEXCOORD0) : COLOR0 {
    // last frame's trail, moved as one piece by how a point at the player's place moved on screen (the trail lies around
    // him; carrying each pixel by its own depth smeared it along thin nearby things, girders)
    float4 old = echo_then(uv + gEchoShift.xy);
    old.g += gEchoShift.z;
    old.r *= gEchoParam.x;
    if (gEchoEmit.x < 0.5) return old;
    float best = 2.0, dist = 0.0;
    [unroll] for (int i = 0; i < 4; ++i) {
        if (gEchoSweep[i].z < 0.5) continue;
        // only the steps whose point lies in his box (on screen): the part of 0..1 where uv - sweep x s is inside it
        float2 sw = gEchoSweep[i].xy;
        sw = abs(sw) < 1e-6 ? 1e-6 : sw;
        float2 t0 = (uv - gEchoArea[i].zw) / sw, t1 = (uv - gEchoArea[i].xy) / sw;
        float2 lo = min(t0, t1), hi = max(t0, t1);
        float k0 = ceil(max(max(lo.x, lo.y), 0.0) * 8.0), k1 = floor(min(min(hi.x, hi.y), 1.0) * 8.0);
        [loop] for (int k = 0; k <= 8; ++k) {
            if (k > k1) break;
            if (k >= k0) {
                float s = k / 8.0;
                float2 q = uv - gEchoSweep[i].xy * s;      // where the silhouette was s ago, moved forward to now
                if (is_player_i(q, i)) {
                    if (s < best) { best = s; dist = distance_of(raw_depth(q)); }
                    break;
                }
            }
        }
    }
    if (best > 1.5 || dist > gEchoParam.z) return old;
    float strength = pow(gEchoParam.x, best);
    return strength > old.r ? float4(strength, dist, gEchoCycle.y, 0) : old;
}

// A glowing outline (where the echo's strength drops off toward a neighbour) and a faint fill, added onto the scene
// where the echo stands in front of what is there now (not over the player himself).
float4 ps_echo_apply(float2 uv : TEXCOORD0) : COLOR0 {
    float4 e = tex2Dlod(gEcho, float4(uv, 0, 0));
    // softened: the strength averaged over 5 x 5 taps 2 px apart (weights 1 2 3 2 1 each way)
    float soft = 0, wsum = 0, top = 0, hue = e.b;
    for (int y = -2; y <= 2; ++y)
        for (int x = -2; x <= 2; ++x) {
            float w = (3.0 - abs(x)) * (3.0 - abs(y));
            float4 t = tex2Dlod(gEcho, float4(uv + float2(x, y) * 2.0 * gScreen.xy, 0, 0));
            soft += t.r * w;
            wsum += w;
            if (t.r > top) { top = t.r; hue = t.b; }       // the soft edge takes its colour from the strongest tap
        }
    soft /= wsum;
    if (soft <= 0.002) return 0;
    if (e.g <= 0.0) e.g = 1e6;   // (outside the streak itself: the soft edge goes over whatever is there)
    e.r = soft;
    // not over the players themselves, nor over what is clearly in front of it (30 cm nearer); level with it (a girder
    // he brushed past) it goes over the bars as well as through the holes
    [unroll] for (int i = 0; i < 4; ++i)
        if (gEchoSweep[i].z > 0.5 && is_player_i(uv, i)) return 0;
    float z = raw_depth(uv);
    float d = z >= 0.99999 ? 1e6 : distance_of(z);
    if (d < e.g - 30.0) return 0;
    float2 o = 2.0 * gScreen.xy;
    float n = min(min(tex2Dlod(gEcho, float4(uv + float2(o.x, 0), 0, 0)).r, tex2Dlod(gEcho, float4(uv - float2(o.x, 0), 0, 0)).r),
                  min(tex2Dlod(gEcho, float4(uv + float2(0, o.y), 0, 0)).r, tex2Dlod(gEcho, float4(uv - float2(0, o.y), 0, 0)).r));
    float rim = saturate((e.r - n) * 2.0);
    float cover = saturate((rim * gEchoParam.y + gEchoTint.a * e.r) * gEchoParam.w);
    float3 colour = gEchoCycle.x > 0.5 ? hue_rgb(hue) : gEchoTint.rgb;
    return float4(colour, cover);   // blended over the scene at that opacity
}

float4 ps_apply(float2 uv : TEXCOORD0) : COLOR0 {
    float ao = tex2Dlod(gAo, float4(uv, 0, 0)).r;
    return float4(ao, ao, ao, 1);
}

// Ink lines. w = 1 / distance is linear across the screen on any plane, so its second difference is 0 on flat surfaces and
// jumps at creases; a neighbour much farther away is a silhouette, and the line goes on the nearer (front) side.
float4 ps_outline(float2 uv : TEXCOORD0) : COLOR0 {
    float z = raw_depth(uv);
    if (z >= 0.99999) return 1;
    float d = distance_of(z);
    float fade = saturate((gLineColor.w - d) / (0.4 * gLineColor.w));
    if (fade <= 0) return 1;
    float2 o = gLine.x * gScreen.xy;
    float dl = distance_of(raw_depth(uv - float2(o.x, 0))), dr = distance_of(raw_depth(uv + float2(o.x, 0)));
    float du = distance_of(raw_depth(uv - float2(0, o.y))), dd = distance_of(raw_depth(uv + float2(0, o.y)));
    float far = max(max(dl, dr), max(du, dd));
    float sil = saturate(((far - d) / d - gLine.y) / gLine.y);
    float w = 1 / d;
    float cx = abs(1 / dl + 1 / dr - 2 * w) / w, cy = abs(1 / du + 1 / dd - 2 * w) / w;
    float crease = sil > 0 ? 0 : saturate((max(cx, cy) - gLine.z) / gLine.z);
    float ink = max(sil, crease) * fade * gLine.w;
    return float4(lerp(float3(1, 1, 1), gLineColor.rgb, ink), 1);
}
// Contact shadows: from the pixel (lifted off its surface) toward the sun in 16 steps; the first step that lands behind
// the depth by less than the thickness is a nearby occluder. Nearer hits shade more. Surfaces facing away from the sun
// are left alone (the lighting already shades them).
// the 4 x 4 Bayer matrix at a pixel, 0 .. 15/16: a step offset whose pattern ps_blur's 4 x 4 cell averages out
float bayer4(float2 vpos) {
    float2 c = fmod(vpos, 4.0);
    float2 lo = fmod(c, 2.0), hi = floor(c / 2.0);
    return (4.0 * fmod(lo.x * 2.0 + lo.y * 3.0, 4.0) + fmod(hi.x * 2.0 + hi.y * 3.0, 4.0)) / 16.0;
}

// Contact shadows: 16 steps toward the sun, each pixel's steps shifted by its Bayer value (so thin occluders aren't hit
// on some frames and missed on others as they move by a pixel), soft hits (ramping in over the depth bias, out toward the
// thickness) and a soft cut where the surface turns from the sun (its normal is rebuilt from the depth: noisy). Written
// into the AO target and blurred with it (ps_blur), not straight onto the scene: 2026-11-23, "prone to bugging out and
// shimmering".
float4 ps_contact(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0 {
    uv -= gHalf.y * gScreen.xy;
    float z = raw_depth(uv);
    if (z >= 0.99999) return 1;
    float3 p = position(uv, z);
    float fade = saturate((gContact2.z - p.z) / (0.4 * gContact2.z));
    if (fade <= 0) return 1;
    float3 L = gContact.xyz;
    float3 n = normal_at(uv, p);
    float facing = saturate((dot(n, L) - 0.03) / 0.2);
    if (facing <= 0) return 1;
    float3 start = p + n * (0.5 + p.z * 0.002);             // off the surface: depth precision and the normal's error
    float jitter = bayer4(vpos);
    float occ = 0;
    [loop] for (int i = 0; i < 16; ++i) {
        float f = (i + jitter) / 16.0;
        float3 q = start + L * (gContact.w * f);
        if (q.z < 15.0) break;                                // behind the near plane
        float2 s = uv_of(q);
        if (any(s != saturate(s))) break;
        float behind = q.z - distance_of(raw_depth(s));
        float bias = 0.3 + q.z * 0.001;
        float hit = saturate((behind - bias) / bias) * saturate((gContact2.x - behind) / (0.5 * gContact2.x));
        occ = max(occ, hit * (1 - f));                        // nearer occluders darker
    }
    float shade = 1 - gContact2.y * occ * fade * facing;
    return float4(shade, shade, shade, 1);
}
// ---- FXAA ----
// The scene is the game's "LDR x 2" encoding (gamma, up to 2): luma of half of it, clamped. Edges are found by luma
// contrast, followed along their length up to 12 steps each way to find where they end, and the pixel is re-sampled
// across the edge by how far along it sits (plus a little subpixel softening).
float aa_luma(float3 c) { return dot(saturate(c * 0.5), float3(0.299, 0.587, 0.114)); }
float3 aa_rgb(float2 uv) { return tex2Dlod(gScene, float4(uv, 0, 0)).rgb; }
float aa_lum(float2 uv) { return aa_luma(aa_rgb(uv)); }

float4 ps_fxaa(float2 uv : TEXCOORD0) : COLOR0 {
    const float2 px = gScreen.xy;
    const float3 rgbM = aa_rgb(uv);
    const float lM = aa_luma(rgbM);
    const float lN = aa_lum(uv + float2(0, -px.y)), lS = aa_lum(uv + float2(0, px.y));
    const float lW = aa_lum(uv + float2(-px.x, 0)), lE = aa_lum(uv + float2(px.x, 0));
    const float hi = max(max(lN, lS), max(max(lW, lE), lM));
    const float lo = min(min(lN, lS), min(min(lW, lE), lM));
    const float range = hi - lo;
    if (range < max(gAA.z, hi * gAA.y)) return float4(rgbM, 1);

    const float lNW = aa_lum(uv - px), lSE = aa_lum(uv + px);
    const float lNE = aa_lum(uv + float2(px.x, -px.y)), lSW = aa_lum(uv + float2(-px.x, px.y));

    // subpixel: how far the pixel stands out from its neighbourhood
    const float avg = (2.0 * (lN + lS + lW + lE) + (lNW + lNE + lSW + lSE)) / 12.0;
    float sub = saturate(abs(avg - lM) / range);
    sub = smoothstep(0.0, 1.0, sub);
    sub = sub * sub * gAA.x;

    // the edge's orientation
    const float horz = abs(lNW + lSW - 2.0 * lW) + 2.0 * abs(lN + lS - 2.0 * lM) + abs(lNE + lSE - 2.0 * lE);
    const float vert = abs(lNW + lNE - 2.0 * lN) + 2.0 * abs(lW + lE - 2.0 * lM) + abs(lSW + lSE - 2.0 * lS);
    const bool horzSpan = horz >= vert;
    const float l1 = horzSpan ? lN : lW, l2 = horzSpan ? lS : lE;
    const float g1 = l1 - lM, g2 = l2 - lM;
    const bool side1 = abs(g1) >= abs(g2);
    const float gradient = max(abs(g1), abs(g2));
    float stepLen = horzSpan ? px.y : px.x;
    if (side1) stepLen = -stepLen;
    const float localAvg = 0.5 * ((side1 ? l1 : l2) + lM);

    // walk along the edge both ways until the luma leaves it
    float2 posB = uv;
    if (horzSpan) posB.y += stepLen * 0.5; else posB.x += stepLen * 0.5;
    const float2 off = horzSpan ? float2(px.x, 0) : float2(0, px.y);
    float2 posN = posB - off, posP = posB + off;
    const float gScaled = gradient * 0.25;
    float endN = aa_lum(posN) - localAvg, endP = aa_lum(posP) - localAvg;
    bool doneN = abs(endN) >= gScaled, doneP = abs(endP) >= gScaled;
    [unroll] for (int i = 1; i < 12; ++i) {
        const float q = i < 5 ? 1.0 : i == 5 ? 1.5 : i < 10 ? 2.0 : i == 10 ? 4.0 : 8.0;
        if (!doneN) { posN -= off * q; endN = aa_lum(posN) - localAvg; doneN = abs(endN) >= gScaled; }
        if (!doneP) { posP += off * q; endP = aa_lum(posP) - localAvg; doneP = abs(endP) >= gScaled; }
    }
    const float dN = horzSpan ? uv.x - posN.x : uv.y - posN.y;
    const float dP = horzSpan ? posP.x - uv.x : posP.y - uv.y;
    const bool nearN = dN < dP;
    const float endL = nearN ? endN : endP;
    const bool mBelow = lM - localAvg < 0.0;
    const float edgeOfs = ((endL < 0.0) == mBelow) ? 0.0 : 0.5 - min(dN, dP) / (dN + dP);
    const float ofs = max(edgeOfs, sub);
    float2 uvF = uv;
    if (horzSpan) uvF.y += ofs * stepLen; else uvF.x += ofs * stepLen;
    return float4(aa_rgb(uvF), 1);
}
// ---- the selection highlight ----
// The depth texture's blue byte holds each model's ID (Tags.cpp, tag.inc): a line where the selected ID meets anything
// else, on both sides, and a faint tint inside.
float tag_at(float2 uv) { return tex2Dlod(gDepth, float4(uv, 0, 0)).b; }
bool is_sel(float2 uv) { return abs(tag_at(uv) - gSel.x) < 0.002; }

float4 ps_highlight(float2 uv : TEXCOORD0) : COLOR0 {
    const bool inside = is_sel(uv);
    const float2 o = gSel.y * gScreen.xy;
    float around = 0;
    around += is_sel(uv + float2(o.x, 0)) ? 1 : 0;
    around += is_sel(uv - float2(o.x, 0)) ? 1 : 0;
    around += is_sel(uv + float2(0, o.y)) ? 1 : 0;
    around += is_sel(uv - float2(0, o.y)) ? 1 : 0;
    around += is_sel(uv + o) ? 1 : 0;
    around += is_sel(uv - o) ? 1 : 0;
    around += is_sel(uv + float2(o.x, -o.y)) ? 1 : 0;
    around += is_sel(uv + float2(-o.x, o.y)) ? 1 : 0;
    float a = 0;
    if (inside) a = around < 8 ? 1.0 : 0.12;
    else if (around > 0) a = 1.0;
    return float4(gSelColor.rgb, a);
}
)hlsl" R"hlsl(// ---- bounce light (GI): one bounce of last frame's picture ----
sampler2D gPrevScene : register(s6);   // last frame's picture before the tone map (linear, mips when there are)
sampler2D gGiCur     : register(s7);   // the gathered light (ps_gi_temporal) / the steadied result (ps_gi_apply); point
float4 gGiPrevVP[4]  : register(c160); // rows of the view-projection last frame's picture was drawn with
float4 gGi           : register(c164); // radius (cm), strength, view (1 = the bounce alone), the frame (0-15)

// the scene's "LDR x 2" gamma values to linear and back
float3 scene_lin(float3 v) { return pow(max(v * 2.0, 0.0), 2.2); }
float3 scene_out(float3 c) { return pow(max(c, 0.0), 1.0 / 2.2) * 0.5; }

// the world point under uv at stored depth z (this frame's camera)
float3 world_at(float2 uv, float z) {
    float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, z, 1.0);
    float4 w = float4(dot(clip, gInvVP[0]), dot(clip, gInvVP[1]), dot(clip, gInvVP[2]), dot(clip, gInvVP[3]));
    return w.xyz / w.w;
}
// where last frame's picture shows a world point
float2 gi_uv_then(float3 w) {
    float4 p = float4(w, 1.0);
    float4 pc = float4(dot(p, gGiPrevVP[0]), dot(p, gGiPrevVP[1]), dot(p, gGiPrevVP[2]), dot(p, gGiPrevVP[3]));
    if (pc.w <= 1.0) return float2(-1.0, -1.0);
    return float2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5);
}
// interleaved gradient noise (Jimenez 2014): a per-pixel turn the temporal blend averages out
float ign(float2 vpos) { return frac(52.9829189 * frac(dot(vpos, float2(0.06711056, 0.00583715)))); }

// The light arriving from the surfaces in a disc around the pixel (its radius in the world): each sample's colour as last
// frame's picture shows that world point, by how squarely it lies above the pixel's surface, fading with distance.
// Samples on the pixel's own plane don't count (they don't face it). Out: rgb linear.
float4 ps_gi(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0 {
    uv -= gHalf.y * gScreen.xy;
    float z = raw_depth(uv);
    if (z >= 0.99999) return 0;
    float3 p = position(uv, z);
    float3 n = normal_at(uv, p);
    float radius = gGi.x;
    float2 r_uv = radius * 0.5 * abs(gProj.xy) / p.z;
    float k = min(1.0, 0.25 / max(r_uv.x, r_uv.y));          // near the camera the disc would cover the screen
    r_uv *= k;
    radius *= k;
    float turn = ign(vpos) * 6.2831853 + gGi.w * 2.3999632;
    float3 sum = 0;
    [loop] for (int i = 0; i < 12; ++i) {
        float a = i * 2.3999632 + turn;
        float s = sqrt((i + 0.5) / 12.0);
        float2 t = uv + float2(cos(a), sin(a)) * s * r_uv * float2(1, -1);
        if (any(t != saturate(t))) continue;
        float zt = raw_depth(t);
        if (zt >= 0.99999) continue;                          // the sky: the game's own ambient covers it
        float3 v = position(t, zt) - p;
        float dd = dot(v, v);
        float c = dot(n, v) * rsqrt(dd + 1e-4);
        if (c <= 0.05) continue;
        float2 puv = gi_uv_then(world_at(t, zt));
        if (any(puv != saturate(puv))) continue;
        float3 L = scene_lin(tex2Dlod(gPrevScene, float4(puv, 0, 1.0)).rgb);
        sum += L * c * saturate(1.0 - dd / (radius * radius));
    }
    return float4(sum * (2.0 / 12.0), 1.0);
}

)hlsl" R"hlsl(// SSGI with a visibility bitmask (Therrien, Levesque, Gilet 2023): GTAO's slices, but each sample is a surface of
// kGiThick cm (from its depth back), covering an arc of the slice; the slice's half circle is 16 sectors (four float4 masks:
// ps_3_0 has no integer bits), and a sample adds its light (last frame's picture at that world point) only through sectors
// nothing nearer covered yet, each weighted by its cosine to the normal x |sin| (the slice measure). Normalised so a fully
// covered hemisphere of radiance L gives L, as ps_gi. Out: rgb linear.
static const int kGiSlices = 2;
static const int kGiSteps = 8;
static const float kGiThick = 30.0;
static const float4 kSec0 = float4(-1.4726216, -1.2762720, -1.0799225, -0.8835729);   // sector centres: -pi/2 + (k + .5) pi / 16
static const float4 kSec1 = float4(-0.6872234, -0.4908739, -0.2945243, -0.0981748);
static const float4 kSec2 = float4(0.0981748, 0.2945243, 0.4908739, 0.6872234);
static const float4 kSec3 = float4(0.8835729, 1.0799225, 1.2762720, 1.4726216);

float4 ps_ssgi(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0 {
    uv -= gHalf.y * gScreen.xy;
    float z = raw_depth(uv);
    if (z >= 0.99999) return 0;
    float3 p = position(uv, z);
    float3 n = normal_at(uv, p);
    float3 v = normalize(-p);
    float radius = gGi.x;
    float2 r_uv = radius * 0.5 * abs(gProj.xy) / p.z;
    float k = min(1.0, 0.25 / max(r_uv.x, r_uv.y));          // near the camera the disc would cover the screen
    r_uv *= k;
    radius *= k;
    float noise = ign(vpos);
    float noise_slice = frac(noise + gGi.w * 0.618034);
    float noise_step = frac(noise * 7.0 + gGi.w * 0.7548777);
    float min_step = 1.3 * max(gScreen.x, gScreen.y) * gHalf.x;
    float3 sum = 0;
    [loop] for (int s = 0; s < kGiSlices; ++s) {
        float phi = (s + noise_slice) * (3.14159265 / kGiSlices);
        float2 omega = float2(cos(phi), sin(phi));
        float3 dir = float3(omega, 0);
        float2 off_uv = omega * float2(1, -1) * r_uv;
        float3 ortho = dir - dot(dir, v) * v;
        float3 axis = normalize(cross(ortho, v));
        float3 pn = n - axis * dot(n, axis);
        float pn_len = length(pn);
        float nang = (dot(ortho, pn) >= 0 ? 1.0 : -1.0) * fast_acos(saturate(dot(pn, v) / max(pn_len, 1e-4)));
        // each side covers its own half of the slice: angles 0 .. pi/2 from the view direction toward it, 8 sectors
        // (kSec2, kSec3); weight = cos to the normal (the normal's angle mirrored for the minus side) x sin (slice measure)
        float wsum = dot(max(0, cos(kSec2 - nang)) * sin(kSec2) + max(0, cos(kSec3 - nang)) * sin(kSec3), 1.0) +
                     dot(max(0, cos(kSec2 + nang)) * sin(kSec2) + max(0, cos(kSec3 + nang)) * sin(kSec3), 1.0);
        if (wsum < 1e-4) continue;
        float3 slice = 0;
        [loop] for (int side = 0; side < 2; ++side) {
            float sgn = side == 0 ? 1.0 : -1.0;
            float4 wa = max(0, cos(kSec2 - sgn * nang)) * sin(kSec2), wb = max(0, cos(kSec3 - sgn * nang)) * sin(kSec3);
            float4 ma = 0, mb = 0;
            [loop] for (int i = 0; i < kGiSteps; ++i) {
                float t = (i + noise_step) / kGiSteps;
                t = t * t;
                float2 o = off_uv * t + normalize(off_uv + 1e-6) * min_step;
                float2 tq = uv + sgn * o;
                if (any(tq != saturate(tq))) break;
                float zt = raw_depth(tq);
                if (zt >= 0.99999) continue;                  // the sky: the game's own ambient covers it
                float3 q = position(tq, zt);
                float3 dq = q - p;
                float len = length(dq);
                if (len > radius || len < 1e-3) continue;
                float3 qb = q * (1.0 + kGiThick / length(q));  // its back: kGiThick further along its view ray
                float af = fast_acos(clamp(dot(dq / len, v), -1.0, 1.0));
                float ab = fast_acos(clamp(dot(normalize(qb - p), v), -1.0, 1.0));
                float lo = min(af, ab), hi = max(af, ab);
                float4 oa = step(lo, kSec2) * step(kSec2, hi), ob = step(lo, kSec3) * step(kSec3, hi);
                float got = dot(oa * (1 - ma), wa) + dot(ob * (1 - mb), wb);
                ma = max(ma, oa);
                mb = max(mb, ob);
                if (got <= 0) continue;
                float2 puv = gi_uv_then(world_at(tq, zt));
                if (any(puv != saturate(puv))) continue;
                slice += scene_lin(tex2Dlod(gPrevScene, float4(puv, 0, 1.0)).rgb) * got;
            }
        }
        sum += slice / wsum;
    }
    return float4(sum / kGiSlices, 1.0);
}

// the gathered light blended with last frame's result at the same world point (as ps_temporal); out: rgb, a distance (cm)
float4 ps_gi_temporal(float2 uv : TEXCOORD0) : COLOR0 {
    uv -= gHalf.y * gScreen.xy;
    float3 cur = tex2Dlod(gGiCur, float4(uv, 0, 0)).rgb;
    float z = raw_depth(uv);
    float d = distance_of(z);
    if (z >= 0.99999 || gTemporal.x >= 1.0) return float4(cur, d);
    float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, z, 1.0);
    float4 w = float4(dot(clip, gInvVP[0]), dot(clip, gInvVP[1]), dot(clip, gInvVP[2]), dot(clip, gInvVP[3]));
    w /= w.w;
    float4 pc = float4(dot(w, gPrevVP[0]), dot(w, gPrevVP[1]), dot(w, gPrevVP[2]), dot(w, gPrevVP[3]));
    float expect = abs(pc.w);
    float2 puv = float2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5);
    if (expect < 1.0 || any(puv != saturate(puv))) return float4(cur, d);
    float4 h = tex2Dlod(gHist, float4(puv, 0, 0));
    if (abs(h.a - expect) > gTemporal.y * expect) return float4(cur, d);
    float moved = length((puv - uv) * gScreen.zw);
    float weight = lerp(gTemporal.x, gTemporal.z, saturate(moved / gTemporal.w));
    return float4(lerp(h.rgb, cur, weight), d);
}

// The steadied bounce, softened over 3 x 3 taps 2 px apart on the same surface, times the surface's colour (guessed from
// how it shows now: its hue at half brightness, darker where it shows darker than half the light arriving: a dark
// material, or shade), added to the scene in linear light. Relative, so it holds at any exposure (night rooms are dim in
// the buffer and brightened by the tone map).
float4 ps_gi_apply(float2 uv : TEXCOORD0) : COLOR0 {
    float3 v = tex2Dlod(gScene, float4(uv, 0, 0)).rgb;
    float z = raw_depth(uv);
    if (z >= 0.99999) return float4(v, 1);
    float dc = distance_of(z);
    float3 sum = 0;
    float wsum = 0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            float2 t = uv + float2(x, y) * 2.0 * gScreen.xy;
            float ds = distance_of(raw_depth(t));
            float w = 1.0 / (0.001 + abs(ds - dc) / dc * 50.0);
            sum += tex2Dlod(gGiCur, float4(t, 0, 0)).rgb * w;
            wsum += w;
        }
    float3 bounce = sum / wsum * gGi.y;
    if (gGi.z > 0.5) return float4(scene_out(bounce * 0.5), 1);
    float3 lin = scene_lin(v);
    const float3 luma = float3(0.2126, 0.7152, 0.0722);
    float l = dot(lin, luma);
    float3 albedo = saturate(0.5 * lin / max(l, max(0.5 * dot(bounce, luma), 1e-4)));
    return float4(scene_out(lin + bounce * albedo), 1);
}
)hlsl"
