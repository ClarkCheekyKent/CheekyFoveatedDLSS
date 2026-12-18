#pragma once

// Low-rate shadow eye identity passes. Private data lives in UAVs (buffers or
// one float texture) so no pass needs a private resource transition; game
// resources are read through t0/t1. Compiled by scripts/build-d3d-shaders.py
// as cs_5_0 for both D3D11 and D3D12. Every pass stamps its slot so a pass in
// another command list can tell whether its input was written for this sample.
namespace cheeky::foveated_dlss {
// Depth subrect -> nearness thumbnail (1 = near). Reversed-Z depth is already
// nearness; conventional depth is inverted.
inline constexpr char eyeid_depth_shader[] = R"(
Texture2DArray<float> Depth : register(t0);
RWStructuredBuffer<float> Thumb : register(u0);
RWStructuredBuffer<uint> Stamps : register(u1);
cbuffer Constants : register(b0) {
    uint2 Base; uint2 Size; uint2 ThumbSize; uint Inverted; uint Stamp; uint Slot; uint3 Pad;
};
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x == 0 && id.y == 0) Stamps[Slot] = Stamp;
    if (any(id.xy >= ThumbSize)) return;
    const float2 cell = float2(Size) / float2(ThumbSize);
    float sum = 0;
    [unroll] for (uint i = 0; i < 4; ++i) {
        const float2 offset = float2((i & 1) ? 0.75 : 0.25, (i & 2) ? 0.75 : 0.25);
        const uint2 p = min(uint2((float2(id.xy) + offset) * cell), Size - 1);
        float z = Depth.Load(int4(Base + p, 0, 0));
        z = isfinite(z) ? saturate(z) : 0;
        sum += Inverted != 0 ? z : 1 - z;
    }
    Thumb[id.y * ThumbSize.x + id.x] = sum * 0.25;
}
)";

// Disparity cost per tile and shift between nearness thumbnails A and B.
// Group = one 16x8 tile of A; thread = one shift in [-32, 32]. Each tile writes
// 65 mean absolute costs, then A's tile mean and variance, after a header with
// the two thumbnails' stamps.
inline constexpr char eyeid_disparity_shader[] = R"(
RWStructuredBuffer<float> Result : register(u0);
RWStructuredBuffer<uint> Stamps : register(u1);
RWStructuredBuffer<float> ThumbA : register(u2);
RWStructuredBuffer<float> ThumbB : register(u3);
cbuffer Constants : register(b0) {
    uint2 ThumbSize; uint SlotA; uint SlotB; uint TilesX; uint TilesY; uint2 Pad;
};
[numthreads(65, 1, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    const uint tile = group.x;
    if (tile >= TilesX * TilesY) return;
    if (tile == 0 && thread.x == 0) {
        Result[0] = asfloat(Stamps[SlotA]);
        Result[1] = asfloat(Stamps[SlotB]);
    }
    const uint2 origin = uint2((tile % TilesX) * 16, (tile / TilesX) * 8);
    const int shift = int(thread.x) - 32;
    float cost = 0; uint count = 0;
    for (uint y = 0; y < 8; ++y) for (uint x = 0; x < 16; ++x) {
        const uint2 p = origin + uint2(x, y);
        const int bx = int(p.x) + shift;
        if (bx < 0 || bx >= int(ThumbSize.x)) continue;
        cost += abs(ThumbA[p.y * ThumbSize.x + p.x] - ThumbB[p.y * ThumbSize.x + uint(bx)]);
        ++count;
    }
    const uint base = 2 + tile * 67;
    Result[base + thread.x] = count >= 32 ? cost / count : 1e9;
    if (thread.x == 0) {
        float sum = 0, square = 0;
        for (uint y = 0; y < 8; ++y) for (uint x = 0; x < 16; ++x) {
            const float v = ThumbA[(origin.y + y) * ThumbSize.x + origin.x + x];
            sum += v; square += v * v;
        }
        const float mean = sum / 128;
        Result[base + 65] = mean;
        Result[base + 66] = max(square / 128 - mean * mean, 0);
    }
}
)";

