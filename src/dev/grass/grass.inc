// The grass blades' shaders (Grass.cpp includes them as one string). In the game, Write file puts a copy in
// nativePC\shader\grass\grass.hlsl, which is then used instead (Reload recompiles it).
R"hlsl(// grass.hlsl: dmc4_hook Grass (Vibed\Grass\README.md). Blades from SE-format grass files (rGrass, Vibed\RE\grass_se.md),
// 8 vertices each (vert_no 0-7: 4 rows of 2, root to tip; drawn as instances of an 8-vertex template, the blade's own
// values per instance), drawn into the main scene after its opaque passes.
//
// The blade: a ribbon of 3 segments along an arc of its height's length, bent by its own lean, the wind (a travelling
// gust wave along the wind plus a flutter) and the characters walking through it (players and enemies, pushed away
// from each within a radius), tapering to a point. Its colour is the lit ground under its root, read from a copy of the
// scene taken just before (so the stage's own lighting, shadows, fog and light sets carry over), pulled toward the
// grass's own hue at the ground's brightness (worn, pale ground under a blade made it straw-coloured), darker at the
// root and lighter toward the tip; a root off screen takes the nearest ground on screen, one hidden behind something
// nearer the brightness of what hides it in the grass's hue (at most the file's grass colour).

float4 gViewProj[4] : register(c0);     // the game's gXfViewProj as it uploads it: clip = (dot(p, c0), ..., dot(p, c3))
float4 gEye         : register(c4);     // xyz the camera (cm), w time (s)
float4 gWind        : register(c5);     // x, y = the wind's way on the ground (game x, z), z = strength (rad), w = power scale
float4 gWindWave    : register(c6);     // x wavelength (cm), y speed (cm/s), z flutter (rad), w flutter rate (rad/s)
float4 gFade        : register(c7);     // x fade begin, y fade end (cm), z height scale, w width scale
float4 gPushCount   : register(c8);     // x the characters in gPush
float4 gPixel       : register(c9);     // x a pixel's size at clip w 1, y the narrowest a blade's root may be (pixels)
float4 gClusterLow  : register(c10);    // the drawn cluster's box: xyz its low corner (cm)
float4 gClusterSize : register(c11);    // xyz its size (cm): the records' roots are quantised in it
float4 gPushParam   : register(c12);    // x strength (rad), y height range (cm), z most bend (rad), w lean scale
float4 gColorDark   : register(c13);    // the file's grass colour: dark + range x color_blend (sRGB)
float4 gColorRange  : register(c14);
float4 gScreen      : register(c15);    // x, y half a texel of the scene copy
float4 gPush[16]    : register(c16);    // xyz a character's feet (cm), w radius
float4 gPress       : register(c32);    // the press map: xy its low corner (game x, z cm), z 1 / its size (cm), w 1 = on
float4 gPressParam  : register(c33);    // x the bend at full press (rad), y how far above / below its height a blade feels it (cm)
sampler2D sPress    : register(s0);     // vertex texture 0: rg the way it was pushed (game x, z), b its height (cm), a how flat
sampler2D sCut      : register(s1);     // vertex texture 1: b the cut's height (cm), a how much of the blade is gone
// (gPress.w: either map is on; gPressParam z: the cut map is on, w: the press map is on)

struct VsIn {
    float4 q      : POSITION0;          // SHORT4: the root in the cluster's box (-32768..32767), height x 100 (cm)
    float4 a      : TEXCOORD0;          // UBYTE4: facing (low, high byte of a 16-bit angle), lean (pi / 255), width x 20
    float4 vno    : TEXCOORD1;          // vert_no (UBYTE4)
    float4 b      : TEXCOORD2;          // UBYTE4: color_blend, power, lightmap, ambient_occlusion (x 255)
};

struct VsOut {
    float4 pos    : POSITION;
    float2 zw     : TEXCOORD2;          // clip z, w (the depth pass: z / w per pixel)
    float4 root   : TEXCOORD0;          // xy the root's place in the scene copy, z its distance ahead (clip w), w t (0 root, 1 tip)
    float4 colour : TEXCOORD1;          // rgb the file's colour, a color_blend
};

