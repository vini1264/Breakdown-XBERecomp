#pragma once

// HLSL of the renderers' own full screen passes: blits, depth copies, clears, SDR into an HDR10 swap chain
namespace gpu {

inline constexpr const char* kBlitHlsl = R"(
cbuffer B : register(b1) { float4 uvrect; float4 opts; };
Texture2D img : register(t0);
Texture2D lut : register(t1);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvrect.xy + t * uvrect.zw;
    return o;
}
// Catmull-Rom's weight at d texels
float cr(float d) {
    d = abs(d);
    return d < 1 ? (1.5 * d - 2.5) * d * d + 1 : d < 2 ? ((-0.5 * d + 2.5) * d - 4) * d + 2 : 0;
}
// the frame into the window (opts.z -1): Catmull-Rom over the source's texels, its kernel widened by the ratio where
// the window is smaller. The render scale fits the picture's height and a widescreen window raises it until the
// width fills too, so the target is taller than the window; one bilinear tap per pixel blended neighbouring rows and
// skipped others, the picture soft
float4 resample(float2 uv) {
    float2 size;
    img.GetDimensions(size.x, size.y);
    float2 p = uv * size - 0.5;
    float2 k = max(fwidth(uv) * size, 1);  // source texels per window pixel, at least 1
    int2 lo = (int2)floor(p - 2 * k) + 1, hi = (int2)floor(p + 2 * k);
    // the source rect's texels: a cropped picture does not take in the rows cropped away
    int2 r0 = (int2)floor(uvrect.xy * size + 0.5), r1 = (int2)ceil((uvrect.xy + uvrect.zw) * size - 0.5) - 1;
    r0 = clamp(r0, 0, (int2)size - 1);
    r1 = clamp(r1, r0, (int2)size - 1);
    float4 c = 0;
    float wsum = 0;
    for (int y = lo.y; y <= hi.y; y++) {
        float wy = cr((y - p.y) / k.y);
        for (int x = lo.x; x <= hi.x; x++) {
            float w = cr((x - p.x) / k.x) * wy;
            c += w * img.Load(int3(clamp(int2(x, y), r0, r1), 0));
            wsum += w;
        }
    }
    return max(c / wsum, 0);
}
float4 psmain(O i) : SV_Target {
    float4 c = 0;
    if (opts.z < 0) {
        c = resample(i.uv);
    } else {
        int n = max((int)opts.z, 1);
        float2 px = fwidth(i.uv);
        for (int y = 0; y < n; y++)
            for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
        c /= n * n;
    }
    c.rgb *= opts.w;
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
)";

// DepthCopyConstants: the source rect in uv (x, y, width, height), then the depth's scale
inline constexpr const char* kDepthHlsl = R"(
Texture2D<float> img : register(t0);
SamplerState ps : register(s1);
cbuffer B : register(b1) { float4 uvrect; float4 k; };
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float psmain(O i) : SV_Depth { return saturate(img.SampleLevel(ps, uvrect.xy + i.uv * uvrect.zw, 0) * k.x); }
)";

inline constexpr const char* kClearHlsl = R"(
cbuffer B : register(b1) { float4 colour; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain() : SV_Target { return colour; }
)";

// the frame with the panel over it into an HDR10 swap chain as Windows shows SDR: sRGB decoded, at its SDR white
inline constexpr const char* kSdrHdr10Hlsl = R"(
cbuffer P : register(b1) { float4 p0; };
Texture2D frame : register(t0);
Texture2D ui : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
static const float3x3 k709To2020 = {0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956};
float3 to_linear(float3 c) { return lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c)); }
float3 pq(float3 nits) {
    float3 y = pow(saturate(nits / 10000), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
}
// p0.x: SDR white nits
float4 psmain(float4 pos : SV_Position) : SV_Target {
    int3 px = int3(pos.xy, 0);
    float3 f = to_linear(frame.Load(px).rgb);
    float4 u = ui.Load(px);
    float3 panel = to_linear(u.a > 0 ? u.rgb / u.a : 0);
    return float4(pq(mul(k709To2020, lerp(f, panel, u.a)) * p0.x), 1);
}
)";

}  // namespace gpu
