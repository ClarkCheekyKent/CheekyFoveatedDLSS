#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <cstdint>

namespace cheeky {
// NGX does not report what its models take, so this measures how much more
// video memory the process uses after a call than before it. Another thread
// allocating during the call counts too: keep the calls short.
class VideoMemoryUse {
public:
    std::uint64_t now(ID3D12Device* device) noexcept {
        if (!device) return 0;
        const auto luid = device->GetAdapterLuid();
        if (!adapter_ || luid.LowPart != luid_.LowPart || luid.HighPart != luid_.HighPart) {
            adapter_.Reset(); luid_ = luid;
            Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter_)))) return 0;
        }
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        return SUCCEEDED(adapter_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) ? info.CurrentUsage : 0;
    }
    // Runs `call` and adds what it took to `bytes`.
    template<class Call> auto measure(ID3D12GraphicsCommandList* list, std::uint64_t& bytes, Call&& call) noexcept {
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if (list) list->GetDevice(IID_PPV_ARGS(&device));
        const auto before = now(device.Get());
        const auto result = call();
        const auto after = now(device.Get());
        if (before && after > before) bytes += after - before;
        return result;
    }

private:
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter_;
    LUID luid_{};
};
}