float4 clip_of(float3 p) {
    const float4 p4 = float4(p, 1.0);
    return float4(dot(p4, gViewProj[0]), dot(p4, gViewProj[1]), dot(p4, gViewProj[2]), dot(p4, gViewProj[3]));
}

VsOut vs_grass(VsIn i) {
    VsOut o;
    // the compact record (Vibed\Grass\README.md "Compact blade format")
    const float3 root = gClusterLow.xyz + (i.q.xyz + 32768.0) * (1.0 / 65535.0) * gClusterSize.xyz;
    const float height = i.q.w * 0.01;
    float2 face;
    sincos((i.a.x + 256.0 * i.a.y) * (6.2831853 / 65536.0), face.y, face.x);
    const float lean = i.a.z * (3.1415927 / 255.0);
    const float width = i.a.w * 0.05;
    const float blend = i.b.x * (1.0 / 255.0);
    const float power = i.b.y * (1.0 / 255.0);
    const float v = floor(i.vno.x + 0.5);
    const float row = floor(v * 0.5);
    const float side = v - 2.0 * row;                       // 0 left, 1 right
    const float t = row / 3.0;

    const float dist = distance(root, gEye.xyz);
    const float fade = saturate((dist - gFade.x) / max(gFade.y - gFade.x, 1.0));
    // the press / cut maps' texel under the root
    const float2 puv = (root.xz - gPress.xy) * gPress.z;
    const bool in_map = gPress.w > 0.5 && all(puv > 0.0) && all(puv < 1.0);
    float cut = 0.0;
    if (in_map && gPressParam.z > 0.5) {
        const float4 cm = tex2Dlod(sCut, float4(puv, 0.0, 0.0));
        if (abs(root.y - cm.b) < gPressParam.y) cut = saturate(cm.a);
    }
    const float h = height * gFade.z * (1.0 - fade * fade);
    // wider far away, and never under gPixel.y pixels at the root: thinner blades fall between pixels and shimmer
    const float4 rc = clip_of(root);
    const float w = max(width * gFade.w * (1.0 + 1.5 * fade), gPixel.x * gPixel.y * max(rc.w, 1.0));

    float2 bend = face * (lean * gPushParam.w);
    // wind: a gust wave travelling along the wind, and a faster flutter of its own
    const float2 wdir = gWind.xy;
    const float phase = (dot(root.xz, wdir) - gEye.w * gWindWave.y) * (6.2831853 / max(gWindWave.x, 1.0));
    const float gust = 0.5 + 0.5 * sin(phase) * sin(phase * 0.37 + 1.3);
    const float seed = frac(root.x * 0.0137 + root.z * 0.0291);
    const float flutter = sin(gEye.w * gWindWave.w + seed * 40.0) * gWindWave.z;
    bend += wdir * (gWind.z * lerp(1.0, power, gWind.w) * (0.25 + 0.75 * gust)) + face * flutter;
    // the characters: pushed away from their feet
    [loop] for (int k = 0; k < 16; ++k) {
        if (k >= gPushCount.x) break;
        const float3 d = root - gPush[k].xyz;
        const float r = length(d.xz);
        if (r < gPush[k].w && abs(d.y) < gPushParam.y) {
            const float s = 1.0 - r / gPush[k].w;
            bend += d.xz / max(r, 1.0) * (gPushParam.x * s * s);
        }
    }
    // the press map: where feet, attacks and landings pressed it, standing up again over time
    if (in_map && gPressParam.w > 0.5) {
        const float4 pr = tex2Dlod(sPress, float4(puv, 0.0, 0.0));
        if (pr.a > 0.01 && abs(root.y - pr.b) < gPressParam.y) {
            const float l = length(pr.rg);
            bend += (l > 1e-3 ? pr.rg / l : face) * (pr.a * gPressParam.x);
        }
    }
    // a cut blade stands up (a little of its lean, wind and press left) and sinks into the ground by its cut share of
    // its height (the user's idea, 2026-12-01): its own shape and tip, only shorter above the ground, which hides the
    // rest. (Scaled down, or drawn to a blunt top, it read as pressed, not cut.)
    bend *= 1.0 - 0.85 * cut;
    float a = length(bend);
    const float2 bdir = a > 1e-4 ? bend / a : face;
    a = min(a, gPushParam.z);
    // an arc of length h bent by a in all: along = h (1 - cos(a t)) / a, up = h sin(a t) / a
    float along, up;
    if (a < 1e-3) {
        along = 0.5 * a * t * t * h;
        up = t * h;
    } else {
        along = h * (1.0 - cos(a * t)) / a;
        up = h * sin(a * t) / a;
    }
    up -= cut * h;   // sunk
    const float3 centre = root + float3(bdir.x * along, up, bdir.y * along);
    const float2 across = float2(-face.y, face.x);
    const float half_w = 0.5 * w * (1.0 - t);
    const float3 p = centre + float3(across.x, 0.0, across.y) * ((side * 2.0 - 1.0) * half_w);
    o.pos = clip_of(p);
    o.zw = o.pos.zw;
    if (h <= 0.01) o.pos = float4(0.0, 0.0, -1.0, 1.0);      // faded out: behind the near plane
    o.zw = o.pos.zw;

    const float2 ndc = rc.xy / max(rc.w, 1e-3);
    o.root = float4(ndc * float2(0.5, -0.5) + 0.5 + gScreen.xy, rc.w, t);
    o.colour = float4(gColorDark.rgb + gColorRange.rgb * blend, blend);
    return o;
}

