#pragma once
namespace cheeky::fg {
inline constexpr char layout_shader[] = R"shader(
Texture2D<float4> Image : register(t0);
Texture2D<float2> Motion : register(t1);
Texture2D<float> Depth : register(t2);
Texture2D<float4> Original : register(t3);
RWTexture2D<float4> Result : register(u0);
RWTexture2D<float2> Vectors : register(u1);
RWTexture2D<float> Z : register(u2);
SamplerState LinearClamp : register(s0);
struct Axis {
    float start, end, workStart, floorDensity;
    float nearTransition, farTransition, unused0, unused1;
};
cbuffer Frame : register(b0) {
    uint2 fullSize, atlasSize;
    uint2 origin, tileSize;
    uint2 outerOrigin, outerSize;
    float2 crop, extent;
    float2 oldCrop, motionScale;
    uint4 motionRect, depthRect;
    float4 motionCover, depthCover;
    uint flags, resetHistory;
    float feather, padding;
    Axis cx, cy, px, py;
};
// Integral of a density that starts at 1 and falls to floorDensity
// through a smoothstep, then stays constant through the periphery.
float compressed(float distance, float transition, float floorDensity) {
    if (distance >= transition)
        return floorDensity * distance + (1 - floorDensity) * 0.5 * transition;
    float t = distance / transition;
    return floorDensity * distance + (1 - floorDensity) * distance * (1 - t * t * (1 - 0.5 * t));
}

float expanded(float distance, float transition, float floorDensity) {
    float threshold = (1 + floorDensity) * 0.5 * transition;
    if (distance >= threshold)
        return transition + (distance - threshold) / floorDensity;
    float low = 0;
    float high = transition;
    [loop]
    for (uint step = 0; step < 13; ++step) {
        float mid = (low + high) * 0.5;
        if (compressed(mid, transition, floorDensity) < distance)
            low = mid;
        else
            high = mid;
    }
    return (low + high) * 0.5;
}

float forward(float full, Axis axis) {
    if (full < axis.start)
        return axis.workStart - compressed(axis.start - full, axis.nearTransition, axis.floorDensity);
    if (full > axis.end)
        return axis.workStart + axis.end - axis.start + compressed(full - axis.end, axis.farTransition, axis.floorDensity);
    return axis.workStart + full - axis.start;
}

float inverse(float work, Axis axis) {
    float relative = work - axis.workStart;
    float core = axis.end - axis.start;
    if (relative < 0)
        return axis.start - expanded(-relative, axis.nearTransition, axis.floorDensity);
    if (relative > core)
        return axis.end + expanded(relative - core, axis.farTransition, axis.floorDensity);
    return axis.start + relative;
}


int3 guide(float2 uv, float4 cover, uint4 rect) {
    float2 local = saturate((uv - cover.xy) / max(cover.zw, 1e-7));
    return int3(rect.xy + min(uint2(local * rect.zw), rect.zw - 1), 0);
}
[numthreads(8,8,1)]
void packEye(uint3 index : SV_DispatchThreadID) {
    bool outer = flags & 2;
    uint2 size = outer ? outerSize : tileSize;
    uint2 base = outer ? outerOrigin : origin;
    if (any(index.xy >= size)) return;
    float2 q = index.xy + .5;
    float2 p = outer ? q * fullSize / size : crop + q * extent / size;
    if (flags & 1) p = float2(inverse(q.x,cx), inverse(q.y,cy));
    if (flags & 16) p.x = fullSize.x - .5;
    if (flags & 32) p.y = fullSize.y - .5;
    float2 uv = p / fullSize;
    float2 mv = Motion.Load(guide(uv,motionCover,motionRect)) * motionScale;
    float2 prev = p + mv * fullSize;
    float2 target = outer ? prev * size / fullSize : (prev - oldCrop) * size / extent;
    if (flags & 1) target = float2(forward(prev.x,px),forward(prev.y,py));
    uint2 dest = base + index.xy;
    Vectors[dest] = resetHistory || !all(isfinite(mv)) ? 0 :
        (clamp(target,.5,float2(size)-.5) - q) / atlasSize;
    Z[dest] = flags & 4 ? Depth.Load(guide(uv,depthCover,depthRect)) : .5;
    Result[dest] = Image.SampleLevel(LinearClamp,uv,0);
}
float4 sampleTile(uint2 base, uint2 size, float2 q) {
    return Image.SampleLevel(LinearClamp,(base + clamp(q,.5,float2(size)-.5))/atlasSize,0);
}
[numthreads(8,8,1)]
void resolveEye(uint3 index : SV_DispatchThreadID) {
    if (any(index.xy >= fullSize)) return;
    float2 p = index.xy + .5;
    float2 uv = (p - crop) / extent;
    float2 q = uv * tileSize;
    float weight = 1;
    if (flags & 1) q = float2(forward(p.x,cx),forward(p.y,cy));
    else if (flags & 8) {
        float2 d = min(uv,1-uv);
        weight = smoothstep(0,max(feather,.00001),min(d.x,d.y));
    }
    float4 original = Original.Load(int3(index.xy,0));
    float4 outside = original;
    if (outerSize.x) outside = sampleTile(outerOrigin,outerSize,p * outerSize / fullSize);
    Result[index.xy] = float4(lerp(outside.rgb,sampleTile(origin,tileSize,q).rgb,weight),original.a);
}
)shader";
}
