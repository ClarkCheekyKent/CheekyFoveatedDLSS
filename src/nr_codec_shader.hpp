#pragma once
#include <cstdint>
#include "../shared/nr_warp.hpp"
namespace cheeky::foveated_dlss {
struct CodecConstants {
        std::uint32_t size[2];
        std::uint32_t source_size[2];
        std::uint32_t source_base[2];
        std::uint32_t proxy_size[2];
        float paper_white_scale;
        float transfer_strength;
        float color_strength;
        std::uint32_t hdr_mode;
        std::uint32_t region_base[2];
        std::uint32_t region_size[2];
        float foveation_width;
        float foveation_height;
        float foveation_roundness;
        float foveation_feather;
        std::uint32_t show_alignment_border;
        std::uint32_t mask_count, padding[2];
        float mask_bounds[4][4];
    };
    static_assert(sizeof(CodecConstants) == 40U * sizeof(std::uint32_t));
struct D3DCodecConstants {
    CodecConstants codec{};
    NrWarpAxis x{}, y{};
};
static_assert(sizeof(D3DCodecConstants) == 56U * sizeof(std::uint32_t));
inline constexpr char nr_codec_shader[] = R"(
Texture2D<float4> Source0 : register(t0);
Texture2D<float4> Source1 : register(t1);
Texture2D<float4> Source2 : register(t2);
#ifndef __spirv__
Texture2D<float4> GameExposure : register(t3);
Texture2D<float4> HdrWorkingColor : register(t4);
RWTexture2D<float4> OutHdrWorkingColor : register(u2);
#endif
RWTexture2D<float4> Output0 : register(u0);
RWTexture2D<float4> Output1 : register(u1);

cbuffer CodecConstants : register(b0) {
    uint2 Size;
    uint2 SourceSize;
    uint2 SourceBase;
    uint2 ProxySize;
    float PaperWhiteScale;
    float TransferStrength;
    float ColorStrength;
    uint HdrMode;
    uint2 RegionBase;
    uint2 RegionSize;
    float FoveationWidth;
    float FoveationHeight;
    float FoveationRoundness;
    float FoveationFeather;
    uint ShowAlignmentBorder;
    uint MaskCount;
    float ExposureWhiteMultiplier;
    uint LayoutFlags;
    float4 MaskBounds[4];
#ifndef __spirv__
    Axis WarpX, WarpY;
#endif
};

float FoveationShapeDistance(float2 pixel) {
    if (MaskCount != 0) {
        const float2 uv = (pixel - float2(RegionBase) + 0.5) / max(float2(RegionSize), 1.0);
        float distance = 1e10;
        [unroll] for (uint i = 0; i < 4; ++i) if (i < MaskCount) {
            const float4 b = MaskBounds[i];
            const float2 p = abs(2.0 * uv - b.xy - b.zw) / max(b.zw - b.xy, 0.0001);
            distance = min(distance, lerp(max(p.x, p.y), length(p), saturate(FoveationRoundness)));
        }
        return distance;
    }
    const float2 centered =
        (pixel - float2(RegionBase) + 0.5) /
        (0.5 * max(float2(RegionSize), 1.0)) - 1.0;
    const float2 scaled = abs(centered);
    return lerp(
        max(scaled.x, scaled.y),
        length(scaled),
        saturate(FoveationRoundness)
    );
}

// Match the exposure normalization used by the SR alignment border. The
// codec must work in the game's exposed space and restore its storage scale.
float CodecWhite() {
    float white = PaperWhiteScale;
#ifndef __spirv__
    if (ExposureWhiteMultiplier > 0.0) {
        const float exposure = GameExposure.Load(int3(0, 0, 0)).r;
        if (isfinite(exposure) && exposure > 0.0)
            white *= clamp(ExposureWhiteMultiplier / exposure, 0.0001, 1024.0);
    }
#endif
    return max(white, 0.0001);
}

float Luminance(float3 color) {
    return dot(color, float3(0.2126, 0.7152, 0.0722));
}

float SrgbEncodeChannel(float value) {
    value = saturate(value);
    return value <= 0.0031308
        ? 12.92 * value
        : 1.055 * pow(value, 1.0 / 2.4) - 0.055;
}

float3 SrgbEncode(float3 color) {
    return float3(
        SrgbEncodeChannel(color.r),
        SrgbEncodeChannel(color.g),
        SrgbEncodeChannel(color.b)
    );
}

float SrgbDecodeChannel(float value) {
    value = saturate(value);
    return value <= 0.04045
        ? value / 12.92
        : pow((value + 0.055) / 1.055, 2.4);
}

float3 SrgbDecode(float3 color) {
    return float3(
        SrgbDecodeChannel(color.r),
        SrgbDecodeChannel(color.g),
        SrgbDecodeChannel(color.b)
    );
}

float4 LoadSource0Bilinear(float2 position, uint2 origin, uint2 dimensions) {
    const float2 base = floor(position);
    const float2 fraction = position - base;
    const int2 minimum = int2(origin);
    const int2 maximum = minimum + int2(dimensions) - 1;
    const int2 p00 = clamp(int2(base), minimum, maximum);
    const int2 p10 = clamp(int2(base) + int2(1, 0), minimum, maximum);
    const int2 p01 = clamp(int2(base) + int2(0, 1), minimum, maximum);
    const int2 p11 = clamp(int2(base) + int2(1, 1), minimum, maximum);
    return lerp(
        lerp(Source0.Load(int3(p00, 0)), Source0.Load(int3(p10, 0)), fraction.x),
        lerp(Source0.Load(int3(p01, 0)), Source0.Load(int3(p11, 0)), fraction.x),
        fraction.y
    );
}

float4 LoadSource1Bilinear(float2 position, uint2 dimensions) {
    const float2 base = floor(position);
    const float2 fraction = position - base;
    const int2 maximum = int2(dimensions) - 1;
    const int2 p00 = clamp(int2(base), int2(0, 0), maximum);
    const int2 p10 = clamp(int2(base) + int2(1, 0), int2(0, 0), maximum);
    const int2 p01 = clamp(int2(base) + int2(0, 1), int2(0, 0), maximum);
    const int2 p11 = clamp(int2(base) + int2(1, 1), int2(0, 0), maximum);
    return lerp(
        lerp(Source1.Load(int3(p00, 0)), Source1.Load(int3(p10, 0)), fraction.x),
        lerp(Source1.Load(int3(p01, 0)), Source1.Load(int3(p11, 0)), fraction.x),
        fraction.y
    );
}

float4 LoadSource2Bilinear(float2 position, uint2 dimensions) {
    const float2 base = floor(position);
    const float2 fraction = position - base;
    const int2 maximum = int2(dimensions) - 1;
    const int2 p00 = clamp(int2(base), int2(0, 0), maximum);
    const int2 p10 = clamp(int2(base) + int2(1, 0), int2(0, 0), maximum);
    const int2 p01 = clamp(int2(base) + int2(0, 1), int2(0, 0), maximum);
    const int2 p11 = clamp(int2(base) + int2(1, 1), int2(0, 0), maximum);
    return lerp(
        lerp(Source2.Load(int3(p00, 0)), Source2.Load(int3(p10, 0)), fraction.x),
        lerp(Source2.Load(int3(p01, 0)), Source2.Load(int3(p11, 0)), fraction.x),
        fraction.y
    );
}

#ifndef __spirv__
float3 LoadHdrWorkingColor(float2 position) {
    const int2 first = int2(floor(position));
    const float2 fraction = frac(position);
    const int2 high = int2(ProxySize) - 1;
    const float3 a = HdrWorkingColor.Load(int3(clamp(first, 0, high), 0)).rgb;
    const float3 b = HdrWorkingColor.Load(int3(clamp(first + int2(1, 0), 0, high), 0)).rgb;
    const float3 c = HdrWorkingColor.Load(int3(clamp(first + int2(0, 1), 0, high), 0)).rgb;
    const float3 d = HdrWorkingColor.Load(int3(clamp(first + 1, 0, high), 0)).rgb;
    return lerp(lerp(a, b, fraction.x), lerp(c, d, fraction.x), fraction.y);
}
#endif

float3 UpgradeToneMap(float3 original, float3 proxy, float3 neural) {
    // Apply the model's change to the original HDR color. Scaling the model
    // output by luminance loses HDR chroma when the SDR proxy clips a channel,
    // producing a grey patch even when the model returns its input unchanged.
    return original + (neural - proxy) * TransferStrength;
}

[numthreads(16, 16, 1)]
void EncodeMain(uint3 dispatch_id : SV_DispatchThreadID) {
    if (all(dispatch_id.xy < Size)) {
        Output0[dispatch_id.xy] = Source0.Load(int3(SourceBase + dispatch_id.xy, 0));
    }
    if (all(dispatch_id.xy < ProxySize)) {
        const float2 working = float2(dispatch_id.xy) + 0.5;
        float2 local = working * float2(SourceSize) / float2(ProxySize);
#ifndef __spirv__
        if (LayoutFlags & 1) local = float2(inverse(working.x, WarpX), inverse(working.y, WarpY));
#endif
        const float2 source_position = float2(SourceBase) + local - 0.5;
        const float4 proxy_source = LoadSource0Bilinear(
            source_position,
            SourceBase,
            SourceSize
        );
        const float3 linear_color = max(
            proxy_source.rgb / CodecWhite(),
            0.0
        );
        const float3 encoded = HdrMode != 0 ? SrgbEncode(linear_color) : proxy_source.rgb;
        Output1[dispatch_id.xy] = float4(encoded, proxy_source.a);
#ifndef __spirv__
        if (LayoutFlags & 4) OutHdrWorkingColor[dispatch_id.xy] = proxy_source;
#endif
    }
}

[numthreads(16, 16, 1)]
void BorderMain(uint3 dispatch_id : SV_DispatchThreadID) {
    if (any(dispatch_id.xy >= Size)) return;
    const float distance = FoveationShapeDistance(dispatch_id.xy);
    const float step = max(
        abs(FoveationShapeDistance(float2(dispatch_id.xy) + float2(1, 0)) - distance),
        abs(FoveationShapeDistance(float2(dispatch_id.xy) + float2(0, 1)) - distance));
    if (distance <= 1.0 && distance >= 1.0 - 5.0 * step)
        Output0[SourceBase + dispatch_id.xy] = float4(0, 1, 0, 1);
}

[numthreads(16, 16, 1)]
void DecodeMain(uint3 dispatch_id : SV_DispatchThreadID) {
    if (any(dispatch_id.xy >= Size)) return;
    const float4 original_sample = Source0.Load(int3(dispatch_id.xy, 0));
    const bool inside_region = all(dispatch_id.xy >= RegionBase) &&
        all(dispatch_id.xy < RegionBase + RegionSize);
    const float distance_from_center = FoveationShapeDistance(dispatch_id.xy);
    const float distance_per_pixel = max(
        abs(FoveationShapeDistance(float2(dispatch_id.xy) + float2(1.0, 0.0)) -
            distance_from_center),
        abs(FoveationShapeDistance(float2(dispatch_id.xy) + float2(0.0, 1.0)) -
            distance_from_center)
    );
    bool alignment_border = ShowAlignmentBorder != 0U &&
        inside_region && distance_from_center <= 1.0 &&
        distance_from_center >= 1.0 - 5.0 * distance_per_pixel;
#ifndef __spirv__
    const bool warp = (LayoutFlags & 1) != 0;
    const float2 local = float2(dispatch_id.xy) - float2(RegionBase) + .5;
    if (warp) {
        const float2 near = local - float2(WarpX.start,WarpY.start);
        const float2 far = float2(WarpX.end,WarpY.end) - local;
        alignment_border = ShowAlignmentBorder && all(near >= 0) && all(far >= 0) && min(min(near.x,near.y),min(far.x,far.y)) < 2;
    }
#endif
    if (alignment_border) {
        Output0[SourceBase + dispatch_id.xy] = float4(0.0, 1.0, 0.0, 1.0);
        return;
    }
    const float normalized_feather = FoveationFeather /
        max(0.0001, min(FoveationWidth, FoveationHeight));
    float foveation_weight = FoveationFeather <= 0.0
        ? (distance_from_center <= 1.0 ? 1.0 : 0.0)
        : 1.0 - smoothstep(
            max(0.0, 1.0 - normalized_feather),
            1.0,
            distance_from_center
        );
#ifndef __spirv__
    if (warp) {
        foveation_weight = 1;
        if (FoveationFeather > 0 && WarpX.nearTransition + WarpX.farTransition + WarpY.nearTransition + WarpY.farTransition > 0) {
            const float2 near_width = max(1, FoveationFeather * float2(WarpX.nearTransition,WarpY.nearTransition));
            const float2 far_width = max(1, FoveationFeather * float2(WarpX.farTransition,WarpY.farTransition));
            const float2 blend = min(smoothstep(0, near_width, local),
                smoothstep(0, far_width, float2(RegionSize) - local));
            foveation_weight = min(blend.x, blend.y);
        }
    }
#endif
    if (!inside_region || foveation_weight <= 0.0) {
        Output0[SourceBase + dispatch_id.xy] = original_sample;
        return;
    }
    float2 proxy_position =
        (float2(dispatch_id.xy - RegionBase) + 0.5) * float2(ProxySize) /
        float2(RegionSize) - 0.5;
#ifndef __spirv__
    if (warp) proxy_position = float2(forward(local.x, WarpX), forward(local.y, WarpY)) - .5;
#endif
    const float4 proxy_sample = LoadSource1Bilinear(proxy_position, ProxySize);
    const float4 neural_sample = LoadSource2Bilinear(proxy_position, ProxySize);
    if (HdrMode == 0) {
        float3 target = neural_sample.rgb;
#ifndef __spirv__
        if (LayoutFlags & 2) target = original_sample.rgb + (neural_sample.rgb - proxy_sample.rgb);
#endif
        const float4 processed = float4(lerp(original_sample.rgb, target,
            TransferStrength * ColorStrength), original_sample.a);
        Output0[SourceBase + dispatch_id.xy] = lerp(original_sample, processed, foveation_weight);
        return;
    }
    const float white = CodecWhite();
    const float3 original = original_sample.rgb / white;
    float3 base = original;
#ifndef __spirv__
    // The reduced linear image retains its HDR headroom even if the model's
    // SDR proxy clips. The toggle selects which image receives the edit.
    if (LayoutFlags & 4) base = LoadHdrWorkingColor(proxy_position) / white;
#endif
    const float3 proxy = SrgbDecode(proxy_sample.rgb);
    const float3 neural = SrgbDecode(neural_sample.rgb);
    const float3 upgraded = UpgradeToneMap(base, proxy, neural);
    const float3 decoded = lerp(original, upgraded, ColorStrength) * white;
    const float4 processed = float4(decoded, original_sample.a);
    Output0[SourceBase + dispatch_id.xy] = lerp(original_sample, processed, foveation_weight);
}
)";
}