sampler2D sScene : register(s0);         // the scene before the grass
sampler2D sDepth : register(s1);         // the frame's depth texture (sRender +0x1700C, packed: Vibed\RE\depth_texture.md)

float4 gDepthParam : register(c0);       // x P33, y P43, z P34 (the projection), w how much nearer counts as hidden (cm)
float4 gShade      : register(c1);       // x root, y tip brightness, z the file colour's brightness, w variation
float4 gTip        : register(c2);       // rgb a tint toward the tip, a its strength
float4 gGrassHue   : register(c3);       // rgb the grass's hue at brightness 1, a how far the ground is pulled toward it

float4 ps_grass(VsOut i) : COLOR {
    // the ground under the root; a root off screen takes the nearest ground on it (the screen's edge), a root hidden
    // behind something nearer the file's colour (scaled as the scene buffer holds colours: half of what shows)
    // (four filtered taps 1.5 texels around the root: one texel flickered as the root crossed pixels)
    const float2 uv = clamp(i.root.xy, gScreen.xy, 1.0 - gScreen.xy);
    const float2 o = gScreen.xy * 3.0;
    float3 ground = 0.25 * (tex2Dlod(sScene, float4(uv + float2(-o.x, -o.y), 0.0, 0.0)).rgb +
                            tex2Dlod(sScene, float4(uv + float2(o.x, -o.y), 0.0, 0.0)).rgb +
                            tex2Dlod(sScene, float4(uv + float2(-o.x, o.y), 0.0, 0.0)).rgb +
                            tex2Dlod(sScene, float4(uv + float2(o.x, o.y), 0.0, 0.0)).rgb);
    if (all(i.root.xy == uv)) {
        const float4 d = tex2Dlod(sDepth, float4(uv, 0.0, 0.0));
        const float z = dot(d.rga, float3(0.00389099144, 1.51991853e-5, 0.99609381));
        const float scene = abs(gDepthParam.y / (z * gDepthParam.z - gDepthParam.x));
        if (z < 0.99999 && scene < i.root.z - gDepthParam.w) {
            // hidden: the brightness of what hides it, in the grass's hue, never brighter than the file's colour (the
            // file's colour alone glowed against the dark ground at night, room 309); no scene copy: the file's colour
            const float3 file = i.colour.rgb * gShade.z;
            ground = gDepthParam.w < -1e8 ? file : min(file, dot(ground, float3(0.2126, 0.7152, 0.0722)) * gGrassHue.rgb);
        }
    }
    ground = lerp(ground, dot(ground, float3(0.2126, 0.7152, 0.0722)) * gGrassHue.rgb, gGrassHue.a);
    const float t = i.root.w;
    float3 c = ground * lerp(gShade.x, gShade.y, t);
    c *= 1.0 + gShade.w * (i.colour.a - 0.5);
    c = lerp(c, c * gTip.rgb, gTip.a * t * t);
    return float4(c, 1.0);
}
// The blades into the frame's depth texture (Grass.cpp draw_depth), packed as tXfMaterialZPass packs it
// (Vibed\RE\depth_texture.md): z = clip z / w; a = the top byte, r the next, g the rest; blue 0 (no object ID). A blade
// pixel behind the scene's depth (s1: a copy of the depth texture) is dropped: the scene's own depth buffer is MSAA and
// can't be bound with the texture, so the test is done here.
sampler2D sSceneDepth : register(s1);
float4 gDepthTexel : register(c4);       // xy 1 / the depth texture's size