// Gradient-magnitude thumbnail of a colour rectangle, on log luminance so
// that linear HDR and display-encoded images compare.
inline constexpr char eyeid_gradient_shader[] = R"(
Texture2DArray<float4> Image : register(t0);
RWStructuredBuffer<float> Thumb : register(u0);
RWStructuredBuffer<uint> Stamps : register(u1);
cbuffer Constants : register(b0) {
    uint2 Base; uint2 Size; uint2 ThumbSize; uint Slice; uint Stamp; uint Slot; uint3 Pad;
};
float luma(int2 p) {
    const int2 q = clamp(p, int2(0, 0), int2(Size) - 1);
    const float3 c = Image.Load(int4(int2(Base) + q, Slice, 0)).rgb;
    const float l = dot(max(c, 0), float3(0.2126, 0.7152, 0.0722));
    return log2(1e-3 + (isfinite(l) ? l : 0));
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x == 0 && id.y == 0) Stamps[Slot] = Stamp;
    if (any(id.xy >= ThumbSize)) return;
    const float2 cell = float2(Size) / float2(ThumbSize);
    const int2 c = int2((float2(id.xy) + 0.5) * cell);
    const int2 h = max(int2(cell * 0.5), int2(1, 1));
    float g = 0;
    [unroll] for (uint i = 0; i < 4; ++i) {
        const int2 q = h >> 1;
        const int2 p = c + int2((i & 1) ? q.x : -q.x, (i & 2) ? q.y : -q.y);
        const float gx = luma(p + int2(h.x, 0)) - luma(p - int2(h.x, 0));
        const float gy = luma(p + int2(0, h.y)) - luma(p - int2(0, h.y));
        g += sqrt(gx * gx + gy * gy);
    }
    Thumb[id.y * ThumbSize.x + id.x] = g * 0.25;
}
)";

// Low-resolution luminance (1/Scale per axis) of a view's output rectangle,
// kept as the previous frame for the motion vector vote. Four taps spread
// over each Scale x Scale block.
inline constexpr char eyeid_luma_shader[] = R"(
Texture2DArray<float4> Image : register(t0);
RWStructuredBuffer<uint> Stamps : register(u1);
RWTexture2D<float> Luma : register(u2);
cbuffer Constants : register(b0) {
    uint2 Base; uint2 Size; uint2 LowSize; uint Stamp; uint Slot; uint Scale;
};
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x == 0 && id.y == 0) Stamps[Slot] = Stamp;
    if (any(id.xy >= LowSize)) return;
    const uint q = max(Scale / 2, 1);
    float sum = 0;
    [unroll] for (uint i = 0; i < 4; ++i) {
        const uint2 p = min(id.xy * Scale + uint2(i & 1, i >> 1) * q + q / 2, Size - 1);
        const float3 c = Image.Load(int4(Base + p, 0, 0)).rgb;
        const float l = dot(max(c, 0), float3(0.2126, 0.7152, 0.0722));
        sum += isfinite(l) ? l : 0;
    }
    Luma[id.xy] = sum * 0.25;
}
)";

// Samples a 64x36 grid of one view's current output luminance and motion
// vectors converted to output pixels. Record = {luma, mv.x, mv.y, valid}.
inline constexpr char eyeid_mv_sample_shader[] = R"(
Texture2DArray<float4> Image : register(t0);
Texture2DArray<float2> Motion : register(t1);
RWStructuredBuffer<float4> Samples : register(u0);
RWStructuredBuffer<uint> Stamps : register(u1);
cbuffer Constants : register(b0) {
    uint2 OutBase; uint2 OutSize; uint2 MvBase; uint2 MvSize; float2 MvScale; uint Stamp; uint Slot;
};
[numthreads(8, 4, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x == 0 && id.y == 0) Stamps[Slot] = Stamp;
    if (id.x >= 64 || id.y >= 36) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(64, 36);
    const uint2 p = min(uint2(uv * float2(OutSize)), OutSize - 1);
    const uint2 m = min(uint2(uv * float2(MvSize)), MvSize - 1);
    const float3 c = Image.Load(int4(OutBase + p, 0, 0)).rgb;
    const float l = dot(max(c, 0), float3(0.2126, 0.7152, 0.0722));
    const float2 mv = Motion.Load(int4(MvBase + m, 0, 0)) * MvScale;
    const bool valid = isfinite(l) && all(isfinite(mv)) && all(abs(mv) < 4096);
    Samples[id.y * 64 + id.x] = float4(valid ? l : 0, valid ? mv : float2(0, 0), valid ? 1 : 0);
}
)";

