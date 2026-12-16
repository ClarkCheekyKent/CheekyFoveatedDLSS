#pragma once
#include <Windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdio>
// What the GPU was doing when frame generation stopped finishing. The fence
// report in BufferedBackend12 always runs after a long stall. D3D12's own
// command breadcrumbs cost GPU time on every command list, so they exist only
// in builds with /p:CheekyGpuHangDiagnostics=true.
namespace cheeky::fg::hang {
using Microsoft::WRL::ComPtr;
using Trace=void(*)(const char*) noexcept;
// Debug names identify command lists and queues in the breadcrumb report.
inline void name(ID3D12Object* object,const wchar_t* text) noexcept {if(object)object->SetName(text);}
#ifdef CHEEKY_GPU_HANG_DIAGNOSTICS
// Process-wide, and only for D3D12 devices created afterwards.
inline bool enable() noexcept {
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> settings;
    if(FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&settings))))return false;
    settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    return true;
}
inline const char* operation(D3D12_AUTO_BREADCRUMB_OP op) noexcept {
    switch(op){
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT:return "ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED:return "Draw";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH:return "Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION:return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION:return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE:return "CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW:return "ClearUAV";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER:return "Barrier";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA:return "ResolveQuery";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION:return "BeginSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION:return "EndSubmission";
    default:return "op";
    }
}
// Call wherever a removed device is noticed; only the first call reports.
inline void dump(ID3D12Device* device,Trace trace) noexcept {
    static std::atomic<bool> reported_once{};
    if(!device||!trace||SUCCEEDED(device->GetDeviceRemovedReason())||reported_once.exchange(true))return;
    char line[768]{};
    sprintf_s(line,"FG GPU-HANG device removed reason=0x%08X",unsigned(device->GetDeviceRemovedReason()));trace(line);
    ComPtr<ID3D12DeviceRemovedExtendedData> data;
    if(FAILED(device->QueryInterface(IID_PPV_ARGS(&data)))){trace("FG GPU-HANG breadcrumbs unavailable");return;}
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs{};
    const auto result=data->GetAutoBreadcrumbsOutput(&crumbs);
    unsigned lists{},reported{};
    for(const auto* node=crumbs.pHeadAutoBreadcrumbNode;SUCCEEDED(result)&&node;node=node->pNext,++lists){
        const unsigned done=node->pLastBreadcrumbValue?*node->pLastBreadcrumbValue:0;
        if(done>=node->BreadcrumbCount||++reported>40)continue;
        int used=sprintf_s(line,"FG GPU-HANG list=%ls queue=%ls done=%u/%u %s:",
            node->pCommandListDebugNameW?node->pCommandListDebugNameW:L"unnamed",
            node->pCommandQueueDebugNameW?node->pCommandQueueDebugNameW:L"unnamed",done,node->BreadcrumbCount,done?"STARTED":"waiting");
        for(unsigned i=done>4?done-4:0;i<node->BreadcrumbCount&&i<done+4&&used>0&&used<700;++i){
            const int more=sprintf_s(line+used,sizeof(line)-used,"%s%s(%d)",i==done?" >> ":" ",operation(node->pCommandHistory[i]),int(node->pCommandHistory[i]));
            if(more<0)break;used+=more;
        }
        trace(line);
    }
    sprintf_s(line,"FG GPU-HANG breadcrumbs result=0x%08X lists=%u unfinished=%u",unsigned(result),lists,reported);trace(line);
    D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
    const auto fault_result=data->GetPageFaultAllocationOutput(&fault);
    sprintf_s(line,"FG GPU-HANG page fault result=0x%08X address=0x%llX",unsigned(fault_result),static_cast<unsigned long long>(fault.PageFaultVA));trace(line);
    if(FAILED(fault_result))return;
    unsigned shown{};
    for(const auto* node=fault.pHeadExistingAllocationNode;node&&shown<8;node=node->pNext,++shown){
        sprintf_s(line,"FG GPU-HANG fault in live object=%ls type=%d",node->ObjectNameW?node->ObjectNameW:L"unnamed",int(node->AllocationType));trace(line);}
    for(const auto* node=fault.pHeadRecentFreedAllocationNode;node&&shown<16;node=node->pNext,++shown){
        sprintf_s(line,"FG GPU-HANG fault in freed object=%ls type=%d",node->ObjectNameW?node->ObjectNameW:L"unnamed",int(node->AllocationType));trace(line);}
}
#else
inline void dump(ID3D12Device*,Trace) noexcept {}
#endif
}