float4 ps_grass_depth(VsOut i, float2 vpos : VPOS) : COLOR {
    const float z = saturate(i.zw.x / i.zw.y);
    const float4 d = tex2Dlod(sSceneDepth, float4((vpos + 0.5) * gDepthTexel.xy, 0.0, 0.0));
    const float scene = dot(d.rga, float3(0.00389099144, 1.51991853e-5, 0.99609381));
    clip(scene - z);
    const float z1 = z * 256.0;
    const float z2 = frac(z1) * 256.0;
    return float4(floor(z2) / 255.0, frac(z2), 0.0, floor(z1) / 255.0);
}

// ---- the press map (Grass.cpp update_press): rg the way the grass was pushed (game x, z), b the press's height (cm),
// a how flat (0..1) ----

struct PressIn {
    float2 pos : POSITION0;             // clip
    float2 w   : TEXCOORD0;             // game x, z (cm); the decay pass: uv
    float4 seg : TEXCOORD1;             // the splat's segment: a.x, a.z, b.x, b.z
    float4 p1  : TEXCOORD2;             // radius, strength, radial share, height
    float4 p2  : TEXCOORD3;             // its way (x, z), ring radius (0 = a disc), ring width
};
struct PressOut {
    float4 pos : POSITION;
    float2 w   : TEXCOORD0;
    float4 seg : TEXCOORD1;
    float4 p1  : TEXCOORD2;
    float4 p2  : TEXCOORD3;
};

PressOut vs_press(PressIn i) {
    PressOut o;
    o.pos = float4(i.pos, 0.0, 1.0);
    o.w = i.w;
    o.seg = i.seg;
    o.p1 = i.p1;
    o.p2 = i.p2;
    return o;
}

sampler2D sPressOld : register(s0);
float4 gPressShift : register(c0);       // xy the shift (uv), z how much of the flatness stays

float4 ps_press_decay(PressOut i) : COLOR {
    const float2 uv = i.w + gPressShift.xy;
    if (any(uv < 0.0) || any(uv > 1.0)) return 0.0;
    const float4 v = tex2Dlod(sPressOld, float4(uv, 0.0, 0.0));
    return float4(v.rgb, v.a * gPressShift.z);
}

float4 ps_press_splat(PressOut i) : COLOR {
    const float2 a = i.seg.xy, ab = i.seg.zw - i.seg.xy;
    const float t = saturate(dot(i.w - a, ab) / max(dot(ab, ab), 1e-3));
    const float2 d = i.w - (a + ab * t);
    const float dist = length(d);
    float f = i.p2.z > 0.0 ? saturate(1.0 - abs(dist - i.p2.z) / max(i.p2.w, 1.0)) : saturate(1.0 - dist / max(i.p1.x, 1.0));
    f = f * f * i.p1.y;
    clip(f - 0.002);
    const float2 radial = dist > 1e-3 ? d / dist : 0.0;
    float2 way = radial * i.p1.z + i.p2.xy * (1.0 - i.p1.z);
    const float l = length(way);
    way = l > 1e-3 ? way / l : radial;
    return float4(way, i.p1.w, f);
}
)hlsl"
