R"hlsl(// decals.hlsl: dmc4_hook's marks on the drawn floor and walls (Decals.cpp)
sampler2D gDepth   : register(s0);   // the frame's depth texture: clip z / w in A, R, G; B the model's object ID
sampler2D gPicture : register(s1);
sampler2D gTakes   : register(s2);   // by object ID: 1 = a mark may lie on it
float4 gInvVP[4]   : register(c0);   // clip -> world, rows
float4 gScreen     : register(c4);   // 1 / width, 1 / height
float4 gSide       : register(c5);   // the box's axes over its half sizes; w = the axis . its middle
float4 gUp         : register(c6);
float4 gOut        : register(c7);
float4 gUv         : register(c8);   // u0, v0, u1 - u0, v1 - v0
float4 gColour     : register(c9);   // rgb the surface is multiplied by, a the opacity
float4 gNormal     : register(c10);  // out of the surface; w = the only object ID (/ 255) it lies on, -1 = the stage's
float4 gEye        : register(c11);

void vs_decal(float4 pos : POSITION, out float4 place : POSITION) { place = pos; }

float4 ps_decal(float2 vpos : VPOS) : COLOR0 {
    float2 uv = (vpos + 0.5) * gScreen.xy;
    float4 d = tex2Dlod(gDepth, float4(uv, 0, 0));
    float4 seen = float4(uv * float2(2, -2) + float2(-1, 1), dot(d.rga, float3(0.00389099144, 1.51991853e-005, 0.99609381)), 1);
    float4 p = float4(dot(seen, gInvVP[0]), dot(seen, gInvVP[1]), dot(seen, gInvVP[2]), dot(seen, gInvVP[3]));
    float3 world = p.xyz / p.w;
    float3 flat_out = normalize(cross(ddx(world), ddy(world)));
    float3 box = float3(dot(world, gSide.xyz) - gSide.w, dot(world, gUp.xyz) - gUp.w, dot(world, gOut.xyz) - gOut.w);
    clip(1 - abs(box));
    float a = tex2D(gPicture, gUv.xy + (float2(box.x, -box.y) * 0.5 + 0.5) * gUv.zw).a;
    a *= gColour.a * saturate((1 - abs(box.z)) * 3);
    if (gNormal.w < 0) {
        a *= smoothstep(0.35, 0.65, abs(dot(flat_out, gNormal.xyz)));            // not down the front of a step
        a *= tex2Dlod(gTakes, float4(d.b * (255.0 / 256.0) + 0.5 / 256.0, 0.5, 0, 0)).r;
    } else {
        flat_out *= dot(flat_out, gEye.xyz - world) < 0 ? -1 : 1;
        a *= smoothstep(0.0, 0.35, dot(flat_out, gNormal.xyz));                  // round a body, not through to its back
        a *= abs(d.b - gNormal.w) < 0.5 / 255.0;
    }
    clip(a - 0.004);
    return float4(lerp(1, gColour.rgb, a) * 0.5, 1);                             // (the blend doubles it)
}
)hlsl"
