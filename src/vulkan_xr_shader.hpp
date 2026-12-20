#pragma once

// Image-space optical flow for a Vulkan session. Offsets are in normalized
// eye coordinates, the same domain used by the Vulkan NR guide remapper.
inline constexpr char vulkan_xr_flow_source[] = R"(
Texture2D<float4> fromImage : register(t0);
Texture2D<float4> toImage : register(t1);
RWTexture2D<float2> vectors : register(u0);
cbuffer FlowParams : register(b0) {
    uint2 size;
    uint2 grid;
    uint quality;
    uint enabled;
    uint2 pad;
};

float luma(Texture2D<float4> image, int2 p) {
    float3 c = max(image.Load(int3(clamp(p, 0, int2(size) - 1), 0)).rgb, 0);
    return dot(c / (1 + c), float3(.2126, .7152, .0722));
}
float error_at(int2 p, int2 offset, int tap) {
    float error = abs(luma(fromImage, p) - luma(toImage, p + offset));
    [unroll] for (int i = 0; i < 4; ++i) {
        int2 d = int2(i < 2 ? (2*i-1)*tap : 0, i >= 2 ? (2*(i-2)-1)*tap : 0);
        error += abs(luma(fromImage, p + d) - luma(toImage, p + d + offset));
    }
    return error + .00015 * dot(abs(offset), int2(1,1));
}
[numthreads(8,8,1)]
void XrFlow(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    if (!enabled) { vectors[id.xy] = 0; return; }
    const int2 p = int2((float2(id.xy) + .5) * size / grid);
    const int tap = max(1, int(min(size.x / grid.x, size.y / grid.y) / 4));
    int2 best = 0;
    float score = error_at(p, best, tap);
    int start = quality == 0 ? 16 : quality == 1 ? 8 : 4;
    [loop] for (int step = start; step > 0; step /= 2) {
        const int2 base = best;
        [unroll] for (int y = -1; y <= 1; ++y) {
            [unroll] for (int x = -1; x <= 1; ++x) {
                if ((x != 0 || y != 0) && (quality < 2 || x == 0 || y == 0)) {
                    int2 candidate = base + int2(x, y) * step;
                    if (all(p + candidate >= 0) && all(p + candidate < int2(size))) {
                        float cost = error_at(p, candidate, tap);
                        if (cost < score) { score = cost; best = candidate; }
                    }
                }
            }
        }
    }
    vectors[id.xy] = float2(best) / size;
}
)";

inline constexpr char vulkan_xr_interpolation_source[] = R"(
Texture2D<float4> previousImage : register(t0);
Texture2D<float4> currentImage : register(t1);
Texture2D<float2> focusForward : register(t2);
Texture2D<float2> focusBackward : register(t3);
Texture2D<float2> wideForward : register(t4);
Texture2D<float2> wideBackward : register(t5);
RWTexture2D<float4> outputImage : register(u0);
cbuffer BlendParams : register(b0) {
    uint2 size;
    float phase;
    float feather;
    float2 center;
    float2 fovea;
    uint foveated;
    uint centerMethod;
    uint wideMethod;
    uint pad;
};

float2 read_motion(Texture2D<float2> flow, float2 uv) {
    uint2 dim;
    flow.GetDimensions(dim.x,dim.y);
    const float2 pos = clamp(uv * dim - .5, 0, float2(dim) - 1);
    const int2 p = int2(pos), q = min(p + 1, int2(dim) - 1);
    const float2 f = frac(pos);
    return lerp(lerp(flow.Load(int3(p,0)), flow.Load(int3(q.x,p.y,0)), f.x),
                lerp(flow.Load(int3(p.x,q.y,0)), flow.Load(int3(q,0)), f.x), f.y);
}
float4 read_color(Texture2D<float4> source, float2 uv) {
    const float2 pos = clamp(uv * size - .5, 0, float2(size) - 1);
    const int2 p = int2(pos), q = min(p + 1, int2(size) - 1);
    const float2 f = frac(pos);
    return lerp(lerp(source.Load(int3(p,0)), source.Load(int3(q.x,p.y,0)), f.x),
                lerp(source.Load(int3(p.x,q.y,0)), source.Load(int3(q,0)), f.x), f.y);
}
float4 interpolate_region(float2 uv, Texture2D<float2> forward, Texture2D<float2> backward, uint method) {
    if (method == 13) return read_color(previousImage, uv);
    float2 a = uv - phase * read_motion(forward, uv);
    float2 b = uv - (1 - phase) * read_motion(backward, uv);
    if (method == 5) return read_color(currentImage, b);
    float4 oldPixel = read_color(previousImage, a);
    float4 newPixel = read_color(currentImage, b);
    if (method == 6) return lerp(oldPixel, newPixel, phase);
    // Flow that maps back onto itself is more reliable at disocclusions.
    float2 oldFlow = read_motion(forward, method == 8 ? uv : a);
    float2 newFlow = read_motion(backward, method == 8 ? uv : b);
    float oldError = length(size * (oldFlow + read_motion(backward, a + oldFlow)));
    float newError = length(size * (newFlow + read_motion(forward, b + newFlow)));
    float oldWeight = (1-phase) / (1 + oldError);
    float newWeight = phase / (1 + newError);
    return (oldPixel * oldWeight + newPixel * newWeight) / (oldWeight + newWeight);
}
[numthreads(8,8,1)]
void XrInterpolate(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= size)) return;
    float2 uv = (float2(id.xy) + .5) / size;
    float2 edge = fovea * .5 - abs(uv - center);
    float distance = min(edge.x, edge.y);
    float weight = !foveated ? 1 : feather > 0 ? saturate(distance / feather) : distance >= 0;
    float4 color = 0;
    if (weight > 0) color += weight * interpolate_region(uv, focusForward, focusBackward, centerMethod);
    if (weight < 1) color += (1 - weight) * interpolate_region(uv, wideForward, wideBackward, wideMethod);
    outputImage[id.xy] = color;
}
)";
