#pragma once
#include "nr_layout_shader.hpp"
#include <d3dcompiler.h>
#include <stdexcept>
#include <cstdio>
namespace cheeky::fg::layout {
using Microsoft::WRL::ComPtr;
struct Gpu {
    ID3D12Device* device;
    ID3D12GraphicsCommandList* list;
};
inline void check(HRESULT result, const char* operation) {
    if (FAILED(result)) throw std::runtime_error(operation);
}
inline DXGI_FORMAT readable(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    default: return format;
    }
}
struct Extent {
    unsigned width{}, height{};
    bool operator==(const Extent&) const = default;
};
struct Axis {
    float start{}, end{}, work_start{}, floor_density{};
    float near_transition{}, far_transition{}, density_scale{1.f}, padding{};
};
struct Constants {
    Extent full, atlas, origin, tile, outer_origin, outer_size;
    float crop[2], extent[2], old_crop[2], scale[2];
    unsigned motion[4], depth[4];
    float motion_cover[4], depth_cover[4];
    unsigned flags, reset;
    float feather, padding;
    Axis cx, cy, px, py;
};
static_assert(sizeof(Constants)==288);
inline Axis axis_map(float full, float work, float gaze, const NrLayoutOptions& options) {
    if (work == full) return {0, full, 0, 1};
    const float core = std::min(options.core * full, 0.75f * work);
    const float start = std::clamp(full * gaze - 0.5f * core, 0.0f, full - core);
    const float far_length = full - (start + core);
    const float transition = std::min(options.curve * .3f * full, .8f * (work - core));
    const float near_transition = std::min(start, transition);
    const float far_transition = std::min(far_length, transition);
    const float transition_area = 0.5f * (near_transition + far_transition);
    const float floor = (work - core - transition_area) / (full - core - transition_area);
    const float work_start = start * floor + 0.5f * (1.0f - floor) * near_transition;
    return {start, start + core, work_start, floor, near_transition, far_transition};
}

inline Axis distance_axis(float origin, float extent, float focus, float work, float gaze, float strength) {
    const float start = std::clamp(gaze - origin - .5f * focus, 0.f, extent - focus);
    const float end = start + focus;
    const float unscaled = nr_warp_working_extent(focus, extent, strength);
    return {origin + start, origin + end, start * nr_warp_band_density(strength), nr_warp_edge_density(strength),
        start, extent - end, work / unscaled};
}

struct WarpPipeline {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pack, unpack;

    ComPtr<ID3D12Resource> constants_buffer;
    unsigned slot{};
    // Two eyes, two peripheral dispatches, one padding fill and two resolves.
    static constexpr unsigned stride = 512;
    WarpPipeline(const Gpu& gpu) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = stride * 8;
        buffer.Height = 1;
        buffer.DepthOrArraySize = buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        check(gpu.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&constants_buffer)), "Layout constants");
        const D3D12_DESCRIPTOR_RANGE ranges[]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 5}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {2, ranges};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[1].Descriptor = {0, 0};
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        const D3D12_ROOT_SIGNATURE_DESC signature{2, params, 1, &sampler};
        ComPtr<ID3DBlob> code, error;
        check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &code, &error),
            "Serialize warp root signature");
        check(gpu.device->CreateRootSignature(0, code->GetBufferPointer(), code->GetBufferSize(), IID_PPV_ARGS(&root)),
            "Create warp root signature");

        pack = compile(gpu, "packEye");
        unpack = compile(gpu, "resolveEye");
    }

    ComPtr<ID3D12PipelineState> compile(const Gpu& gpu, const char* entry) const {
        ComPtr<ID3DBlob> code, error;
        const auto result = D3DCompile(layout_shader,sizeof(layout_shader)-1,nullptr, nullptr, nullptr, entry, "cs_5_1",
            D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error);
        if (FAILED(result) && error) std::fprintf(stderr, "%s", static_cast<const char*>(error->GetBufferPointer()));
        check(result, entry);
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        ComPtr<ID3D12PipelineState> pipeline;
        check(gpu.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)), "Create warp PSO");
        return pipeline;
    }

    static ComPtr<ID3D12DescriptorHeap> descriptors(const Gpu& gpu, ID3D12Resource* color, ID3D12Resource* motion,
        ID3D12Resource* depth, ID3D12Resource* out, ID3D12Resource* out_motion, ID3D12Resource* out_depth,
        ID3D12Resource* original = nullptr, ID3D12Resource* reference = nullptr) {
        ComPtr<ID3D12DescriptorHeap> heap;
        const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        check(gpu.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "Create descriptor heap");
        auto slot = heap->GetCPUDescriptorHandleForHeapStart();
        const auto stride = gpu.device->GetDescriptorHandleIncrementSize(desc.Type);
        for (auto* resource : {color, motion, depth, original, reference}) {
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = resource ? readable(resource->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2D.MipLevels = 1;
            gpu.device->CreateShaderResourceView(resource, &view, slot);
            slot.ptr += stride;
        }
        for (auto* resource : {out, out_motion, out_depth}) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.Format = resource ? readable(resource->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            gpu.device->CreateUnorderedAccessView(resource, nullptr, &view, slot);
            slot.ptr += stride;
        }
        return heap;
    }

    void dispatch(const Gpu& gpu, ID3D12DescriptorHeap* heap, const Constants& constants, bool packing) {
        gpu.list->SetDescriptorHeaps(1, &heap);
        gpu.list->SetComputeRootSignature(root.Get());
        gpu.list->SetPipelineState(packing ? pack.Get() : unpack.Get());
        gpu.list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        const unsigned offset = stride * slot++;
        void* mapped{};
        const D3D12_RANGE empty{};
        check(constants_buffer->Map(0,&empty,&mapped),"Map layout constants");
        std::memcpy(static_cast<char*>(mapped)+offset,&constants,sizeof(constants));
        constants_buffer->Unmap(0,nullptr);
        gpu.list->SetComputeRootConstantBufferView(1,constants_buffer->GetGPUVirtualAddress()+offset);
        const Extent extent = packing ? ((constants.flags & 2) ? constants.outer_size : constants.tile) : constants.full;
        gpu.list->Dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
    }
};

constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
inline void move_state(const Gpu& gpu, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (!r || from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    gpu.list->ResourceBarrier(1,&b);
}

struct Target {
    ComPtr<ID3D12Resource> texture;
    void ensure(const Gpu& gpu, Extent size, DXGI_FORMAT format) {
        if (texture) {
            const auto d = texture->GetDesc();
            if (d.Width == size.width && d.Height == size.height && d.Format == format) return;
        }
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = size.width;
        d.Height = size.height;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Format = format;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        check(gpu.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,read,nullptr,
            IID_PPV_ARGS(texture.ReleaseAndGetAddressOf())), "NR layout texture");
    }
};

struct Pair {
    std::unique_ptr<WarpPipeline> pipeline;
    struct Atlas { Target color, motion, depth, reference; } targets[2];
    Target resolved;
    ComPtr<ID3D12DescriptorHeap> pack[2], unpack[2];
    Constants history[2]{};
    NrLayoutOptions last{};
    bool valid{};

    bool record(const Gpu& gpu, CheekyNrUniversalEyeV1* eyes, const NrLayoutOptions& o,
                const CheekyNrUniversalOptionsV1& opts, CheekyNrEvaluateUniversalV1Fn evaluate) {
        auto history_options = o;
        history_options.warp_feather = last.warp_feather; // Feather only affects the final composite.
        const bool continuous = valid && last == history_options && !eyes[0].reset && !eyes[1].reset;
        valid = false;
        const Extent full{eyes[0].width,eyes[0].height};
        if (!full.width || !full.height || eyes[1].width != full.width || eyes[1].height != full.height ||
            eyes[0].depth_inverted != eyes[1].depth_inverted) return false;
        const bool quad = o.packing == 2;
        const bool warp = !quad && (o.spatial & NrWarp);
        const bool focus = quad || (!warp && opts.foveated);
        const bool distance_warp = warp && o.warp_distance >= 0.f;
        const float trim_x = warp && !distance_warp ? std::round(full.width * o.warp_crop) : 0.f;
        const float trim_y = warp && !distance_warp ? std::round(full.height * o.warp_crop) : 0.f;
        const float coverage = distance_warp ? nr_warp_coverage(o.core, o.warp_distance) : 1.f;
        const float w = focus ? std::round(full.width * opts.width)
            : distance_warp ? std::round(full.width * coverage) : full.width - 2 * trim_x;
        const float h = focus ? std::round(full.height * opts.height)
            : distance_warp ? std::round(full.height * coverage) : full.height - 2 * trim_y;
        const float focus_w = std::min(w, std::round(full.width * o.core));
        const float focus_h = std::min(h, std::round(full.height * o.core));
        if (w < 1 || h < 1) return false;
        Extent tile{std::max(32u,unsigned(w*o.scale+.5f)),std::max(32u,unsigned(h*o.scale+.5f))};
        if (distance_warp) {
            tile = {std::max(32u, unsigned(nr_warp_working_extent(focus_w, w, o.warp_strength) * o.scale + .5f)),
                    std::max(32u, unsigned(nr_warp_working_extent(focus_h, h, o.warp_strength) * o.scale + .5f))};
        } else if (warp) {
            // Keep the legacy whole-eye pixel budget. A crop can use that
            // budget at higher density, capped at the retained native extent.
            tile = {std::min(unsigned(w), std::max(32u, unsigned(full.width * o.scale + .5f))),
                    std::min(unsigned(h), std::max(32u, unsigned(full.height * o.scale + .5f)))};
        }
        const unsigned divisor = 4u >> std::min(o.half_periphery, 2u);
        const Extent outer = quad ? Extent{std::max(1u, tile.width / divisor),
                                           std::max(1u, tile.height / divisor)} : Extent{};
        const bool compact_periphery = quad && divisor > 1;
        const bool residual = (o.spatial & NrResidual) && (quad ? outer != full
            : tile.width != unsigned(w) || tile.height != unsigned(h) || (distance_warp && o.warp_strength > 0 && (w > focus_w || h > focus_h)));
        Extent size = tile;
        if (o.packing) {
            if (o.vertical) size.height *= 2;
            else size.width *= 2;
        }
        if (quad) {
            // Equal tiles form a 2x2 grid. Stack smaller tiles in a strip
            // along the short side of the focus pair.
            if (bool(o.vertical) == compact_periphery) size.height += outer.height;
            else size.width += outer.width;
        }
        if (size.width > 16384 || size.height > 16384) return false;
        const auto format = eyes[0].color->GetDesc().Format;
        if (!pipeline) pipeline = std::make_unique<WarpPipeline>(gpu);
        pipeline->slot = 0;
        resolved.ensure(gpu, full, format);
        const unsigned count = o.packing ? 1 : 2;
        for (unsigned i=0;i<count;++i) {
            auto& a = targets[i];
            a.color.ensure(gpu,size,format);
            a.motion.ensure(gpu,size,DXGI_FORMAT_R32G32_FLOAT);
            a.depth.ensure(gpu,size,DXGI_FORMAT_R32_FLOAT);
            if (residual) a.reference.ensure(gpu, size, format);
            else a.reference.texture.Reset();
        }
        Constants frame[2]{};
        for (unsigned i=0;i<2;++i) {
            auto& c = frame[i];
            auto& e = eyes[i];
            auto& a = targets[o.packing ? 0 : i];
            if (!e.motion || !e.motion_width || !e.motion_height || !std::isfinite(e.center_u) || !std::isfinite(e.center_v)) return false;
            c.full = full;
            c.atlas = size;
            c.tile = tile;
            if (o.packing) c.origin = o.vertical ? Extent{0,i*tile.height} : Extent{i*tile.width,0};
            c.outer_size = outer;
            if (compact_periphery) {
                c.outer_origin = o.vertical ? Extent{i * outer.width, 2 * tile.height}
                                            : Extent{2 * tile.width, i * outer.height};
            } else {
                c.outer_origin = o.vertical ? Extent{tile.width, i * outer.height}
                                            : Extent{i * outer.width, tile.height};
            }
            c.flags = (warp ? 1u : 0u) | (e.depth ? 4u : 0u) | (focus ? 8u : 0u) |
                (residual ? 64u : 0u) | ((trim_x || trim_y) ? 128u : 0u) | (distance_warp ? 256u : 0u);
            c.feather = distance_warp ? o.warp_feather : o.feather;
            c.extent[0] = w;
            c.extent[1] = h;
            if (distance_warp) {
                const float gaze_x = e.center_u * full.width;
                const float gaze_y = e.center_v * full.height;
                c.crop[0] = std::clamp(std::round(gaze_x - .5f * w), 0.f, full.width - w);
                c.crop[1] = std::clamp(std::round(gaze_y - .5f * h), 0.f, full.height - h);
                c.cx = distance_axis(c.crop[0], w, focus_w, float(tile.width), gaze_x, o.warp_strength);
                c.cy = distance_axis(c.crop[1], h, focus_h, float(tile.height), gaze_y, o.warp_strength);
            } else if (warp) {
                c.crop[0] = trim_x;
                c.crop[1] = trim_y;
                c.cx = axis_map(w, float(tile.width), (e.center_u * full.width - trim_x) / w, o);
                c.cy = axis_map(h, float(tile.height), (e.center_v * full.height - trim_y) / h, o);
                // Store the map in original-eye texel coordinates for resolve
                // and motion reprojection, with the same tile-local origin.
                c.cx.start += trim_x;
                c.cx.end += trim_x;
                c.cy.start += trim_y;
                c.cy.end += trim_y;
            } else {
                c.crop[0] = std::clamp(std::round(e.center_u*full.width-w*.5f),0.f,full.width-w);
                c.crop[1] = std::clamp(std::round(e.center_v*full.height-h*.5f),0.f,full.height-h);
            }
            const auto& prev = history[i];
            c.reset = !continuous || prev.full != full || prev.tile != tile || prev.flags != c.flags ||
                prev.extent[0] != w || prev.extent[1] != h;
            c.px = c.reset ? c.cx : prev.cx;
            c.py = c.reset ? c.cy : prev.cy;
            std::copy_n(prev.crop,2,c.old_crop);
            c.scale[0] = e.motion_uv_scale_x * o.motion_x;
            c.scale[1] = e.motion_uv_scale_y * o.motion_y;
            const unsigned motion[]{e.motion_x,e.motion_y,e.motion_width,e.motion_height};
            const unsigned depth[]{e.depth_x,e.depth_y,e.depth_width,e.depth_height};
            std::copy_n(motion,4,c.motion);
            std::copy_n(depth,4,c.depth);
            std::copy_n(e.motion_cover,4,c.motion_cover);
            std::copy_n(e.depth_cover,4,c.depth_cover);
            pack[i] = WarpPipeline::descriptors(gpu,e.color,e.motion,e.depth,a.color.texture.Get(),
                a.motion.texture.Get(),a.depth.texture.Get());
            unpack[i] = WarpPipeline::descriptors(gpu,a.color.texture.Get(),nullptr,nullptr,resolved.texture.Get(),
                nullptr,nullptr,e.color,residual ? a.reference.texture.Get() : nullptr);
        }
        for (unsigned i=0;i<count;++i) {
            auto& a = targets[i];
            for (auto* t : {&a.color,&a.motion,&a.depth}) move_state(gpu,t->texture.Get(),read,write);
            for (unsigned j=i;j<(o.packing ? 2 : i+1);++j) {
                auto& e = eyes[j];
                move_state(gpu,e.motion,D3D12_RESOURCE_STATES(e.motion_state),read);
                move_state(gpu,e.depth,D3D12_RESOURCE_STATES(e.depth_state),read);
                auto c = frame[j];
                pipeline->dispatch(gpu,pack[j].Get(),c,true);
                if (quad) {
                    c.flags |= 2;
                    pipeline->dispatch(gpu,pack[j].Get(),c,true);
                    if (j == 1 && compact_periphery) {
                        // Extend the second peripheral tile across unused space.
                        if (o.vertical) {
                            c.outer_origin.width += outer.width;
                            c.outer_size.width = tile.width - 2 * outer.width;
                            c.flags |= 16u;
                        } else {
                            c.outer_origin.height += outer.height;
                            c.outer_size.height = tile.height - 2 * outer.height;
                            c.flags |= 32u;
                        }
                        if (c.outer_size.width && c.outer_size.height)
                            pipeline->dispatch(gpu, pack[j].Get(), c, true);
                    }
                }
                move_state(gpu,e.motion,read,D3D12_RESOURCE_STATES(e.motion_state));
                move_state(gpu,e.depth,read,D3D12_RESOURCE_STATES(e.depth_state));
            }
            for (auto* t : {&a.color,&a.motion,&a.depth}) move_state(gpu,t->texture.Get(),write,read);
            if (residual) {
                auto* color = a.color.texture.Get();
                auto* reference = a.reference.texture.Get();
                move_state(gpu, color, read, D3D12_RESOURCE_STATE_COPY_SOURCE);
                move_state(gpu, reference, read, D3D12_RESOURCE_STATE_COPY_DEST);
                gpu.list->CopyResource(reference, color);
                move_state(gpu, reference, D3D12_RESOURCE_STATE_COPY_DEST, read);
                move_state(gpu, color, D3D12_RESOURCE_STATE_COPY_SOURCE, read);
            }
            CheekyNrUniversalEyeV1 nr;
            nr.list = gpu.list;
            nr.eye = i;
            nr.reset = frame[0].reset || frame[1].reset;
            nr.color = a.color.texture.Get();
            nr.motion = a.motion.texture.Get();
            nr.depth = a.depth.texture.Get();
            nr.color_state = nr.motion_state = nr.depth_state = read;
            nr.width = nr.motion_width = nr.depth_width = size.width;
            nr.height = nr.motion_height = nr.depth_height = size.height;
            nr.depth_inverted = eyes[i].depth_inverted;
            nr.hdr = eyes[i].hdr;
            if (!evaluate(&nr)) return false;
        }
        for (unsigned i=0;i<2;++i) {
            auto* output = resolved.texture.Get();
            move_state(gpu,output,read,write);
            pipeline->dispatch(gpu,unpack[i].Get(),frame[i],false);
            move_state(gpu,output,write,D3D12_RESOURCE_STATE_COPY_SOURCE);
            move_state(gpu,eyes[i].color,D3D12_RESOURCE_STATE_GENERIC_READ,D3D12_RESOURCE_STATE_COPY_DEST);
            gpu.list->CopyResource(eyes[i].color,output);
            move_state(gpu,eyes[i].color,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_GENERIC_READ);
            move_state(gpu,output,D3D12_RESOURCE_STATE_COPY_SOURCE,read);
            history[i] = frame[i];
        }
        valid = true;
        last = o;
        return true;
    }
};
} // namespace cheeky::fg::layout
