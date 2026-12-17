#pragma once
namespace cheeky::fg {
inline constexpr char layout_shader[] = R"shader(
Texture2D<float4> Image : register(t0);
Texture2D<float2> Motion : register(t1);
Texture2D<float> Depth : register(t2);
Texture2D<float4> Original : register(t3);
Texture2D<float4> Reference : register(t4);
RWTexture2D<float4> Result : register(u0);
RWTexture2D<float2> Vectors : register(u1);
RWTexture2D<float> Z : register(u2);
SamplerState LinearClamp : register(s0);
struct Axis {
    float start, end, workStart, floorDensity;
    float nearTransition, farTransition, densityScale, unused;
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
    if (floorDensity == 1) return distance;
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
        return (axis.workStart - compressed(axis.start - full, axis.nearTransition, axis.floorDensity)) * axis.densityScale;
    if (full > axis.end)
        return (axis.workStart + axis.end - axis.start + compressed(full - axis.end, axis.farTransition, axis.floorDensity)) * axis.densityScale;
    return (axis.workStart + full - axis.start) * axis.densityScale;
}

float inverse(float work, Axis axis) {
    float relative = work / axis.densityScale - axis.workStart;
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
// Average across the working texel footprint when making the residual input.
float4 filteredColor(float2 center, float2 footprint) {
    uint2 taps = uint2(clamp(ceil(footprint * .5), 1, 5));
    float4 sum = 0;
    [loop]
    for (uint y = 0; y < taps.y; ++y) {
        [loop]
        for (uint x = 0; x < taps.x; ++x) {
            float2 offset = ((float2(x,y) + .5) / taps - .5) * footprint;
            sum += Image.SampleLevel(LinearClamp, (center + offset) / fullSize, 0);
        }
    }
    return sum / (taps.x * taps.y);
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
    if (flags & 16) p.x = outer ? fullSize.x - .5 : crop.x + extent.x - .5;
    if (flags & 32) p.y = outer ? fullSize.y - .5 : crop.y + extent.y - .5;
    float2 uv = p / fullSize;
    float2 mv = Motion.Load(guide(uv,motionCover,motionRect)) * motionScale;
    float2 prev = p + mv * fullSize;
    float2 target = outer ? prev * size / fullSize : (prev - oldCrop) * size / extent;
    if (flags & 1) target = float2(forward(prev.x,px),forward(prev.y,py));
    uint2 dest = base + index.xy;
    Vectors[dest] = resetHistory || (flags & 48) || !all(isfinite(mv)) ? 0 :
        (clamp(target,.5,float2(size)-.5) - q) / atlasSize;
    Z[dest] = flags & 4 ? Depth.Load(guide(uv,depthCover,depthRect)) : .5;
    const bool filter = (flags & 64) && (outer || !outerSize.x) && !(flags & 49);
    const float2 footprint = (outer ? float2(fullSize) : extent) / size;
    Result[dest] = filter ? filteredColor(p, footprint)
                          : Image.SampleLevel(LinearClamp,uv,0);
}
float2 tileUV(uint2 base, uint2 size, float2 q) {
    return (base + clamp(q,.5,float2(size)-.5)) / atlasSize;
}
float3 residualColor(float3 original, float2 uv) {
    return original + (Image.SampleLevel(LinearClamp, uv, 0).rgb -
                       Reference.SampleLevel(LinearClamp, uv, 0).rgb);
}
[numthreads(8,8,1)]
void resolveEye(uint3 index : SV_DispatchThreadID) {
    if (any(index.xy >= fullSize)) return;
    float2 p = index.xy + .5;
    float2 uv = (p - crop) / extent;
    float2 q = uv * tileSize;
    float4 original = Original.Load(int3(index.xy,0));
    float weight = 1;
    if (flags & 1) {
        if (flags & 384) {
            const float2 near = p - crop;
            const float2 far = crop + extent - p;
            const float2 edge = min(near, far);
            if (any(edge < 0)) {
                Result[index.xy] = original;
                return;
            }
            if ((flags & 256) && feather > 0 &&
                cx.nearTransition + cx.farTransition + cy.nearTransition + cy.farTransition > 0) {
                // Feather at the outside of the warped band in original-eye pixels.
                const float2 nearWidth = max(1, feather * float2(cx.nearTransition, cy.nearTransition));
                const float2 farWidth = max(1, feather * float2(cx.farTransition, cy.farTransition));
                const float2 blend = min(smoothstep(0, nearWidth, near), smoothstep(0, farWidth, far));
                weight = min(blend.x, blend.y);
            } else if (flags & 128) {
                weight = smoothstep(0, 12, min(edge.x, edge.y));
            }
        }
        q = float2(forward(p.x,cx),forward(p.y,cy));
    } else if (flags & 8) {
        float2 d = min(uv,1-uv);
        weight = smoothstep(0,max(feather,.00001),min(d.x,d.y));
    }
    const bool residual = (flags & 64) != 0;
    float3 outside = original.rgb;
    if (outerSize.x) {
        float2 outerUV = tileUV(outerOrigin, outerSize, p * outerSize / fullSize);
        outside = residual ? residualColor(original.rgb, outerUV)
                           : Image.SampleLevel(LinearClamp, outerUV, 0).rgb;
    }
    float2 focusUV = tileUV(origin, tileSize, q);
    float3 inside = residual && !outerSize.x ? residualColor(original.rgb, focusUV)
                                           : Image.SampleLevel(LinearClamp, focusUV, 0).rgb;
    Result[index.xy] = float4(lerp(outside,inside,weight),original.a);
}
)shader";
}