// Vote at each grid point where the two views' vectors differ by more than one
// output pixel: compare current luminance with the view's previous luminance at
// the end of its own vector and of the other view's. Per point: bits 0-1 for
// view A, bits 4-5 for view B (1 own better, 2 other better). The four stamps
// follow the 2304 points.
inline constexpr char eyeid_mv_vote_shader[] = R"(
RWStructuredBuffer<uint> Votes : register(u0);
RWStructuredBuffer<uint> Stamps : register(u1);
RWTexture2D<float> PrevA : register(u2);
RWTexture2D<float> PrevB : register(u3);
RWStructuredBuffer<float4> SampleA : register(u4);
RWStructuredBuffer<float4> SampleB : register(u5);
cbuffer Constants : register(b0) {
    uint2 SizeA; uint2 SizeB; uint4 Slots; uint Scale;
};
// Bilinear read of the low-resolution previous luminance at output pixel p.
float sample_prev(RWTexture2D<float> prev, uint2 size, float2 p) {
    const float2 q = p / float(Scale) - 0.5;
    if (any(q < -0.5) || any(q > float2(size) - 0.5)) return -1;
    const float2 f = q - floor(q);
    const int2 lo = clamp(int2(floor(q)), int2(0, 0), int2(size) - 1);
    const int2 hi = min(lo + 1, int2(size) - 1);
    const float top = lerp(prev[uint2(lo.x, lo.y)], prev[uint2(hi.x, lo.y)], f.x);
    const float bottom = lerp(prev[uint2(lo.x, hi.y)], prev[uint2(hi.x, hi.y)], f.x);
    return lerp(top, bottom, f.y);
}
uint vote(RWTexture2D<float> prev, uint2 out_size, float4 own, float4 other, uint2 grid) {
    if (own.w == 0 || other.w == 0 || length(own.yz - other.yz) <= 1) return 0;
    const float2 p = (float2(grid) + 0.5) / float2(64, 36) * float2(out_size);
    const uint2 low_size = max(out_size / Scale, uint2(1, 1));
    const float a = sample_prev(prev, low_size, p + own.yz);
    const float b = sample_prev(prev, low_size, p + other.yz);
    if (a < 0 || b < 0) return 0;
    const float ea = abs(log2(1e-3 + own.x) - log2(1e-3 + a));
    const float eb = abs(log2(1e-3 + own.x) - log2(1e-3 + b));
    if (abs(ea - eb) < 0.05) return 0;
    return ea < eb ? 1 : 2;
}
[numthreads(8, 4, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x == 0 && id.y == 0) {
        Votes[2304] = Stamps[Slots.x]; Votes[2305] = Stamps[Slots.y];
        Votes[2306] = Stamps[Slots.z]; Votes[2307] = Stamps[Slots.w];
    }
    if (id.x >= 64 || id.y >= 36) return;
    const uint i = id.y * 64 + id.x;
    Votes[i] = vote(PrevA, SizeA, SampleA[i], SampleB[i], id.xy) |
        (vote(PrevB, SizeB, SampleB[i], SampleA[i], id.xy) << 4);
}
)";
// Thumbnail match sums: output thumbnails A/B against submitted eye
// thumbnails 0/1 at 25 offsets (-2..2) of the eye thumbnail. Group = one
// (pair, offset), pair = 2 * output + eye. After a header with the four
// thumbnails' stamps, each group writes n and the sums of a, b, a*a, b*b, a*b;
// the CPU turns them into normalised cross-correlations.
inline constexpr char eyeid_ncc_shader[] = R"(
RWStructuredBuffer<float> Result : register(u0);
RWStructuredBuffer<uint> Stamps : register(u1);
RWStructuredBuffer<float> OutA : register(u2);
RWStructuredBuffer<float> OutB : register(u3);
RWStructuredBuffer<float> Eye0 : register(u4);
RWStructuredBuffer<float> Eye1 : register(u5);
cbuffer Constants : register(b0) {
    uint Width; uint Height; uint2 Pad; uint4 Slots;
};
groupshared float sums[5][64];
[numthreads(64, 1, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    if (group.x == 0 && thread.x == 0) {
        Result[0] = asfloat(Stamps[Slots.x]); Result[1] = asfloat(Stamps[Slots.y]);
        Result[2] = asfloat(Stamps[Slots.z]); Result[3] = asfloat(Stamps[Slots.w]);
    }
    const uint pair = group.x / 25, offset = group.x % 25;
    const int ox = int(offset % 5) - 2, oy = int(offset / 5) - 2;
    const uint w = Width - 4, h = Height - 4, n = w * h;
    float sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
    for (uint i = thread.x; i < n; i += 64) {
        const uint x = 2 + i % w, y = 2 + i / w;
        const float a = pair < 2 ? OutA[y * Width + x] : OutB[y * Width + x];
        const uint j = uint(int(y) + oy) * Width + uint(int(x) + ox);
        const float b = (pair & 1) != 0 ? Eye1[j] : Eye0[j];
        sa += a; sb += b; saa += a * a; sbb += b * b; sab += a * b;
    }
    sums[0][thread.x] = sa; sums[1][thread.x] = sb; sums[2][thread.x] = saa;
    sums[3][thread.x] = sbb; sums[4][thread.x] = sab;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 32; s > 0; s >>= 1) {
        if (thread.x < s) {
            [unroll] for (uint k = 0; k < 5; ++k) sums[k][thread.x] += sums[k][thread.x + s];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (thread.x == 0) {
        const uint base = 4 + group.x * 6;
        Result[base] = float(n);
        [unroll] for (uint k = 0; k < 5; ++k) Result[base + 1 + k] = sums[k][0];
    }
}
)";
} // namespace cheeky::foveated_dlss
