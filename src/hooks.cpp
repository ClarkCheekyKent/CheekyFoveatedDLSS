#include "vulkan_observer.hpp"
#include "ngx_frame_contract.hpp"
#include "exposure_diagnostics.hpp"
#include "debug_exposure.hpp"
#include "eye_calibration.hpp"
#include "dlss_nr_input.hpp"
#include <optional>
#include "backend.hpp"
#include "graphics_observer.hpp"
#include "d3d11_d3d12_transport.hpp"
#include "d3d11_peripheral_dlaa.hpp"
#include "d3d12_ngx_dispatch.hpp"
#include "afw_compatibility.hpp"
#include "afw_warp_abi.hpp"
#include "afw_warp_runtime.hpp"
#include "rr_contract.hpp"
#include "dlss_nr_lifetime.hpp"
#include "ngx_runtime_discovery.hpp"
#include "diagnostics.hpp"
#include "gaze_foveation.hpp"
#include "openvr_gaze.hpp"
#include "libovr_gaze.hpp"
#include "crop_motion.hpp"
#include "eye_identity_gpu.hpp"
#include "eye_identity_ngx.hpp"
#include "ngx_abi.hpp"
#include "ngx_evaluation_extent.hpp"
#include "peripheral_dlaa.hpp"
#include "runtime.hpp"
#include "settings.hpp"
#include "quad_view_bridge.hpp"
#include "quad_views_d3d12.hpp"
#include "fg_capture.hpp"
#include "fg_sr_region.hpp"
#include "nvapi_d3d11_guard.hpp"
#include "reflex_override.hpp"

#include <Windows.h>
#include <winver.h>
#include <Psapi.h>
#include <MinHook.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include "streamline_viewport.hpp"
#include "streamline_abi.hpp"
#include "streamline_create_extent.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <iterator>
#include <mutex>
#include <vector>

namespace cheeky::foveated_dlss {

extern "C" {

void register_d3d11_game_feature(
    const NgxHandle*,
    std::uint32_t,
    NgxResult (*)(ID3D11DeviceContext*, std::uint32_t, NgxParameters*, NgxHandle**),
    NgxResult (*)(NgxHandle*),
    NgxOutputExtent output,
    bool preserve_existing = false
) noexcept;

void unregister_d3d11_game_feature(const NgxHandle*) noexcept;
bool adopt_d3d11_game_feature(const NgxHandle*, const NgxParameters*,
    NgxResult (*)(ID3D11DeviceContext*, std::uint32_t, NgxParameters*, NgxHandle**),
    NgxResult (*)(NgxHandle*)) noexcept;

D3D11Evaluation* prepare_d3d11_private(
    ID3D11DeviceContext*,
    const NgxHandle*,
    const NgxParameters*,
    const Settings&
) noexcept;

const NgxHandle* d3d11_private_handle(const D3D11Evaluation*) noexcept;
bool is_d3d11_private_handle(const NgxHandle*) noexcept;

}  // extern "C"

namespace {

using GetProcAddressFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);

using InitD3D11Fn = NgxResult (*)(
    unsigned long long,
    const wchar_t*,
    ID3D11Device*,
    const void*,
    std::uint32_t
);

using CreateD3D11Fn = NgxResult (*)(
    ID3D11DeviceContext*,
    std::uint32_t,
    NgxParameters*,
    NgxHandle**
);
using EvaluateD3D11Fn = NgxResult (*)(
    ID3D11DeviceContext*,
    const NgxHandle*,
    const NgxParameters*,
    NgxProgressCallback
);
using EvaluateD3D11CFn = NgxResult (*)(
    ID3D11DeviceContext*,
    const NgxHandle*,
    const NgxParameters*,
    NgxProgressCallbackC
);
using ReleaseD3D11Fn = NgxResult (*)(NgxHandle*);

using CreateD3D12Fn = NgxResult (*)(
    ID3D12GraphicsCommandList*,
    std::uint32_t,
    NgxParameters*,
    NgxHandle**
);
using EvaluateD3D12Fn = D3D12NgxEvaluateFn;
using EvaluateD3D12CFn = NgxResult (*)(
    ID3D12GraphicsCommandList*,
    const NgxHandle*,
    const NgxParameters*,
    NgxProgressCallbackC
);
using ReleaseD3D12Fn = NgxResult (*)(NgxHandle*);

using SlEvaluateFeatureFn = std::uint32_t (*)(
    std::uint32_t, const void*, const void* const*, std::uint32_t, void*
);
using SlSetTagFn = std::uint32_t (*)(
    const void*, const void*, std::uint32_t, void*
);
using SlSetTagForFrameFn = std::uint32_t (*)(
    const void*, const void*, const void*, std::uint32_t, void*
);
using SlSetConstantsFn = std::uint32_t (*)(
    const void*, const void*, const void*
);
using SlGetFeatureFunctionFn = std::uint32_t (*)(
    std::uint32_t, const char*, void**
);
using SlDlssSetOptionsFn = std::uint32_t (*)(
    const void*, const SlDlssOptions*
);

constexpr std::uint32_t sl_tag_depth = 0U;
constexpr std::uint32_t sl_tag_motion_vectors = 1U;
constexpr std::uint32_t sl_tag_scaling_input = 3U;
constexpr std::uint32_t sl_tag_scaling_output = 4U;
constexpr std::uint32_t sl_tag_exposure = 13U;
constexpr std::size_t sl_tag_capacity = 73U;
constexpr std::uint32_t sl_dlss_mode_dlaa = 6U;
constexpr std::uint32_t sl_feature_dlss_rr = 1001U; // Streamline ID; NGX uses feature 13.
constexpr std::uint32_t peripheral_streamline_view_mask = 0x40000000U;

struct D3D11RuntimeCallbacks {
    std::atomic<HMODULE> module{};
    std::atomic<InitD3D11Fn> init{};
    std::atomic<CreateD3D11Fn> create{};
    std::atomic<EvaluateD3D11Fn> evaluate{};
    std::atomic<EvaluateD3D11CFn> evaluate_c{};
    std::atomic<ReleaseD3D11Fn> release{};
};
// Slot zero retains the named DLL's IAT route. Other slots own cached OTA
// modules; never reuse their trampolines for another module.
constexpr std::size_t d3d11_runtime_capacity = 8;
std::array<D3D11RuntimeCallbacks, d3d11_runtime_capacity> d3d11_runtimes{};

std::atomic<GetProcAddressFn> real_get_proc_address{};
auto& real_init_d3d11 = d3d11_runtimes[0].init;
std::atomic<InitD3D11Fn> real_core_init_d3d11{};
std::atomic<NgxD3D12InitFn> real_init_d3d12{};
std::atomic<NgxD3D12InitFn> real_core_init_d3d12{};
std::atomic<NgxD3D12Shutdown1Fn> real_shutdown_d3d12_1{};
std::atomic<NgxD3D12Shutdown1Fn> real_core_shutdown_d3d12_1{};
auto& real_create_d3d11 = d3d11_runtimes[0].create;
std::atomic<CreateD3D11Fn> real_core_create_d3d11{};
auto& real_evaluate_d3d11 = d3d11_runtimes[0].evaluate;
auto& real_evaluate_d3d11_c = d3d11_runtimes[0].evaluate_c;
auto& real_release_d3d11 = d3d11_runtimes[0].release;
std::atomic<ReleaseD3D11Fn> real_core_release_d3d11{};
std::atomic<CreateD3D12Fn> real_create_d3d12{};
std::atomic<CreateD3D12Fn> real_rr_create_d3d12{};
std::atomic<EvaluateD3D12Fn> real_rr_evaluate_d3d12{};
std::atomic<EvaluateD3D12CFn> real_rr_evaluate_d3d12_c{};
std::atomic<ReleaseD3D12Fn> real_rr_release_d3d12{};
thread_local bool inside_rr_runtime{};
struct RrRuntimeScope {
    bool previous{inside_rr_runtime};
    explicit RrRuntimeScope(bool rr = true) { inside_rr_runtime = rr; }
    ~RrRuntimeScope() { inside_rr_runtime = previous; }
};

std::atomic<CreateD3D12Fn> real_core_create_d3d12{};
std::atomic<EvaluateD3D12Fn> real_evaluate_d3d12{};
std::atomic<EvaluateD3D12Fn> real_core_evaluate_d3d12{};
std::atomic<EvaluateD3D12CFn> real_evaluate_d3d12_c{};
std::atomic<ReleaseD3D12Fn> real_release_d3d12{};
std::atomic<ReleaseD3D12Fn> real_core_release_d3d12{};
// Each cached snippet owns its trampolines. A thread-local scope selects the
// callback family for nested evaluation and private feature creation.
struct D3D12RuntimeCallbacks {
    std::atomic<CreateD3D12Fn> create{};
    std::atomic<EvaluateD3D12Fn> evaluate{};
    std::atomic<EvaluateD3D12CFn> evaluate_c{};
    std::atomic<ReleaseD3D12Fn> release{};
};
std::array<D3D12RuntimeCallbacks, 8> cached_d3d12_runtimes{};
thread_local const D3D12RuntimeCallbacks* current_d3d12_runtime{};
struct D3D12RuntimeScope {
    const D3D12RuntimeCallbacks* previous{current_d3d12_runtime};
    explicit D3D12RuntimeScope(const D3D12RuntimeCallbacks* value) { current_d3d12_runtime = value; }
    ~D3D12RuntimeScope() { current_d3d12_runtime = previous; }
};

std::atomic<SlEvaluateFeatureFn> real_sl_evaluate_feature{};
std::atomic<SlSetTagFn> real_sl_set_tag{};
std::atomic<SlSetTagForFrameFn> real_sl_set_tag_for_frame{};
std::atomic<SlSetConstantsFn> real_sl_set_constants{};
std::atomic<SlGetFeatureFunctionFn> real_sl_get_feature_function{};
std::atomic<SlDlssSetOptionsFn> real_sl_dlss_set_options{};
SRWLOCK streamline_options_hook_lock = SRWLOCK_INIT;
std::atomic<void*> streamline_options_target{};
std::atomic<std::uint64_t> streamline_native_fallback_calls{};
std::atomic<bool> streamline_native_fallback_active{};
bool capture_streamline_options_target(void* target) noexcept;
void bootstrap_streamline_options_hook() noexcept;

struct D3D12GameView {
    const NgxHandle* handle{};
    std::uint32_t feature{1U};
    NgxOutputExtent output{};
    bool afw_native_history_stale{};
};

std::mutex d3d12_game_views_mutex;
std::deque<D3D12GameView> d3d12_game_views;

struct CachedSlTag {
    bool present{};
    SlResource resource{};
    SlResourceTag tag{};
};

SRWLOCK streamline_lock = SRWLOCK_INIT;
std::array<CachedSlTag, sl_tag_capacity> cached_sl_tags{};
SlViewportHandle cached_sl_viewport{};
bool has_cached_sl_viewport{};
bool cached_sl_frame_tagging{};
SlConstants cached_sl_constants{};
bool has_cached_sl_constants{};
struct NrViewportCache {
    SlViewportHandle viewport{};
    std::array<CachedSlTag, sl_tag_capacity> tags{};
    SlConstants constants{};
    std::uintptr_t constants_frame{}, tags_frame{};
    bool has_constants{}, frame_tagging{};
};
std::deque<NrViewportCache> nr_viewports;
NrViewportCache& nr_viewport_cache(const SlViewportHandle& viewport) {
    for (auto& cached : nr_viewports) if (cached.viewport.value == viewport.value) return cached;
    if (nr_viewports.size() >= 16U) nr_viewports.pop_front();
    nr_viewports.emplace_back();
    nr_viewports.back().viewport = viewport;
    nr_viewports.back().viewport.next = nullptr;
    return nr_viewports.back();
}
GazeProjectionCache streamline_gaze_projections; // Protected by streamline_lock.
SlDlssOptions cached_sl_options{};
SlViewportHandle cached_sl_options_viewport{};
bool has_cached_sl_options{};
std::atomic<std::uint32_t> applied_sl_output_width{};
std::atomic<std::uint32_t> applied_sl_output_height{};
std::atomic<bool> streamline_foveation_active{};
std::atomic<std::uint32_t> captured_d3d12_create_flags{};
std::atomic<bool> captured_d3d12_create_flags_valid{};
thread_local bool inside_streamline_evaluation{};
thread_local unsigned streamline_create_width{}, streamline_create_height{};
thread_local bool streamline_nr_history_reset{};

// Public AFW ABI: void __stdcall EvaluateFrameWarp(FrameWarpEvaluateParams&).
// A Win64 reference is passed as a pointer. Unknown binaries remain opaque.
// Verified callbacks can bind the live depth resource to its explicit eye.
using AfwEvaluateWarpFn = void(__stdcall*)(void*);
std::atomic<AfwEvaluateWarpFn> real_afw_evaluate_warp{};
std::atomic<bool> afw_known_warp_abi{};
void __stdcall hook_afw_evaluate_warp(void* parameters) {
    const auto original = real_afw_evaluate_warp.load(std::memory_order_acquire);
    if (!original) return;
    const auto metadata = afw_warp_metadata(parameters, afw_known_warp_abi.load(std::memory_order_acquire));
    if (metadata.eye < 2 && metadata.mode != 0) {
        AfwWarpPrefix prefix{};
        std::memcpy(&prefix, parameters, sizeof(prefix));
        if (prefix.input_framebuffer) {
            AfwFramebuffer input{};
            std::memcpy(&input, prefix.input_framebuffer, sizeof(input));
            afw_bind_depth_eye(metadata.eye, observe_native_resource(static_cast<ID3D12Resource*>(input.depth.resource)));
        }
    }
    original(parameters);
    afw_note_warp_call(metadata.eye, metadata.mode); // Late observation only; never predict a future eye.
}

void detect_afw_runtime() noexcept {
    if (afw_compatibility_enabled()) return;
    const auto module = GetModuleHandleW(L"PDAFWPlugin.dll");
    if (!module || !GetProcAddress(module, "EvaluateFrameWarp") ||
        !GetProcAddress(module, "InitDevice") || !GetProcAddress(module, "InitFrameWarp")) return;
    // Latch for this process. AFW's hooks also run during warmup and fallback.
    enable_afw_compatibility();
    log_info("AFW detected: coverage follows the manual/automatic coverage settings; game-output marker calibration remains active. DLSS hook path follows the startup setting. Warp activity is reported separately from DLL detection.");
}

void afw_private_succeeded(const NgxHandle* handle) {
    // Lower-hook private work leaves the native feature history stale. Reset
    // it on the next successful full-frame fallback evaluation.
    if (!d3d12_lower_hook_enabled()) return;
    std::lock_guard lock(d3d12_game_views_mutex);
    for (auto& view : d3d12_game_views)
        if (view.handle == handle) view.afw_native_history_stale = true;
}

struct AfwNativeResetScope {
    const NgxHandle* handle{};
    NgxParameters* parameters{};
    unsigned saved{};
    AfwNativeResetScope(const NgxHandle* h, const NgxParameters* p) : handle(h) {
        if (!protected_ngx_core_enabled() || !p) return;
        std::lock_guard lock(d3d12_game_views_mutex);
        for (const auto& view : d3d12_game_views) {
            if (view.handle == h && view.afw_native_history_stale && ngx_succeeded(p->Get("Reset", &saved))) {
                parameters = const_cast<NgxParameters*>(p);
                parameters->Set("Reset", 1U);
                break;
            }
        }
    }
    void complete(NgxResult result) {
        if (!parameters || !ngx_succeeded(result)) return;
        std::lock_guard lock(d3d12_game_views_mutex);
        for (auto& view : d3d12_game_views)
            if (view.handle == handle) view.afw_native_history_stale = false;
    }
    ~AfwNativeResetScope() { if (parameters) parameters->Set("Reset", saved); }
};
struct NrResetOverride {
    NgxParameters* parameters{};
    unsigned original{};
    explicit NrResetOverride(const NgxParameters* params) noexcept {
        if (params && streamline_nr_history_reset) {
            parameters = const_cast<NgxParameters*>(params);
            static_cast<void>(parameters->Get("Reset", &original));
            parameters->Set("Reset", 1U);
        }
    }
    ~NrResetOverride() { if (parameters) parameters->Set("Reset", original); }
};

struct StreamlineEvaluationScope {
    bool previous{};
    unsigned previous_width{}, previous_height{};
    StreamlineEvaluationScope(unsigned width = 0U, unsigned height = 0U) noexcept
        : previous(inside_streamline_evaluation),
          previous_width(streamline_create_width), previous_height(streamline_create_height) {
        inside_streamline_evaluation = true;
        streamline_create_width = width;
        streamline_create_height = height;
    }
    ~StreamlineEvaluationScope() {
        inside_streamline_evaluation = previous;
        streamline_create_width = previous_width;
        streamline_create_height = previous_height;
    }
};

struct InlineHook {
    std::byte* target{};
    std::array<std::byte, 14U> saved{};
    std::array<std::byte, 14U> patch{};
    bool active{};
};

CRITICAL_SECTION streamline_hook_lock{};
CRITICAL_SECTION streamline_evaluation_lock{};
std::atomic<bool> streamline_hook_lock_ready{};
std::atomic<bool> streamline_inline_mode{};
std::atomic<bool> streamline_inline_install_failed{};
// Which Streamline exports the inline hooks carry (kStreamlineImports bits).
// An export whose inline hook did not install keeps its import patch.
std::atomic<unsigned> streamline_inline_hooked{};
InlineHook inline_sl_evaluate{};
InlineHook inline_sl_set_tag{};
InlineHook inline_sl_set_tag_for_frame{};
InlineHook inline_sl_set_constants{};
InlineHook inline_sl_get_feature_function{};

std::atomic<std::uint64_t> hook_debug_sequence{};

std::atomic<PVOID> hook_debug_veh{};
wchar_t hook_debug_crash_log_path[MAX_PATH]{};

struct HookDebugUnicodeString {
    USHORT length{};
    USHORT maximum_length{};
    PWSTR buffer{};
};

struct HookDebugLdrDllNotificationEntry {
    ULONG flags{};
    const HookDebugUnicodeString* full_dll_name{};
    const HookDebugUnicodeString* base_dll_name{};
    PVOID dll_base{};
    ULONG size_of_image{};
};

union HookDebugLdrDllNotificationData {
    HookDebugLdrDllNotificationEntry loaded;
    HookDebugLdrDllNotificationEntry unloaded;
};

using HookDebugDllNotificationCallback = VOID (NTAPI*)(
    ULONG,
    const HookDebugLdrDllNotificationData*,
    PVOID
);
using HookDebugLdrRegisterDllNotificationFn = LONG (NTAPI*)(
    ULONG,
    HookDebugDllNotificationCallback,
    PVOID,
    PVOID*
);
using HookDebugLdrUnregisterDllNotificationFn = LONG (NTAPI*)(PVOID);

struct HookDebugLoaderEvent {
    std::atomic<bool> ready{};
    std::uint64_t sequence{};
    ULONG reason{};
    PVOID dll_base{};
    ULONG size_of_image{};
    wchar_t base_name[160]{};
};

constexpr std::size_t hook_debug_loader_event_capacity = 128U;
std::array<HookDebugLoaderEvent, hook_debug_loader_event_capacity>
    hook_debug_loader_events{};
std::atomic<std::uint64_t> hook_debug_loader_event_sequence{};
std::atomic<PVOID> hook_debug_loader_cookie{};

void initialize_hook_debug_crash_log_path() noexcept {
    hook_debug_crash_log_path[0] = L'\0';
    const auto length = GetTempPathW(
        static_cast<DWORD>(std::size(hook_debug_crash_log_path)),
        hook_debug_crash_log_path
    );
    constexpr wchar_t filename[] = L"CheekyFoveatedDLSS_crash.log";
    if (length == 0U || length >= std::size(hook_debug_crash_log_path)) {
        std::memcpy(
            hook_debug_crash_log_path,
            filename,
            sizeof(filename)
        );
        return;
    }
    const auto used = static_cast<std::size_t>(length);
    constexpr auto filename_chars = std::size(filename);
    if (used + filename_chars <= std::size(hook_debug_crash_log_path)) {
        std::memcpy(
            hook_debug_crash_log_path + used,
            filename,
            sizeof(filename)
        );
    }
}

void hook_debug_emergency_logf(const char* const format, ...) noexcept {
    // A hard per-process bound, including debugger output, even during fault storms.
    static std::atomic<unsigned> lines{};
    if (lines.fetch_add(1, std::memory_order_relaxed) >= 1024) return;
    char buffer[1024]{};
    va_list arguments;
    va_start(arguments, format);
    const auto count = std::vsnprintf(
        buffer,
        sizeof(buffer) - 3U,
        format,
        arguments
    );
    va_end(arguments);
    std::size_t length{};
    if (count < 0) {
        length = std::strlen(buffer);
    } else {
        length = (std::min)(
            static_cast<std::size_t>(count),
            sizeof(buffer) - 3U
        );
    }
    if (length == 0U) return;
    if (buffer[length - 1U] != '\n') buffer[length++] = '\r', buffer[length++] = '\n';
    buffer[length] = '\0';
    OutputDebugStringA(buffer);
    if (hook_debug_crash_log_path[0] == L'\0') return;
    const auto file = CreateFileW(
        hook_debug_crash_log_path,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER existing{};
    if (GetFileSizeEx(file, &existing) && existing.QuadPart >= 8LL*1024*1024) { CloseHandle(file); return; }
    DWORD written{};
    static_cast<void>(WriteFile(
        file,
        buffer,
        static_cast<DWORD>(length),
        &written,
        nullptr
    ));
    CloseHandle(file);
}

[[nodiscard]] bool hook_debug_interesting_exception(
    const DWORD code
) noexcept {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        case EXCEPTION_STACK_OVERFLOW:
            return true;
        default:
            return false;
    }
}

LONG CALLBACK hook_debug_exception_handler(
    EXCEPTION_POINTERS* const pointers
) noexcept {
    if (pointers == nullptr || pointers->ExceptionRecord == nullptr ||
        pointers->ContextRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const auto* const record = pointers->ExceptionRecord;
    if (!hook_debug_interesting_exception(record->ExceptionCode)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    static thread_local bool reporting{};
    if (reporting) return EXCEPTION_CONTINUE_SEARCH;
    reporting = true;
    struct ReportingReset { bool& flag; ~ReportingReset() { flag = false; } } reset{reporting};

    // First-chance exceptions may be handled by the application's SEH probes.
    // UEVR's guarded UObject candidate checks can generate these continuously.
    // Never turn those probes into unbounded synchronous log/stack-walk work,
    // even when the addon's rendering is disabled. Saturate rather than wrap.
    static std::atomic<unsigned int> reports{0U};
    constexpr unsigned int report_limit = 8U;
    auto report_count = reports.load(std::memory_order_relaxed);
    do {
        if (report_count >= report_limit) return EXCEPTION_CONTINUE_SEARCH;
    } while (!reports.compare_exchange_weak(
        report_count, report_count + 1U, std::memory_order_relaxed));
    if (report_count + 1U == report_limit) {
        hook_debug_emergency_logf(
            "HOOKDBG first-chance report limit reached; subsequent exceptions pass through without logging");
    }

    const auto* const context = pointers->ContextRecord;
    void* instruction{};
    std::uintptr_t stack_pointer{};
    std::uintptr_t frame_pointer{};
#if defined(_M_X64) || defined(__x86_64__)
    instruction = reinterpret_cast<void*>(context->Rip);
    stack_pointer = static_cast<std::uintptr_t>(context->Rsp);
    frame_pointer = static_cast<std::uintptr_t>(context->Rbp);
#elif defined(_M_IX86) || defined(__i386__)
    instruction = reinterpret_cast<void*>(context->Eip);
    stack_pointer = static_cast<std::uintptr_t>(context->Esp);
    frame_pointer = static_cast<std::uintptr_t>(context->Ebp);
#endif

    MEMORY_BASIC_INFORMATION memory{};
    const auto queried = instruction != nullptr
        ? VirtualQuery(instruction, &memory, sizeof(memory))
        : 0U;
    hook_debug_emergency_logf(
        "HOOKDBG EXCEPTION first_chance code=0x%08lX flags=0x%08lX tid=%lu address=%p rip=%p rsp=%p rbp=%p allocBase=%p regionBase=%p protect=0x%08lX state=0x%08lX",
        static_cast<unsigned long>(record->ExceptionCode),
        static_cast<unsigned long>(record->ExceptionFlags),
        static_cast<unsigned long>(GetCurrentThreadId()),
        record->ExceptionAddress,
        instruction,
        reinterpret_cast<void*>(stack_pointer),
        reinterpret_cast<void*>(frame_pointer),
        queried != 0U ? memory.AllocationBase : nullptr,
        queried != 0U ? memory.BaseAddress : nullptr,
        queried != 0U ? static_cast<unsigned long>(memory.Protect) : 0UL,
        queried != 0U ? static_cast<unsigned long>(memory.State) : 0UL
    );
    if ((record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
         record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
        record->NumberParameters >= 2U) {
        hook_debug_emergency_logf(
            "HOOKDBG EXCEPTION memory operation=%llu target=%p extra=0x%llX",
            static_cast<unsigned long long>(record->ExceptionInformation[0]),
            reinterpret_cast<void*>(record->ExceptionInformation[1]),
            record->NumberParameters >= 3U
                ? static_cast<unsigned long long>(record->ExceptionInformation[2])
                : 0ULL
        );
    }
    for (const auto& event : hook_debug_loader_events) {
        if (!event.ready.load(std::memory_order_acquire)) continue;
        hook_debug_emergency_logf(
            "HOOKDBG EXCEPTION pending-loader-event seq=%llu action=%s name=%ls base=%p size=%lu",
            static_cast<unsigned long long>(event.sequence),
            event.reason == 1U ? "LOAD" : "UNLOAD",
            event.base_name[0] != L'\0' ? event.base_name : L"<unknown>",
            event.dll_base,
            static_cast<unsigned long>(event.size_of_image)
        );
    }

    if (record->ExceptionCode != EXCEPTION_STACK_OVERFLOW) {
        void* frames[16]{};
        const auto count = CaptureStackBackTrace(
            0U,
            static_cast<DWORD>(std::size(frames)),
            frames,
            nullptr
        );
        for (USHORT index{}; index < count; ++index) {
            hook_debug_emergency_logf(
                "HOOKDBG EXCEPTION handler-stack[%u]=%p",
                static_cast<unsigned int>(index),
                frames[index]
            );
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

VOID NTAPI hook_debug_loader_notification(
    const ULONG reason,
    const HookDebugLdrDllNotificationData* const data,
    PVOID
) noexcept {
    if (data == nullptr || (reason != 1U && reason != 2U)) return;
    const auto sequence = hook_debug_loader_event_sequence.fetch_add(
        1U,
        std::memory_order_relaxed
    );
    auto& event = hook_debug_loader_events[
        sequence % hook_debug_loader_events.size()
    ];
    event.ready.store(false, std::memory_order_release);
    const auto& entry = reason == 1U ? data->loaded : data->unloaded;
    event.sequence = sequence;
    event.reason = reason;
    event.dll_base = entry.dll_base;
    event.size_of_image = entry.size_of_image;
    event.base_name[0] = L'\0';
    if (entry.base_dll_name != nullptr &&
        entry.base_dll_name->buffer != nullptr) {
        const auto characters = (std::min)(
            static_cast<std::size_t>(entry.base_dll_name->length / sizeof(wchar_t)),
            std::size(event.base_name) - 1U
        );
        std::memcpy(
            event.base_name,
            entry.base_dll_name->buffer,
            characters * sizeof(wchar_t)
        );
        event.base_name[characters] = L'\0';
    }
    event.ready.store(true, std::memory_order_release);
}

void drain_hook_debug_loader_events() noexcept {
    for (auto& event : hook_debug_loader_events) {
        if (!event.ready.exchange(false, std::memory_order_acq_rel)) continue;
        trace_event(
            "HOOKDBG DLL %s seq=%llu name=%ls base=%p size=%lu",
            event.reason == 1U ? "LOAD" : "UNLOAD",
            static_cast<unsigned long long>(event.sequence),
            event.base_name[0] != L'\0' ? event.base_name : L"<unknown>",
            event.dll_base,
            static_cast<unsigned long>(event.size_of_image)
        );
    }
}

void install_hook_debug_diagnostics() noexcept {
    initialize_hook_debug_crash_log_path();
    const auto veh = AddVectoredExceptionHandler(
        1UL,
        &hook_debug_exception_handler
    );
    hook_debug_veh.store(veh, std::memory_order_release);
    trace_event(
        "HOOKDBG crash diagnostics VEH=%p emergency_log=%ls",
        veh,
        hook_debug_crash_log_path[0] != L'\0'
            ? hook_debug_crash_log_path
            : L"<disabled>"
    );

    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto register_notification = ntdll != nullptr
        ? reinterpret_cast<HookDebugLdrRegisterDllNotificationFn>(
            GetProcAddress(ntdll, "LdrRegisterDllNotification")
        )
        : nullptr;
    if (register_notification == nullptr) {
        trace_event("HOOKDBG DLL notification registration unavailable");
        return;
    }
    PVOID cookie{};
    const auto status = register_notification(
        0U,
        &hook_debug_loader_notification,
        nullptr,
        &cookie
    );
    if (status >= 0) {
        hook_debug_loader_cookie.store(cookie, std::memory_order_release);
    }
    trace_event(
        "HOOKDBG DLL notification register status=0x%08lX cookie=%p",
        static_cast<unsigned long>(status),
        cookie
    );
}

void uninstall_hook_debug_diagnostics() noexcept {
    const auto cookie = hook_debug_loader_cookie.exchange(
        nullptr,
        std::memory_order_acq_rel
    );
    if (cookie != nullptr) {
        const auto ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto unregister_notification = ntdll != nullptr
            ? reinterpret_cast<HookDebugLdrUnregisterDllNotificationFn>(
                GetProcAddress(ntdll, "LdrUnregisterDllNotification")
            )
            : nullptr;
        if (unregister_notification != nullptr) {
            const auto status = unregister_notification(cookie);
            trace_event(
                "HOOKDBG DLL notification unregister status=0x%08lX cookie=%p",
                static_cast<unsigned long>(status),
                cookie
            );
        }
    }
    drain_hook_debug_loader_events();
    const auto veh = hook_debug_veh.exchange(nullptr, std::memory_order_acq_rel);
    if (veh != nullptr) {
        static_cast<void>(RemoveVectoredExceptionHandler(veh));
        trace_event("HOOKDBG crash diagnostics VEH removed=%p", veh);
    }
}

void trace_pointer_context(const char* const label, const void* const pointer) noexcept {
    MEMORY_BASIC_INFORMATION memory{};
    wchar_t module_path[MAX_PATH]{};
    HMODULE module{};
    const auto query = pointer != nullptr
        ? VirtualQuery(pointer, &memory, sizeof(memory))
        : 0U;
    if (pointer != nullptr) {
        static_cast<void>(GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(pointer),
            &module
        ));
        if (module != nullptr) {
            static_cast<void>(GetModuleFileNameW(
                module, module_path, static_cast<DWORD>(MAX_PATH)
            ));
        }
    }
    trace_event(
        "HOOKDBG ptr label=%s ptr=%p module=%p path=%ls vq=%zu base=%p size=%zu state=0x%08X protect=0x%08X type=0x%08X",
        label != nullptr ? label : "?",
        pointer,
        module,
        module_path[0] != L'\0' ? module_path : L"<unknown>",
        static_cast<std::size_t>(query),
        query != 0U ? memory.BaseAddress : nullptr,
        query != 0U ? static_cast<std::size_t>(memory.RegionSize) : 0U,
        query != 0U ? memory.State : 0U,
        query != 0U ? memory.Protect : 0U,
        query != 0U ? memory.Type : 0U
    );
    const auto pointer_address = reinterpret_cast<std::uintptr_t>(pointer);
    const auto region_base = reinterpret_cast<std::uintptr_t>(memory.BaseAddress);
    const auto region_end = region_base + static_cast<std::uintptr_t>(memory.RegionSize);
    const bool readable_bytes = query != 0U && memory.State == MEM_COMMIT &&
        pointer != nullptr && (memory.Protect & PAGE_GUARD) == 0U &&
        (memory.Protect & PAGE_NOACCESS) == 0U && pointer_address <= region_end &&
        region_end - pointer_address >= 16U;
    if (readable_bytes) {
        const auto* const bytes = static_cast<const unsigned char*>(pointer);
        trace_event(
            "HOOKDBG bytes label=%s ptr=%p %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",
            label != nullptr ? label : "?", pointer,
            bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
            bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]
        );
    }
}

[[nodiscard]] bool write_inline_code(
    void* const destination,
    const void* const source,
    const std::size_t size
) noexcept {
    const auto seq = hook_debug_sequence.fetch_add(1U, std::memory_order_relaxed);
    trace_event(
        "HOOKDBG write[%llu] begin dst=%p src=%p size=%zu tid=%lu",
        static_cast<unsigned long long>(seq), destination, source, size,
        static_cast<unsigned long>(GetCurrentThreadId())
    );
    DWORD old_protection{};
    if (!VirtualProtect(
            destination,
            size,
            PAGE_EXECUTE_READWRITE,
            &old_protection
        )) {
        trace_event(
            "HOOKDBG write[%llu] VirtualProtect RWX FAILED err=%lu",
            static_cast<unsigned long long>(seq),
            static_cast<unsigned long>(GetLastError())
        );
        return false;
    }
    trace_event(
        "HOOKDBG write[%llu] RWX ok oldProtect=0x%08X memcpy begin",
        static_cast<unsigned long long>(seq), old_protection
    );
    std::memcpy(destination, source, size);
    trace_event(
        "HOOKDBG write[%llu] memcpy end restore-protect begin",
        static_cast<unsigned long long>(seq)
    );
    DWORD ignored{};
    const auto restored = VirtualProtect(
        destination,
        size,
        old_protection,
        &ignored
    );
    trace_event(
        "HOOKDBG write[%llu] restore-protect=%s err=%lu flush begin",
        static_cast<unsigned long long>(seq), restored ? "yes" : "NO",
        restored ? 0UL : static_cast<unsigned long>(GetLastError())
    );
    const auto flushed = FlushInstructionCache(
        GetCurrentProcess(),
        destination,
        size
    );
    trace_event(
        "HOOKDBG write[%llu] end flush=%s err=%lu",
        static_cast<unsigned long long>(seq), flushed ? "yes" : "NO",
        flushed ? 0UL : static_cast<unsigned long>(GetLastError())
    );
    return true;
}

[[nodiscard]] bool install_inline_hook(
    InlineHook& hook,
    void* const target,
    void* const detour
) noexcept {
    trace_event("HOOKDBG install-inline begin hook=%p target=%p detour=%p active=%s tid=%lu", &hook, target, detour, hook.active ? "yes" : "no", static_cast<unsigned long>(GetCurrentThreadId()));
    if (target == nullptr || detour == nullptr || hook.active) {
        trace_event("HOOKDBG install-inline rejected hook=%p target=%p detour=%p active=%s", &hook, target, detour, hook.active ? "yes" : "no");
        return false;
    }
    trace_pointer_context("inline-target-before", target);
    hook.target = static_cast<std::byte*>(target);
    std::memcpy(hook.saved.data(), hook.target, hook.saved.size());
    hook.patch[0U] = std::byte{0xFF};
    hook.patch[1U] = std::byte{0x25};
    hook.patch[2U] = std::byte{};
    hook.patch[3U] = std::byte{};
    hook.patch[4U] = std::byte{};
    hook.patch[5U] = std::byte{};
    std::memcpy(
        hook.patch.data() + 6U,
        &detour,
        sizeof(detour)
    );
    // Publish a callable hook state before the entry point becomes reachable.
    // A thread entering immediately after the write can then forward safely.
    hook.active = true;
    if (!write_inline_code(
            hook.target,
            hook.patch.data(),
            hook.patch.size()
        )) {
        trace_event("HOOKDBG install-inline WRITE FAILED hook=%p target=%p", &hook, hook.target);
        hook.active = false;
        hook.target = nullptr;
        return false;
    }
    trace_pointer_context("inline-target-after", hook.target);
    trace_event("HOOKDBG install-inline success hook=%p target=%p detour=%p", &hook, hook.target, detour);
    return true;
}

void remove_inline_hook(InlineHook& hook) noexcept {
    if (hook.active && hook.target != nullptr) {
        static_cast<void>(write_inline_code(
            hook.target,
            hook.saved.data(),
            hook.saved.size()
        ));
    }
}

void restore_inline_hook(InlineHook& hook) noexcept {
    if (hook.active && hook.target != nullptr) {
        static_cast<void>(write_inline_code(
            hook.target,
            hook.patch.data(),
            hook.patch.size()
        ));
    }
}

template <typename Function, typename... Arguments>
auto forward_inline(
    const char* const name,
    InlineHook& hook,
    Arguments... arguments
) noexcept -> decltype(reinterpret_cast<Function>(hook.target)(arguments...)) {
    const auto seq = hook_debug_sequence.fetch_add(1U, std::memory_order_relaxed);
    trace_event(
        "HOOKDBG forward[%llu] %s ENTER hook=%p target=%p active=%s tid=%lu",
        static_cast<unsigned long long>(seq), name, &hook, hook.target,
        hook.active ? "yes" : "no", static_cast<unsigned long>(GetCurrentThreadId())
    );
    trace_event("HOOKDBG forward[%llu] %s wait-lock", static_cast<unsigned long long>(seq), name);
    EnterCriticalSection(&streamline_hook_lock);
    trace_event("HOOKDBG forward[%llu] %s got-lock remove begin", static_cast<unsigned long long>(seq), name);
    remove_inline_hook(hook);
    trace_event("HOOKDBG forward[%llu] %s remove end ORIGINAL CALL BEGIN target=%p", static_cast<unsigned long long>(seq), name, hook.target);
    const auto result = reinterpret_cast<Function>(hook.target)(arguments...);
    trace_event("HOOKDBG forward[%llu] %s ORIGINAL CALL END result=0x%08X restore begin", static_cast<unsigned long long>(seq), name, static_cast<unsigned int>(result));
    restore_inline_hook(hook);
    trace_event("HOOKDBG forward[%llu] %s restore end unlock", static_cast<unsigned long long>(seq), name);
    LeaveCriticalSection(&streamline_hook_lock);
    trace_event("HOOKDBG forward[%llu] %s EXIT", static_cast<unsigned long long>(seq), name);
    return result;
}

std::uint32_t forward_sl_evaluate_feature(
    const std::uint32_t feature,
    const void* const frame,
    const void* const* const inputs,
    const std::uint32_t input_count,
    void* const command_buffer
) {
    return forward_inline<SlEvaluateFeatureFn>(
        "slEvaluateFeature",
        inline_sl_evaluate,
        feature,
        frame,
        inputs,
        input_count,
        command_buffer
    );
}

std::uint32_t forward_sl_set_tag(
    const void* const viewport,
    const void* const tags,
    const std::uint32_t count,
    void* const command_buffer
) {
    return forward_inline<SlSetTagFn>(
        "slSetTag",
        inline_sl_set_tag,
        viewport,
        tags,
        count,
        command_buffer
    );
}

std::uint32_t forward_sl_set_tag_for_frame(
    const void* const frame,
    const void* const viewport,
    const void* const tags,
    const std::uint32_t count,
    void* const command_buffer
) {
    return forward_inline<SlSetTagForFrameFn>(
        "slSetTagForFrame",
        inline_sl_set_tag_for_frame,
        frame,
        viewport,
        tags,
        count,
        command_buffer
    );
}

std::uint32_t forward_sl_set_constants(
    const void* const values,
    const void* const frame,
    const void* const viewport
) {
    return forward_inline<SlSetConstantsFn>(
        "slSetConstants",
        inline_sl_set_constants,
        values,
        frame,
        viewport
    );
}

std::uint32_t forward_sl_get_feature_function(
    const std::uint32_t feature,
    const char* const name,
    void** const function
) {
    return forward_inline<SlGetFeatureFunctionFn>(
        "slGetFeatureFunction",
        inline_sl_get_feature_function,
        feature,
        name,
        function
    );
}

struct PatchedSlot {
    void** slot{};
    void* original{};
};

constexpr std::size_t maximum_patched_slots = 8192U;
std::array<PatchedSlot, maximum_patched_slots> patched_slots{};
std::size_t patched_slot_count{};
SRWLOCK patch_lock = SRWLOCK_INIT;
std::atomic<HANDLE> stop_event{};
std::atomic<HANDLE> worker_thread{};
std::atomic<bool> started{};
std::atomic<bool> minhook_initialized{};
std::atomic<bool> early_loader_interception{};
constexpr std::size_t maximum_direct_hooks = 160U;
std::array<void*, maximum_direct_hooks> direct_hook_targets{};
std::array<void*, maximum_direct_hooks> direct_hook_originals{};
std::size_t direct_hook_count{};
SRWLOCK direct_hook_lock = SRWLOCK_INIT;

// Late NGX runtimes can be transient during game startup. Do not patch a
// newly observed runtime from the worker until the same HMODULE survives three
// consecutive scans. Runtimes present during initial add-on startup are
// admitted immediately.
struct RuntimeStability {
    HMODULE module{};
    std::uint32_t consecutive_scans{};
    bool admitted{};
};

constexpr std::uint32_t runtime_stability_required_scans = 3U;
RuntimeStability public_runtime_stability{};
RuntimeStability core_runtime_stability{};
SRWLOCK runtime_stability_lock = SRWLOCK_INIT;

constexpr std::size_t d3d11_dlss_timing_slot_count = 4U;

enum class D3D11DlssTimingKind {
    foveated,
    native,
    native_peripheral,
};

struct D3D11DlssTimingSlot {
    ID3D11Query* disjoint{};
    ID3D11Query* begin{};
    ID3D11Query* end{};
    D3D11DlssTimingKind kind{D3D11DlssTimingKind::native};
    bool pending{};
    bool recording{};
};

struct D3D11DlssTimer {
    ID3D11DeviceContext* context{};
    std::array<D3D11DlssTimingSlot, d3d11_dlss_timing_slot_count> slots{};
    std::size_t next_slot{};
};

std::mutex d3d11_dlss_timing_mutex;
std::deque<D3D11DlssTimer> d3d11_dlss_timers;

void release_d3d11_dlss_timing_slot(
    D3D11DlssTimingSlot& slot
) noexcept {
    if (slot.end != nullptr) slot.end->Release();
    if (slot.begin != nullptr) slot.begin->Release();
    if (slot.disjoint != nullptr) slot.disjoint->Release();
    slot = {};
}

void release_d3d11_dlss_timers() noexcept {
    std::lock_guard lock(d3d11_dlss_timing_mutex);
    for (auto& timer : d3d11_dlss_timers) {
        for (auto& slot : timer.slots) {
            release_d3d11_dlss_timing_slot(slot);
        }
        if (timer.context != nullptr) timer.context->Release();
    }
    d3d11_dlss_timers.clear();
}

void resolve_d3d11_dlss_timing(
    ID3D11DeviceContext* const context,
    D3D11DlssTimingSlot& slot
) noexcept {
    if (!slot.pending) return;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
    std::uint64_t begin{};
    std::uint64_t end{};
    const auto disjoint_result = context->GetData(
        slot.disjoint, &disjoint, sizeof(disjoint),
        D3D11_ASYNC_GETDATA_DONOTFLUSH
    );
    const auto begin_result = context->GetData(
        slot.begin, &begin, sizeof(begin),
        D3D11_ASYNC_GETDATA_DONOTFLUSH
    );
    const auto end_result = context->GetData(
        slot.end, &end, sizeof(end),
        D3D11_ASYNC_GETDATA_DONOTFLUSH
    );
    if (disjoint_result == S_FALSE || begin_result == S_FALSE ||
        end_result == S_FALSE) {
        return;
    }
    slot.pending = false;
    if (FAILED(disjoint_result) || FAILED(begin_result) || FAILED(end_result) ||
        disjoint.Disjoint || disjoint.Frequency == 0U || end < begin) {
        return;
    }
    const auto milliseconds = static_cast<float>(
        static_cast<double>(end - begin) * 1000.0 /
        static_cast<double>(disjoint.Frequency)
    );
    if (slot.kind == D3D11DlssTimingKind::foveated) {
        diagnostic_note_foveated_dlss_gpu_time(milliseconds);
    } else if(slot.kind==D3D11DlssTimingKind::native_peripheral){
        diagnostic_note_native_peripheral_dlss_gpu_time(DiagnosticApi::d3d11,milliseconds);
    } else {
        diagnostic_note_native_dlss_gpu_time(milliseconds);
    }
}

[[nodiscard]] D3D11DlssTimer* find_or_create_d3d11_dlss_timer(
    ID3D11DeviceContext* const context
) noexcept {
    for (auto& timer : d3d11_dlss_timers) {
        if (timer.context == context) return &timer;
    }
    ID3D11Device* device{};
    context->GetDevice(&device);
    if (device == nullptr) return nullptr;
    D3D11DlssTimer created{};
    created.context = context;
    created.context->AddRef();
    const D3D11_QUERY_DESC disjoint_desc{
        D3D11_QUERY_TIMESTAMP_DISJOINT, 0U
    };
    const D3D11_QUERY_DESC timestamp_desc{D3D11_QUERY_TIMESTAMP, 0U};
    HRESULT result = S_OK;
    for (auto& slot : created.slots) {
        result = device->CreateQuery(&disjoint_desc, &slot.disjoint);
        if (SUCCEEDED(result)) {
            result = device->CreateQuery(&timestamp_desc, &slot.begin);
        }
        if (SUCCEEDED(result)) {
            result = device->CreateQuery(&timestamp_desc, &slot.end);
        }
        if (FAILED(result)) break;
    }
    device->Release();
    if (FAILED(result)) {
        for (auto& slot : created.slots) {
            release_d3d11_dlss_timing_slot(slot);
        }
        created.context->Release();
        return nullptr;
    }
    d3d11_dlss_timers.push_back(created);
    return &d3d11_dlss_timers.back();
}

struct D3D11DlssTimingScope {
    ID3D11DeviceContext* context{};
    D3D11DlssTimingSlot* slot{};
    D3D11DlssTimingKind kind{D3D11DlssTimingKind::native};

    D3D11DlssTimingScope(
        ID3D11DeviceContext* const in_context,
        const D3D11DlssTimingKind in_kind
    ) noexcept : context(in_context), kind(in_kind) {
        if (context == nullptr ||
            context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
            return;
        }
        const auto metric = kind == D3D11DlssTimingKind::foveated
            ? DiagnosticGpuTiming::foveated_dlss
            : kind==D3D11DlssTimingKind::native_peripheral?DiagnosticGpuTiming::native_peripheral_dlss:DiagnosticGpuTiming::native_dlss;
        if (!diagnostic_should_sample_gpu_time(metric)) return;
        std::lock_guard lock(d3d11_dlss_timing_mutex);
        auto* const timer = find_or_create_d3d11_dlss_timer(context);
        if (timer == nullptr) return;
        for (std::size_t offset{}; offset < timer->slots.size(); ++offset) {
            const auto index = (timer->next_slot + offset) % timer->slots.size();
            auto& candidate = timer->slots[index];
            resolve_d3d11_dlss_timing(context, candidate);
            if (candidate.pending || candidate.recording) continue;
            timer->next_slot = (index + 1U) % timer->slots.size();
            candidate.recording = true;
            candidate.kind = kind;
            context->Begin(candidate.disjoint);
            context->End(candidate.begin);
            slot = &candidate;
            break;
        }
    }

    void finish() noexcept {
        if (context == nullptr || slot == nullptr) return;
        std::lock_guard lock(d3d11_dlss_timing_mutex);
        context->End(slot->end);
        context->End(slot->disjoint);
        slot->recording = false;
        slot->pending = true;
        slot = nullptr;
    }

    ~D3D11DlssTimingScope() { finish(); }
};

constexpr std::size_t d3d12_nr_timing_slot_count = 24U;

enum class D3D12TimingKind : std::uint32_t {
    full_nr,
    foveated_nr,
    before_full_nr, before_foveated_nr,
    before_pipeline, after_pipeline,
    peripheral_dlaa,
    foveated_dlss,
    native_dlss,
    native_peripheral_dlss,
};

struct D3D12NrTimingSlot {
    ID3D12Fence* fence{};
    ID3D12GraphicsCommandList* command_list{};
    ID3D12CommandQueue* queue{};
    std::uint64_t list_identity{};
    std::uint64_t next_fence_value{};
    std::uint64_t fence_value{};
    std::uint64_t timestamp_frequency{};
    D3D12TimingKind kind{D3D12TimingKind::full_nr};
    bool publish{};
    bool pending{};
    bool recording{};
};

struct D3D12NrTimer {
    ID3D12Device* device{};
    ID3D12QueryHeap* query_heap{};
    ID3D12Resource* readback{};
    std::array<D3D12NrTimingSlot, d3d12_nr_timing_slot_count> slots{};
    std::size_t next_slot{};
};

std::mutex d3d12_nr_timing_mutex;
std::deque<D3D12NrTimer> d3d12_nr_timers;
GpuTimingStatus timing_status;
constexpr GUID timing_identity_key{0xdb90124e, 0x2a6f, 0x4291, {0x8c,0x76,0x3b,0x9e,0x41,0x11,0x4d,0x7f}};
// Called under the timing mutex. Object private data follows forwarding graphics
// wrappers to their native list, unlike the wrapper's interface pointer.
std::uint64_t timing_list_identity(ID3D12GraphicsCommandList* list, bool create) noexcept {
    std::uint64_t identity{}; UINT bytes = sizeof(identity);
    if (SUCCEEDED(list->GetPrivateData(timing_identity_key, &bytes, &identity)) && bytes == sizeof(identity) && identity) return identity;
    if (!create) return 0;
    static std::uint64_t next_identity{};
    identity = ++next_identity;
    const auto hr = list->SetPrivateData(timing_identity_key, sizeof(identity), &identity);
    if (FAILED(hr)) { ++timing_status.failures; timing_status.last_error = hr; return 0; }
    return identity;
}

void release_d3d12_nr_timing_slot(D3D12NrTimingSlot& slot) noexcept {
    if (slot.queue != nullptr) slot.queue->Release();
    if (slot.command_list != nullptr) slot.command_list->Release();
    if (slot.fence != nullptr) slot.fence->Release();
    slot = {};
}

void release_d3d12_nr_timers() noexcept {
    std::lock_guard lock(d3d12_nr_timing_mutex);
    for (auto& timer : d3d12_nr_timers) {
        for (auto& slot : timer.slots) release_d3d12_nr_timing_slot(slot);
        if (timer.readback != nullptr) timer.readback->Release();
        if (timer.query_heap != nullptr) timer.query_heap->Release();
        if (timer.device != nullptr) timer.device->Release();
    }
    d3d12_nr_timers.clear();
}

void resolve_d3d12_nr_timing(
    D3D12NrTimer& timer,
    D3D12NrTimingSlot& slot,
    const std::size_t slot_index
) noexcept {
    if (!slot.pending || slot.fence_value == 0U ||
        slot.fence == nullptr ||
        slot.fence->GetCompletedValue() < slot.fence_value) {
        return;
    }
    const auto byte_offset = sizeof(std::uint64_t) * 2U * slot_index;
    const D3D12_RANGE read_range{
        byte_offset,
        byte_offset + sizeof(std::uint64_t) * 2U
    };
    void* mapped{};
    ++timing_status.completed;
    const auto map_result = timer.readback->Map(0U, &read_range, &mapped);
    if (SUCCEEDED(map_result) &&
        mapped != nullptr) {
        const auto* const timestamps = reinterpret_cast<const std::uint64_t*>(
            static_cast<const std::byte*>(mapped) + byte_offset
        );
        const auto begin = timestamps[0U];
        const auto end = timestamps[1U];
        const D3D12_RANGE written_range{0U, 0U};
        timer.readback->Unmap(0U, &written_range);
        if (slot.publish && slot.timestamp_frequency != 0U && end >= begin) {
            const auto milliseconds = static_cast<float>(
                static_cast<double>(end - begin) * 1000.0 /
                static_cast<double>(slot.timestamp_frequency)
            );
            if (milliseconds > 0) ++timing_status.published;
            if (slot.kind == D3D12TimingKind::before_pipeline || slot.kind == D3D12TimingKind::after_pipeline) {
                diagnostic_note_pipeline_gpu_time(DiagnosticApi::d3d12, milliseconds,
                    slot.kind == D3D12TimingKind::before_pipeline);
            } else if (slot.kind == D3D12TimingKind::peripheral_dlaa) {
                diagnostic_note_peripheral_dlaa_gpu_time(
                    DiagnosticApi::d3d12, milliseconds
                );
            } else if(slot.kind==D3D12TimingKind::native_peripheral_dlss){
                diagnostic_note_native_peripheral_dlss_gpu_time(DiagnosticApi::d3d12,milliseconds);
            } else if (slot.kind == D3D12TimingKind::foveated_dlss ||
                       slot.kind == D3D12TimingKind::native_dlss) {
                diagnostic_note_d3d12_dlss_gpu_time(
                    milliseconds, slot.kind == D3D12TimingKind::foveated_dlss
                );
            } else {
                diagnostic_note_dlss_nr_gpu_time(
                    DiagnosticApi::d3d12,
                    milliseconds,
                    slot.kind == D3D12TimingKind::foveated_nr || slot.kind == D3D12TimingKind::before_foveated_nr,
                    slot.kind == D3D12TimingKind::before_full_nr || slot.kind == D3D12TimingKind::before_foveated_nr
                );
            }
        }
    } else { ++timing_status.failures; timing_status.last_error = map_result; }
    slot.fence_value = 0U;
    slot.timestamp_frequency = 0U;
    slot.publish = false;
    slot.pending = false;
}

[[nodiscard]] D3D12NrTimer* find_or_create_d3d12_nr_timer(
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    ID3D12Device* device{};
    if (command_list == nullptr ||
        FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))) ||
        device == nullptr) {
        return nullptr;
    }
    for (auto& timer : d3d12_nr_timers) {
        if (timer.device == device) {
            device->Release();
            return &timer;
        }
    }

    D3D12NrTimer created{};
    created.device = device;
    D3D12_QUERY_HEAP_DESC query_desc{};
    query_desc.Count = static_cast<UINT>(d3d12_nr_timing_slot_count * 2U);
    query_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    auto result = device->CreateQueryHeap(
        &query_desc, IID_PPV_ARGS(&created.query_heap)
    );

    D3D12_HEAP_PROPERTIES heap_properties{};
    heap_properties.Type = D3D12_HEAP_TYPE_READBACK;
    heap_properties.CreationNodeMask = 1U;
    heap_properties.VisibleNodeMask = 1U;
    D3D12_RESOURCE_DESC resource_desc{};
    resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resource_desc.Width = sizeof(std::uint64_t) *
        d3d12_nr_timing_slot_count * 2U;
    resource_desc.Height = 1U;
    resource_desc.DepthOrArraySize = 1U;
    resource_desc.MipLevels = 1U;
    resource_desc.SampleDesc.Count = 1U;
    resource_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (SUCCEEDED(result)) {
        result = device->CreateCommittedResource(
            &heap_properties,
            D3D12_HEAP_FLAG_NONE,
            &resource_desc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(&created.readback)
        );
    }
    if (SUCCEEDED(result)) {
        for (auto& slot : created.slots) {
            result = device->CreateFence(
                0U, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slot.fence)
            );
            if (FAILED(result)) break;
        }
    }
    if (FAILED(result)) {
        ++timing_status.failures; timing_status.last_error = result;
        for (auto& slot : created.slots) release_d3d12_nr_timing_slot(slot);
        if (created.readback != nullptr) created.readback->Release();
        if (created.query_heap != nullptr) created.query_heap->Release();
        created.device->Release();
        return nullptr;
    }
    d3d12_nr_timers.push_back(created);
    return &d3d12_nr_timers.back();
}

struct D3D12NrTimingScope {
    ID3D12GraphicsCommandList* command_list{};
    D3D12NrTimer* timer{};
    D3D12NrTimingSlot* slot{};
    std::size_t slot_index{};
    bool foveated{};

    D3D12NrTimingScope(
        ID3D12GraphicsCommandList* const in_command_list,
        const bool in_foveated,
        const bool before = false
    ) noexcept : command_list(in_command_list), foveated(in_foveated) {
        const auto metric = before
            ? (foveated ? DiagnosticGpuTiming::d3d12_before_foveated_nr : DiagnosticGpuTiming::d3d12_before_full_nr)
            : foveated
            ? DiagnosticGpuTiming::d3d12_foveated_dlss_nr
            : DiagnosticGpuTiming::d3d12_full_dlss_nr;
        if (command_list == nullptr ||
            !diagnostic_should_sample_gpu_time(metric)) {
            return;
        }
        std::lock_guard lock(d3d12_nr_timing_mutex);
        timer = find_or_create_d3d12_nr_timer(command_list);
        if (timer == nullptr) return;
        for (std::size_t index{}; index < timer->slots.size(); ++index) {
            resolve_d3d12_nr_timing(*timer, timer->slots[index], index);
        }
        for (std::size_t offset{}; offset < timer->slots.size(); ++offset) {
            const auto index = (timer->next_slot + offset) % timer->slots.size();
            auto& candidate = timer->slots[index];
            if (candidate.pending || candidate.recording) continue;
            timer->next_slot = (index + 1U) % timer->slots.size();
            candidate.recording = true;
            candidate.kind = before
                ? (foveated ? D3D12TimingKind::before_foveated_nr : D3D12TimingKind::before_full_nr)
                : foveated
                ? D3D12TimingKind::foveated_nr
                : D3D12TimingKind::full_nr;
            slot = &candidate;
            slot_index = index;
            command_list->EndQuery(
                timer->query_heap,
                D3D12_QUERY_TYPE_TIMESTAMP,
                static_cast<UINT>(index * 2U)
            );
            break;
        }
    }

    void finish(const bool succeeded) noexcept {
        if (command_list == nullptr || timer == nullptr || slot == nullptr) return;
        std::lock_guard lock(d3d12_nr_timing_mutex);
        command_list->EndQuery(
            timer->query_heap,
            D3D12_QUERY_TYPE_TIMESTAMP,
            static_cast<UINT>(slot_index * 2U + 1U)
        );
        command_list->ResolveQueryData(
            timer->query_heap,
            D3D12_QUERY_TYPE_TIMESTAMP,
            static_cast<UINT>(slot_index * 2U),
            2U,
            timer->readback,
            sizeof(std::uint64_t) * 2U * slot_index
        );
        command_list->AddRef();
        slot->command_list = command_list;
        slot->list_identity = timing_list_identity(command_list, true);
        ++timing_status.recorded;
        slot->publish = succeeded;
        slot->recording = false;
        slot->pending = true;
        slot = nullptr;
    }

    ~D3D12NrTimingScope() { finish(false); }
};

struct D3D12PeripheralTimingScope {
    ID3D12GraphicsCommandList* command_list{};
    D3D12NrTimer* timer{};
    D3D12NrTimingSlot* slot{};
    std::size_t slot_index{};
    D3D12BackendTiming backend_timing{};
    bool manual_begin{};

    explicit D3D12PeripheralTimingScope(
        ID3D12GraphicsCommandList* const in_command_list,
        const D3D12TimingKind kind = D3D12TimingKind::peripheral_dlaa
    ) noexcept : command_list(in_command_list) {
        if (command_list == nullptr ||
            !diagnostic_should_sample_gpu_time(
                kind == D3D12TimingKind::native_peripheral_dlss ? DiagnosticGpuTiming::d3d12_native_peripheral_dlss
                : kind == D3D12TimingKind::before_pipeline ? DiagnosticGpuTiming::d3d12_before_pipeline
                    : kind == D3D12TimingKind::after_pipeline ? DiagnosticGpuTiming::d3d12_after_pipeline
                    : kind == D3D12TimingKind::foveated_dlss
                    ? DiagnosticGpuTiming::d3d12_foveated_dlss
                    : kind == D3D12TimingKind::native_dlss
                        ? DiagnosticGpuTiming::d3d12_native_dlss
                        : DiagnosticGpuTiming::d3d12_peripheral_dlaa
            )) {
            return;
        }
        std::lock_guard lock(d3d12_nr_timing_mutex);
        timer = find_or_create_d3d12_nr_timer(command_list);
        if (timer == nullptr) return;
        for (std::size_t index{}; index < timer->slots.size(); ++index) {
            resolve_d3d12_nr_timing(*timer, timer->slots[index], index);
        }
        for (std::size_t offset{}; offset < timer->slots.size(); ++offset) {
            const auto index = (timer->next_slot + offset) % timer->slots.size();
            auto& candidate = timer->slots[index];
            if (candidate.pending || candidate.recording) continue;
            timer->next_slot = (index + 1U) % timer->slots.size();
            candidate.recording = true;
            candidate.kind = kind;
            slot = &candidate;
            slot_index = index;
            backend_timing.query_heap = timer->query_heap;
            backend_timing.begin_query_index =
                static_cast<std::uint32_t>(index * 2U);
            backend_timing.end_query_index =
                static_cast<std::uint32_t>(index * 2U + 1U);
            backend_timing.write_begin_timestamp = true;
            break;
        }
    }

    [[nodiscard]] D3D12BackendTiming* backend() noexcept {
        return slot == nullptr ? nullptr : &backend_timing;
    }

    void begin() noexcept {
        if (command_list == nullptr || timer == nullptr || slot == nullptr ||
            manual_begin || backend_timing.sr_timestamp_written) {
            return;
        }
        command_list->EndQuery(
            timer->query_heap,
            D3D12_QUERY_TYPE_TIMESTAMP,
            backend_timing.begin_query_index
        );
        manual_begin = true;
    }

    void finish(const bool succeeded) noexcept {
        if (command_list == nullptr || timer == nullptr || slot == nullptr) {
            return;
        }
        std::lock_guard lock(d3d12_nr_timing_mutex);
        const bool backend_recorded = backend_timing.sr_timestamp_written;
        if (manual_begin && !backend_recorded) {
            command_list->EndQuery(
                timer->query_heap,
                D3D12_QUERY_TYPE_TIMESTAMP,
                backend_timing.end_query_index
            );
        }
        if (!manual_begin && !backend_recorded) {
            slot->recording = false;
            slot = nullptr;
            return;
        }
        command_list->ResolveQueryData(
            timer->query_heap,
            D3D12_QUERY_TYPE_TIMESTAMP,
            backend_timing.begin_query_index,
            2U,
            timer->readback,
            sizeof(std::uint64_t) * 2U * slot_index
        );
        command_list->AddRef();
        slot->command_list = command_list;
        slot->list_identity = timing_list_identity(command_list, true);
        ++timing_status.recorded;
        slot->publish = succeeded;
        slot->recording = false;
        slot->pending = true;
        slot = nullptr;
    }

    ~D3D12PeripheralTimingScope() { finish(false); }
};

struct NrPipelineTimingScope {
    D3D12PeripheralTimingScope timing;
    NrPipelineTimingScope(ID3D12GraphicsCommandList* list, const Settings& settings) noexcept
        : timing(list, settings.nr_processing_order == NrProcessingOrder::before_upscaling
            ? D3D12TimingKind::before_pipeline : D3D12TimingKind::after_pipeline) { timing.begin(); }
    ~NrPipelineTimingScope() { timing.finish(true); }
};

void note_d3d12_command_list_submission_impl(
    ID3D12CommandQueue* const queue,
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    if (queue == nullptr || command_list == nullptr) return;
    note_peripheral_dlaa_submission(queue, command_list);
    ID3D12CommandList* motion_lists[]{command_list};
    crop_motion12_submitted(queue, 1U, motion_lists);
    eye_identity_gpu12_submitted(queue, command_list);
    std::uint64_t frequency{};
    std::lock_guard lock(d3d12_nr_timing_mutex);
    const auto identity = timing_list_identity(command_list, false);
    for (auto& timer : d3d12_nr_timers) {
        for (auto& slot : timer.slots) {
            if (!slot.pending || (slot.command_list != command_list && (!identity || slot.list_identity != identity)) ||
                slot.fence_value != 0U || slot.command_list == nullptr ||
                slot.queue != nullptr) {
                continue;
            }
            if (!frequency) {
                const auto hr = queue->GetTimestampFrequency(&frequency);
                if (FAILED(hr) || !frequency) {
                    ++timing_status.failures; timing_status.last_error = static_cast<std::uint32_t>(hr); return;
                }
            }
            queue->AddRef();
            slot.queue = queue;
            slot.timestamp_frequency = frequency;
            ++timing_status.submitted;
            slot.command_list->Release();
            slot.command_list = nullptr;
        }
    }
}

void note_d3d12_present_impl(
    ID3D12CommandQueue* const present_queue
) noexcept {
    fg_retire_snapshots();
    collect_dlss_nr_input_submissions();
    collect_dlss_nr_submissions();
    collect_peripheral_dlaa_resources();
    collect_crop_motion12();
    eye_identity_gpu12_collect();
    collect_d3d12_resources();
    std::uint64_t present_frequency{};
    if (present_queue != nullptr) {
        static_cast<void>(present_queue->GetTimestampFrequency(&present_frequency));
    }
    std::lock_guard lock(d3d12_nr_timing_mutex);
    for (auto& timer : d3d12_nr_timers) {
        for (std::size_t index{}; index < timer.slots.size(); ++index) {
            resolve_d3d12_nr_timing(timer, timer.slots[index], index);
        }
        for (auto& slot : timer.slots) {
            if (!slot.pending || slot.fence_value != 0U) {
                continue;
            }
            ID3D12CommandQueue* signal_queue = slot.queue;
            if (signal_queue == nullptr && present_queue != nullptr &&
                present_frequency != 0U) {
                signal_queue = present_queue;
                slot.timestamp_frequency = present_frequency;
                if (slot.command_list != nullptr) {
                    slot.command_list->Release();
                    slot.command_list = nullptr;
                }
            }
            if (signal_queue == nullptr) continue;
            const auto value = ++slot.next_fence_value;
            const auto signal_result = signal_queue->Signal(slot.fence, value);
            if (SUCCEEDED(signal_result)) {
                slot.fence_value = value;
                if (slot.queue != nullptr) {
                    slot.queue->Release();
                    slot.queue = nullptr;
                }
            } else { ++timing_status.failures; timing_status.last_error = static_cast<std::uint32_t>(signal_result); }
        }
    }
}

[[nodiscard]] bool streamline_loaded() noexcept {
    static std::atomic<bool> detected{};
    if (detected.load(std::memory_order_acquire)) {
        return true;
    }
    constexpr const wchar_t* modules[] = {
        L"sl.interposer.dll",
        L"sl.common.dll",
        L"sl.dlss.dll",
        L"sl.dlss_g.dll",
        L"sl.dlss_g_v2.dll",
    };
    for (const auto* const module : modules) {
        if (GetModuleHandleW(module) != nullptr) {
            detected.store(true, std::memory_order_release);
            diagnostic_note_streamline_detected();
            trace_event("Streamline detected module=%ls", module);
            return true;
        }
    }
    return false;
}

void cache_streamline_tags(
    const void* const viewport,
    const void* const tags,
    const std::uint32_t count,
    const bool frame_tagging,
    const void* frame = nullptr
) noexcept {
    if (viewport == nullptr || tags == nullptr) return;
    const auto* const typed = static_cast<const SlResourceTag*>(tags);
    AcquireSRWLockExclusive(&streamline_lock);
    cached_sl_viewport = *static_cast<const SlViewportHandle*>(viewport);
    cached_sl_viewport.next = nullptr;
    has_cached_sl_viewport = true;
    cached_sl_frame_tagging = frame_tagging;
    auto& nr_cache = nr_viewport_cache(cached_sl_viewport);
    const auto key = frame ? gaze_frame_key(frame) : 0U;
    if (frame_tagging && nr_cache.tags_frame != key) nr_cache.tags = {};
    nr_cache.tags_frame = key;
    nr_cache.frame_tagging = frame_tagging;
    for (std::uint32_t index{}; index < count; ++index) {
        const auto& source = typed[index];
        if (source.type >= cached_sl_tags.size() || source.resource == nullptr) {
            continue;
        }
        auto& destination = cached_sl_tags[source.type];
        destination.present = true;
        destination.resource = *source.resource;
        destination.resource.next = nullptr;
        destination.tag = source;
        destination.tag.next = nullptr;
        destination.tag.resource = &destination.resource;
        nr_cache.tags[source.type] = destination;
        nr_cache.tags[source.type].tag.resource = &nr_cache.tags[source.type].resource;
    }
    ReleaseSRWLockExclusive(&streamline_lock);
}

[[nodiscard]] std::uint32_t resource_width(
    const SlResourceTag& tag
) noexcept {
    if (tag.extent.width != 0U) return tag.extent.width;
    if (tag.resource == nullptr || tag.resource->native == nullptr) return 0U;
    if (tag.resource->width != 0U) return tag.resource->width;
    return static_cast<std::uint32_t>(
        static_cast<ID3D12Resource*>(tag.resource->native)->GetDesc().Width
    );
}

[[nodiscard]] std::uint32_t resource_height(
    const SlResourceTag& tag
) noexcept {
    if (tag.extent.height != 0U) return tag.extent.height;
    if (tag.resource == nullptr || tag.resource->native == nullptr) return 0U;
    if (tag.resource->height != 0U) return tag.resource->height;
    return static_cast<ID3D12Resource*>(
        tag.resource->native
    )->GetDesc().Height;
}

[[nodiscard]] std::uint32_t native_resource_width(
    const SlResourceTag& tag
) noexcept {
    if (tag.resource == nullptr || tag.resource->native == nullptr) return 0U;
    const auto desc = static_cast<ID3D12Resource*>(tag.resource->native)->GetDesc();
    return static_cast<std::uint32_t>(desc.Width);
}

[[nodiscard]] std::uint32_t native_resource_height(
    const SlResourceTag& tag
) noexcept {
    if (tag.resource == nullptr || tag.resource->native == nullptr) return 0U;
    return static_cast<std::uint32_t>(
        static_cast<ID3D12Resource*>(tag.resource->native)->GetDesc().Height
    );
}

[[nodiscard]] std::uint64_t dimension_distance(
    const std::uint32_t width_a,
    const std::uint32_t height_a,
    const std::uint32_t width_b,
    const std::uint32_t height_b
) noexcept {
    const auto dx = width_a > width_b ? width_a - width_b : width_b - width_a;
    const auto dy = height_a > height_b ? height_a - height_b : height_b - height_a;
    return static_cast<std::uint64_t>(dx) + static_cast<std::uint64_t>(dy);
}

[[nodiscard]] bool apply_streamline_options(
    const std::uint32_t width,
    const std::uint32_t height,
    const std::uint32_t preset,
    const SlViewportHandle* const target_viewport = nullptr
) noexcept {
    const auto original = real_sl_dlss_set_options.load(
        std::memory_order_acquire
    );
    if (original == nullptr || width == 0U || height == 0U) {
        static std::atomic<bool> logged_invalid{};
        if (!logged_invalid.exchange(true, std::memory_order_relaxed)) {
            trace_event(
                "SL options apply unavailable original=%p requested=%ux%u",
                reinterpret_cast<void*>(original), width, height
            );
        }
        return false;
    }

    SlDlssOptions options{};
    SlViewportHandle viewport{};
    AcquireSRWLockShared(&streamline_lock);
    const bool available = has_cached_sl_options;
    if (available) {
        options = cached_sl_options;
        viewport = cached_sl_options_viewport;
    }
    ReleaseSRWLockShared(&streamline_lock);
    if (!available) {
        static std::atomic<bool> logged_missing{};
        if (!logged_missing.exchange(true, std::memory_order_relaxed)) {
            trace_event(
                "SL options cache MISSING: slDLSSSetOptions wrapper has not observed the game's options yet; requested=%ux%u target=%p",
                width, height, reinterpret_cast<void*>(original)
            );
        }
        return false;
    }

    if (target_viewport != nullptr) viewport = *target_viewport;
    options.next = nullptr;
    viewport.next = nullptr;
    const auto original_width = options.output_width;
    const auto original_height = options.output_height;
    options.output_width = width;
    options.output_height = height;
    if (preset != 0U) {
        options.dlaa_preset = preset;
        options.quality_preset = preset;
        options.balanced_preset = preset;
        options.performance_preset = preset;
        options.ultra_performance_preset = preset;
        options.ultra_quality_preset = preset;
    }
    const auto result = original(&viewport, &options);

    static std::atomic<bool> apply_log_initialized{};
    static std::atomic<std::uint32_t> logged_apply_mode{0xFFFFFFFFU};
    static std::atomic<std::uint32_t> logged_apply_original_width{};
    static std::atomic<std::uint32_t> logged_apply_original_height{};
    static std::atomic<std::uint32_t> logged_apply_width{};
    static std::atomic<std::uint32_t> logged_apply_height{};
    static std::atomic<std::uint32_t> logged_apply_preset{0xFFFFFFFFU};
    const auto previous_apply_preset = logged_apply_preset.exchange(preset);
    const bool first_apply_state =
        !apply_log_initialized.exchange(true, std::memory_order_relaxed);
    const auto previous_apply_mode = logged_apply_mode.exchange(
        options.mode,
        std::memory_order_relaxed
    );
    const auto previous_apply_original_width = logged_apply_original_width.exchange(
        original_width,
        std::memory_order_relaxed
    );
    const auto previous_apply_original_height = logged_apply_original_height.exchange(
        original_height,
        std::memory_order_relaxed
    );
    const auto previous_apply_width = logged_apply_width.exchange(
        width,
        std::memory_order_relaxed
    );
    const auto previous_apply_height = logged_apply_height.exchange(
        height,
        std::memory_order_relaxed
    );
    if (result != 0U || first_apply_state || previous_apply_preset != preset ||
        previous_apply_mode != options.mode ||
        previous_apply_original_width != original_width ||
        previous_apply_original_height != original_height ||
        previous_apply_width != width ||
        previous_apply_height != height) {
        trace_event(
            "SL options apply viewport=%u mode=%u original=%ux%u requested=%ux%u preset=%u result=0x%08X",
            viewport.value,
            options.mode,
            original_width,
            original_height,
            width,
            height,
            preset,
            result
        );
    }
    if (result == 0U && target_viewport == nullptr) {
        applied_sl_output_width.store(width, std::memory_order_release);
        applied_sl_output_height.store(height, std::memory_order_release);
    }
    return result == 0U;
}

void restore_streamline_options() noexcept {
    if (applied_sl_output_width.load(std::memory_order_acquire) == 0U) return;
    const auto original = real_sl_dlss_set_options.load(
        std::memory_order_acquire
    );
    SlDlssOptions options{};
    SlViewportHandle viewport{};
    AcquireSRWLockShared(&streamline_lock);
    const bool available = has_cached_sl_options;
    if (available) {
        options = cached_sl_options;
        viewport = cached_sl_options_viewport;
    }
    ReleaseSRWLockShared(&streamline_lock);
    if (original != nullptr && available) {
        options.next = nullptr;
        viewport.next = nullptr;
        const auto preset = current_settings().center_preset;
        if (preset != 0U) {
            options.dlaa_preset = preset;
            options.quality_preset = preset;
            options.balanced_preset = preset;
            options.performance_preset = preset;
            options.ultra_performance_preset = preset;
            options.ultra_quality_preset = preset;
        }
        static_cast<void>(original(&viewport, &options));
    }
    applied_sl_output_width.store(0U, std::memory_order_release);
    applied_sl_output_height.store(0U, std::memory_order_release);
}

struct StreamlineCropHistory {
    std::uint32_t viewport{};
    CropGeometry crop{};
    std::uint32_t render_width{}, render_height{}, output_width{}, output_height{};
    bool output_space{};
    bool valid{};
    bool afw_skipped{};
};
// Accessed under streamline_evaluation_lock; never advance on a failed call.
std::deque<StreamlineCropHistory> streamline_crop_history;

struct StreamlineEvaluation {
    StreamlineCropHistory history{};
    FoveationCenter nr_center{};
    bool has_nr_center{};
    bool nr_gaze_reset{};
    GazeProjection nr_projection{};
    std::array<SlResource, 4U> original_resources{};
    std::array<SlResourceTag, 4U> original_tags{};
    bool has_original_tags{};
    D3D12Evaluation* backend{};
    std::array<SlResource, 4U> resources{};
    std::array<SlResourceTag, 4U> tags{};
    SlViewportHandle viewport{};
    SlViewportHandle cropped_viewport{};
    std::array<const void*, 16U> cropped_inputs{};
    SlConstants nr_constants{};
    Settings settings{};
    PeripheralDlaaResources peripheral{};
    bool motion_vectors_output_space{};
    bool has_nr_constants{};
    bool peripheral_ready{};
    bool frame_tagging{};
    bool nr_input_reset{};
};

// Export availability does not indicate the tagging mode enabled by the game.
[[nodiscard]] std::uint32_t submit_streamline_tags(
    const bool frame_tagging,
    const void* const frame,
    const SlViewportHandle& viewport,
    const SlResourceTag* const tags,
    const std::uint32_t count,
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    if (frame_tagging) {
        const auto submit = real_sl_set_tag_for_frame.load(std::memory_order_acquire);
        return submit != nullptr && frame != nullptr
            ? submit(frame, &viewport, tags, count, command_list) : 0x18U;
    }
    const auto submit = real_sl_set_tag.load(std::memory_order_acquire);
    return submit != nullptr
        ? submit(&viewport, tags, count, command_list) : 0x18U;
}

// Use the source viewport's current tags, never a previous frame or private
// viewport's absent ExposureTexture. A null exposure tag clears old bindings.
CachedSlTag streamline_exposure_tag(const SlViewportHandle& viewport, const void* frame) {
    CachedSlTag result{};
    AcquireSRWLockShared(&streamline_lock);
    for (const auto& cached : nr_viewports) {
        if (cached.viewport.value != viewport.value) continue;
        if (!cached.frame_tagging || cached.tags_frame == gaze_frame_key(frame))
            result = cached.tags[sl_tag_exposure];
        break;
    }
    ReleaseSRWLockShared(&streamline_lock);
    result.tag.resource = &result.resource;
    return result;
}
std::uint32_t submit_streamline_private_tags(bool frame_tagging, const void* frame,
    const SlViewportHandle& source, const SlViewportHandle& destination,
    const SlResourceTag* tags, unsigned count, ID3D12GraphicsCommandList* list) {
    if (count != 4) return 0x18U;
    auto exposure = streamline_exposure_tag(source, frame);
    if (!exposure.present) {
        exposure.tag = tags[0];
        exposure.tag.extent = {};
        exposure.resource = *tags[0].resource;
        exposure.resource.native = exposure.resource.memory = exposure.resource.view = nullptr;
        exposure.resource.next = nullptr;
    }
    std::array<SlResourceTag, 5> complete{};
    std::copy_n(tags, count, complete.begin());
    complete[4] = exposure.tag;
    complete[4].type = sl_tag_exposure;
    complete[4].resource = &exposure.resource;
    return submit_streamline_tags(frame_tagging, frame, destination, complete.data(), 5, list);
}
DebugExposure current_streamline_debug_exposure(const void* frame, const void* const* inputs, unsigned count) {
    SlViewportHandle viewport{}; SlDlssOptions options{}; bool valid{};
    AcquireSRWLockShared(&streamline_lock);
    if (has_cached_sl_options && has_cached_sl_viewport &&
        cached_sl_options_viewport.value == cached_sl_viewport.value) {
        viewport = cached_sl_viewport; options = cached_sl_options;
        valid = options.color_buffers_hdr == 1;
    }
    ReleaseSRWLockShared(&streamline_lock);
    SlViewportHandle redirected{}; std::array<const void*,16> redirected_inputs{};
    if (!valid || !prepare_streamline_sr_inputs(inputs,count,viewport,redirected,redirected_inputs)) return {};
    const auto exposure = streamline_exposure_tag(viewport, frame);
    if (!exposure.present || !exposure.resource.native || exposure.resource.state == 0xFFFFFFFFU) return {};
    DebugExposure e{static_cast<ID3D12Resource*>(exposure.resource.native),
        static_cast<D3D12_RESOURCE_STATES>(exposure.resource.state), options.pre_exposure, options.exposure_scale};
    if (exposure_log_due(13,viewport.value)) {
        const auto d=e.texture->GetDesc();
        trace_event("EXPOSURE v2 source=StreamlineGame viewport=%u pre=%.9g scale=%.9g texture=%p format=%u size=%llux%u state=0x%X gpu_normalization=%u",
            viewport.value,e.pre,e.scale,e.texture,unsigned(d.Format),d.Width,d.Height,unsigned(e.state),unsigned(debug_exposure_supported(e)));
    }
    return debug_exposure_supported(e) ? e : DebugExposure{};
}

[[nodiscard]] bool evaluate_streamline_peripheral_dlaa(
    ID3D12GraphicsCommandList* const command_list,
    const void* const frame,
    StreamlineEvaluation& evaluation,
    const std::uint32_t render_width,
    const std::uint32_t render_height,
    const std::uint32_t output_width,
    const std::uint32_t output_height,
    const bool verbose,
    const std::uint64_t sequence
) noexcept {
    if (!evaluation.settings.peripheral_dlaa_enabled ||
        evaluation.backend == nullptr || command_list == nullptr ||
        frame == nullptr || render_width == 0U || render_height == 0U) {
        return false;
    }

    const auto evaluate = real_sl_evaluate_feature.load(
        std::memory_order_acquire
    );
    const auto set_options = real_sl_dlss_set_options.load(
        std::memory_order_acquire
    );
    const auto set_for_frame = real_sl_set_tag_for_frame.load(
        std::memory_order_acquire
    );
    const auto set_tag = real_sl_set_tag.load(std::memory_order_acquire);
    const auto set_constants = real_sl_set_constants.load(
        std::memory_order_acquire
    );
    if (evaluate == nullptr || set_options == nullptr ||
        (set_for_frame == nullptr && set_tag == nullptr) ||
        set_constants == nullptr) {
        return false;
    }

    SlDlssOptions options{};
    SlConstants constants{};
    bool have_options{};
    bool have_constants{};
    AcquireSRWLockShared(&streamline_lock);
    if (has_cached_sl_options) {
        options = cached_sl_options;
        have_options = true;
    }
    if (has_cached_sl_constants) {
        constants = cached_sl_constants;
        have_constants = true;
    }
    ReleaseSRWLockShared(&streamline_lock);
    if (evaluation.has_nr_constants) { constants = evaluation.nr_constants; have_constants = true; }
    if (!have_options || !have_constants) return false;
    if (evaluation.nr_input_reset) constants.reset = 1;

    const auto& color_tag = evaluation.tags[0U];
    const auto& depth_tag = evaluation.tags[1U];
    const auto& motion_tag = evaluation.tags[2U];
    const auto& output_tag = evaluation.tags[3U];

    PeripheralDlaaRequest request{};
    request.view_id = static_cast<DlssViewId>(evaluation.viewport.value) + 1U;
    request.command_list = command_list;
    request.color = static_cast<ID3D12Resource*>(color_tag.resource->native);
    request.depth = static_cast<ID3D12Resource*>(depth_tag.resource->native);
    request.motion_vectors =
        static_cast<ID3D12Resource*>(motion_tag.resource->native);
    request.output_template =
        static_cast<ID3D12Resource*>(output_tag.resource->native);
    request.render_width = render_width;
    request.render_height = render_height;
    request.source_output_width = output_width;
    request.source_output_height = output_height;
    request.scale = evaluation.settings.peripheral_dlaa_scale;
    request.preset = evaluation.settings.peripheral_dlaa_preset;
    request.color_base_x = color_tag.extent.left;
    request.color_base_y = color_tag.extent.top;
    request.depth_base_x = depth_tag.extent.left;
    request.depth_base_y = depth_tag.extent.top;
    request.mv_base_x = motion_tag.extent.left;
    request.mv_base_y = motion_tag.extent.top;
    request.motion_vectors_output_space =
        evaluation.motion_vectors_output_space;
    if (color_tag.resource->state != 0xFFFFFFFFU) {
        request.color_state = static_cast<D3D12_RESOURCE_STATES>(
            color_tag.resource->state
        );
    }
    if (depth_tag.resource->state != 0xFFFFFFFFU) {
        request.depth_state = static_cast<D3D12_RESOURCE_STATES>(
            depth_tag.resource->state
        );
    }
    if (motion_tag.resource->state != 0xFFFFFFFFU) {
        request.motion_state = static_cast<D3D12_RESOURCE_STATES>(
            motion_tag.resource->state
        );
    }

    if (!prepare_peripheral_dlaa_resources(request, evaluation.peripheral)) {
        return false;
    }
    const auto working_width = evaluation.peripheral.working_width;
    const auto working_height = evaluation.peripheral.working_height;

    const auto cleanup = [&]() noexcept {
        finish_peripheral_dlaa_motion_read(
            command_list,
            evaluation.peripheral
        );
        evaluation.peripheral = {};
    };

    auto peripheral_viewport = evaluation.viewport;
    peripheral_viewport.next = nullptr;
    peripheral_viewport.value ^= peripheral_streamline_view_mask;

    options.next = nullptr;
    options.mode = sl_dlss_mode_dlaa;
    options.output_width = working_width;
    options.output_height = working_height;
    options.dlaa_preset = evaluation.settings.peripheral_dlaa_preset;
    if (set_options(&peripheral_viewport, &options) != 0U) {
        cleanup();
        return false;
    }

    auto resources = evaluation.resources;
    auto tags = evaluation.tags;
    for (std::size_t index{}; index < tags.size(); ++index) {
        resources[index].next = nullptr;
        tags[index].next = nullptr;
        tags[index].resource = &resources[index];
    }

    if (evaluation.peripheral.downsampled_color) {
        resources[0U].native = evaluation.peripheral.color;
        resources[0U].memory = nullptr;
        resources[0U].view = nullptr;
        resources[0U].state =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        resources[0U].width = working_width;
        resources[0U].height = working_height;
        tags[0U].resource = &resources[0U];
        tags[0U].extent = {0U, 0U, working_width, working_height};
    }
    if (evaluation.peripheral.downsampled_depth) {
        resources[1U].native = evaluation.peripheral.depth;
        resources[1U].memory = nullptr;
        resources[1U].view = nullptr;
        resources[1U].state =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        resources[1U].width = working_width;
        resources[1U].height = working_height;
        tags[1U].resource = &resources[1U];
        tags[1U].extent = {0U, 0U, working_width, working_height};
    }
    if (evaluation.peripheral.converted_motion) {
        resources[2U].native = evaluation.peripheral.motion_vectors;
        resources[2U].memory = nullptr;
        resources[2U].view = nullptr;
        resources[2U].state =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        resources[2U].width = working_width;
        resources[2U].height = working_height;
        tags[2U].resource = &resources[2U];
        tags[2U].extent = {0U, 0U, working_width, working_height};
    }

    resources[3U].native = evaluation.peripheral.output;
    resources[3U].memory = nullptr;
    resources[3U].view = nullptr;
    resources[3U].state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    resources[3U].width = working_width;
    resources[3U].height = working_height;
    tags[3U].resource = &resources[3U];
    tags[3U].extent = {0U, 0U, working_width, working_height};

    const auto tag_result = submit_streamline_private_tags(
        evaluation.frame_tagging, frame, evaluation.viewport, peripheral_viewport, tags.data(),
        static_cast<std::uint32_t>(tags.size()), command_list
    );
    if (tag_result != 0U) {
        if (verbose) trace_event("SL eval=%llu peripheral DLSS tag submission failed result=0x%08X", static_cast<unsigned long long>(sequence), tag_result);
        cleanup();
        return false;
    }

    // Streamline's mvecScale normalizes vector values. Point-downsampling the
    // MV texture does not change those values, so keep the game's scale here.
    // Jitter, however, is in pixel space, so scale it to the peripheral grid.
    constants.next = nullptr;
    constants.jitter_offset.x *= static_cast<float>(working_width) /
        static_cast<float>(render_width);
    constants.jitter_offset.y *= static_cast<float>(working_height) /
        static_cast<float>(render_height);
    if (set_constants(&constants, frame, &peripheral_viewport) != 0U) {
        cleanup();
        return false;
    }

    const void* peripheral_inputs[]{&peripheral_viewport};
    std::uint32_t peripheral_result{};
    D3D12PeripheralTimingScope peripheral_timing{command_list};
    peripheral_timing.begin();
    {
        StreamlineEvaluationScope scope;
        peripheral_result = evaluate(
            0U,
            frame,
            peripheral_inputs,
            1U,
            command_list
        );
    }
    peripheral_timing.finish(peripheral_result == 0U);

    finish_peripheral_dlaa_motion_read(
        command_list,
        evaluation.peripheral
    );
    if (peripheral_result != 0U) {
        evaluation.peripheral = {};
        if (verbose) {
            trace_event(
                "SL eval=%llu peripheral DLSS failed result=0x%08X",
                static_cast<unsigned long long>(sequence),
                peripheral_result
            );
        }
        return false;
    }

    finish_peripheral_dlaa_write(command_list, evaluation.peripheral);
    if (!d3d12_set_composite_base(
            evaluation.backend,
            evaluation.peripheral.output,
            0U,
            0U
        )) {
        restore_peripheral_dlaa_output(
            command_list,
            evaluation.peripheral
        );
        evaluation.peripheral = {};
        return false;
    }

    evaluation.peripheral_ready = true;
    if (verbose) {
        trace_event(
            "SL eval=%llu peripheral DLSS ready size=%ux%u scale=%.2f convertedMV=%s",
            static_cast<unsigned long long>(sequence),
            working_width,
            working_height,
            evaluation.settings.peripheral_dlaa_scale,
            evaluation.peripheral.converted_motion ? "yes" : "no"
        );
    }
    return true;
}

[[nodiscard]] bool prepare_streamline_evaluation(
    ID3D12GraphicsCommandList* const command_list,
    const void* const frame,
    const void* const* const inputs,
    const std::uint32_t input_count,
    StreamlineEvaluation& evaluation,
    const bool verbose,
    const std::uint64_t sequence,
    ID3D12Resource* nr_color,
    bool nr_reset,
    const StreamlineEvaluation* nr_original
) noexcept {
    constexpr std::array<std::uint32_t, 4U> required{
        sl_tag_scaling_input,
        sl_tag_depth,
        sl_tag_motion_vectors,
        sl_tag_scaling_output,
    };
    bool cached{};
    AcquireSRWLockShared(&streamline_lock);
    if (has_cached_sl_viewport) {
        cached = true;
        evaluation.viewport = cached_sl_viewport;
        evaluation.frame_tagging = cached_sl_frame_tagging;
        for (std::size_t index{}; index < required.size(); ++index) {
            const auto& source = cached_sl_tags[required[index]];
            if (!source.present || source.resource.native == nullptr) {
                cached = false;
                break;
            }
            evaluation.resources[index] = source.resource;
            evaluation.tags[index] = source.tag;
            evaluation.resources[index].next = nullptr;
            evaluation.tags[index].next = nullptr;
            evaluation.tags[index].resource = &evaluation.resources[index];
        }
    }
    ReleaseSRWLockShared(&streamline_lock);
    if (nr_original) {
        evaluation.viewport = nr_original->viewport;
        evaluation.frame_tagging = nr_original->frame_tagging;
        evaluation.resources = nr_original->resources;
        evaluation.tags = nr_original->tags;
        for (std::size_t i = 0; i < evaluation.tags.size(); ++i)
            evaluation.tags[i].resource = &evaluation.resources[i];
        evaluation.nr_constants = nr_original->nr_constants;
        evaluation.has_nr_constants = true;
        cached = true;
    }
    if (verbose) {
        trace_event(
            "SL eval=%llu prepare cache=%s command_list=%p frame=%p",
            static_cast<unsigned long long>(sequence),
            cached ? "ready" : "missing",
            command_list,
            frame
        );
    }
    if (!cached || command_list == nullptr) {
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::missing_resources
        );
        return false;
    }

    if (nr_color) {
        evaluation.resources[0U].native = nr_color;
        evaluation.resources[0U].view = nullptr;
        evaluation.resources[0U].memory = nullptr;
        evaluation.resources[0U].mip_levels = 1U;
    }
    evaluation.nr_input_reset = nr_reset;
    for (const auto& history : streamline_crop_history)
        if (history.viewport == evaluation.viewport.value && history.afw_skipped)
            evaluation.nr_input_reset = true;

    // Constants are write-once per frame/viewport in some Streamline versions.
    // Keep the game's viewport untouched and use a separate SR feature instance.
    // Do not collide with the peripheral namespace or infer an eye from the ID.
    if (!prepare_streamline_sr_inputs(inputs, input_count, evaluation.viewport,
            evaluation.cropped_viewport, evaluation.cropped_inputs)) return false;

    auto& color_tag = evaluation.tags[0U];
    auto& output_tag = evaluation.tags[3U];
    const auto render_width = resource_width(color_tag);
    const auto render_height = resource_height(color_tag);
    const auto output_width = resource_width(output_tag);
    const auto output_height = resource_height(output_tag);
    if (verbose) {
        trace_event(
            "SL eval=%llu resources color=%p output=%p input=%ux%u@%u,%u output=%ux%u@%u,%u",
            static_cast<unsigned long long>(sequence),
            color_tag.resource->native,
            output_tag.resource->native,
            render_width,
            render_height,
            color_tag.extent.left,
            color_tag.extent.top,
            output_width,
            output_height,
            output_tag.extent.left,
            output_tag.extent.top
        );
    }
    diagnostic_note_evaluate(
        DiagnosticApi::d3d12,
        render_width,
        render_height,
        output_width,
        output_height
    );

    const auto streamline_view_id = static_cast<DlssViewId>(
        evaluation.viewport.value
    ) + 1U;
    register_stereo_view(streamline_view_id);
    note_stereo_view_evaluation(streamline_view_id, 12, render_width,
        render_height, output_width, output_height);
    auto streamline_settings = settings_for_view(
        current_settings(),
        streamline_view_id
    );
    // Match the Hogwarts/native NGX fix: infer MV coordinate space from the
    // actual motion-vector texture dimensions rather than assuming low-res MVs.
    // The tag extent is still the region we crop *within*; native dimensions are
    // used only to decide whether the MV field lives in input or output space.
    const auto color_native_width = native_resource_width(evaluation.tags[0U]);
    const auto color_native_height = native_resource_height(evaluation.tags[0U]);
    const auto mv_native_width = native_resource_width(evaluation.tags[2U]);
    const auto mv_native_height = native_resource_height(evaluation.tags[2U]);
    const auto output_native_width = native_resource_width(evaluation.tags[3U]);
    const auto output_native_height = native_resource_height(evaluation.tags[3U]);

    const auto mv_to_input = dimension_distance(
        mv_native_width, mv_native_height,
        color_native_width != 0U ? color_native_width : render_width,
        color_native_height != 0U ? color_native_height : render_height
    );
    const auto mv_to_output = dimension_distance(
        mv_native_width, mv_native_height,
        output_native_width != 0U ? output_native_width : output_width,
        output_native_height != 0U ? output_native_height : output_height
    );
    evaluation.motion_vectors_output_space =
        mv_native_width != 0U && mv_native_height != 0U && mv_to_output < mv_to_input;

    evaluation.settings = streamline_settings;
    auto backend_settings = current_settings();
    backend_settings.center_supersampling = streamline_settings.center_supersampling;
    GazeProjection gaze_projection{};
    GazeCameraPose camera_pose{};
    const auto camera_frame_key = gaze_frame_key(frame);
    AcquireSRWLockShared(&streamline_lock);
    const auto projection_now = GetTickCount64();
    gaze_projection = streamline_gaze_projections.find(evaluation.viewport.value,
        camera_frame_key, projection_now);
    camera_pose = streamline_gaze_projections.find_pose(evaluation.viewport.value,
        camera_frame_key, projection_now);
    ReleaseSRWLockShared(&streamline_lock);
    {
    const ScopedGazeProjection projection_scope(streamline_view_id, gaze_projection,
        camera_frame_key, camera_pose);
    evaluation.backend = prepare_d3d12_streamline(
        command_list,
        static_cast<ID3D12Resource*>(color_tag.resource->native),
        static_cast<ID3D12Resource*>(output_tag.resource->native),
        render_width,
        render_height,
        output_width,
        output_height,
        color_tag.extent.left,
        color_tag.extent.top,
        output_tag.extent.left,
        output_tag.extent.top,
        streamline_view_id,
        backend_settings,
        verbose,
        sequence,
        static_cast<D3D12_RESOURCE_STATES>(color_tag.resource->state),
        static_cast<D3D12_RESOURCE_STATES>(output_tag.resource->state)
    );
    }
    if (evaluation.backend == nullptr) {
        if (verbose) trace_event("SL eval=%llu backend prepare rejected", static_cast<unsigned long long>(sequence));
        return false;
    }

    const auto crop = d3d12_evaluation_crop(evaluation.backend);
    const auto reconstruction = d3d12_reconstruction_crop(evaluation.backend);
    evaluation.nr_center = d3d12_evaluation_center(evaluation.backend);
    evaluation.has_nr_center = true;
    evaluation.nr_gaze_reset = d3d12_evaluation_gaze_reset(evaluation.backend);
    note_stereo_view_geometry(
        streamline_view_id,
        render_width,
        render_height,
        output_width,
        output_height,
        crop
    );
    if (verbose) {
        trace_event(
            "SL eval=%llu backend ready scratch=%p crop input=%ux%u@%u,%u output=%ux%u@%u,%u",
            static_cast<unsigned long long>(sequence),
            d3d12_private_output(evaluation.backend),
            crop.input_width,
            crop.input_height,
            crop.input_base_x,
            crop.input_base_y,
            crop.output_width,
            crop.output_height,
            crop.output_base_x,
            crop.output_base_y
        );
    }
    diagnostic_note_motion_vectors(
        DiagnosticApi::d3d12,
        mv_native_width,
        mv_native_height,
        mv_native_width == 0U || mv_native_height == 0U
            ? MotionVectorSpace::unknown
            : evaluation.motion_vectors_output_space
                ? MotionVectorSpace::output
                : MotionVectorSpace::input
    );

    static_cast<void>(evaluate_streamline_peripheral_dlaa(
        command_list,
        frame,
        evaluation,
        render_width,
        render_height,
        output_width,
        output_height,
        verbose,
        sequence
    ));

    // Streamline shares NGX preset parameters across viewports. The peripheral
    // options must not be the last options submitted before the center call.
    if (!apply_streamline_options(
            reconstruction.output_width, reconstruction.output_height,
            streamline_settings.center_preset, &evaluation.cropped_viewport
        )) {
        if (verbose) trace_event("SL eval=%llu cropped options failed", static_cast<unsigned long long>(sequence));
        finish_d3d12_streamline(command_list, evaluation.backend, false);
        evaluation.backend = nullptr;
        diagnostic_note_state(DiagnosticApi::d3d12, DiagnosticState::prepare_rejected);
        return false;
    }
    if (verbose) trace_event("SL eval=%llu cropped options applied", static_cast<unsigned long long>(sequence));

    if (verbose) {
        const auto& mv_tag = evaluation.tags[2U];
        trace_event(
            "SL MV space=%s native=%ux%u tagExtent=%ux%u@%u,%u colorNative=%ux%u outputNative=%ux%u distanceIn=%llu distanceOut=%llu",
            evaluation.motion_vectors_output_space ? "output" : "input",
            mv_native_width,
            mv_native_height,
            mv_tag.extent.width,
            mv_tag.extent.height,
            mv_tag.extent.left,
            mv_tag.extent.top,
            color_native_width,
            color_native_height,
            output_native_width,
            output_native_height,
            static_cast<unsigned long long>(mv_to_input),
            static_cast<unsigned long long>(mv_to_output)
        );
    }

    const auto set_constants = real_sl_set_constants.load(std::memory_order_acquire);
    SlConstants constants{};
    bool has_constants{};
    AcquireSRWLockShared(&streamline_lock);
    if (has_cached_sl_constants) {
        constants = cached_sl_constants;
        has_constants = true;
    }
    ReleaseSRWLockShared(&streamline_lock);
    if (nr_original) {
        constants = nr_original->nr_constants;
        has_constants = nr_original->has_nr_constants;
    }
    // Cropped vectors are only meaningful with the matching cropped constants.
    if (!has_constants || !set_constants || !frame) {
        finish_d3d12_streamline(command_list, evaluation.backend, false);
        evaluation.backend = nullptr;
        return false;
    }

    evaluation.original_resources = evaluation.resources;
    evaluation.original_tags = evaluation.tags;
    for (std::size_t i{}; i < evaluation.original_tags.size(); ++i)
        evaluation.original_tags[i].resource = &evaluation.original_resources[i];
    evaluation.has_original_tags = true;
    auto history_crop = reconstruction;
    history_crop.output_base_x -= output_tag.extent.left;
    history_crop.output_base_y -= output_tag.extent.top;
    evaluation.history = {evaluation.viewport.value, history_crop, render_width,
        render_height, output_width, output_height, evaluation.motion_vectors_output_space, true};
    const StreamlineCropHistory* previous{};
    for (const auto& item : streamline_crop_history)
        if (item.viewport == evaluation.viewport.value) { previous = &item; break; }
    bool motion_reset = nr_reset || !previous || !previous->valid;
    if (previous && previous->valid) {
        motion_reset = motion_reset || previous->render_width != render_width || previous->render_height != render_height ||
            previous->output_width != output_width || previous->output_height != output_height ||
            previous->output_space != evaluation.motion_vectors_output_space ||
            previous->crop.input_width != crop.input_width || previous->crop.input_height != crop.input_height ||
            previous->crop.output_width != reconstruction.output_width || previous->crop.output_height != reconstruction.output_height;
    }

    for (std::size_t index{}; index < 3U; ++index) {
        auto& tag = evaluation.tags[index];
        const auto width = resource_width(tag);
        const auto height = resource_height(tag);
        if (width == 0U || height == 0U) {
            finish_d3d12_streamline(command_list, evaluation.backend, false);
            evaluation.backend = nullptr;
            return false;
        }

        const bool output_space = index == 2U &&
            evaluation.motion_vectors_output_space;
        const auto reference_width = output_space ? output_width : render_width;
        const auto reference_height = output_space ? output_height : render_height;
        const auto crop_base_x = output_space ? crop.output_base_x : crop.input_base_x;
        const auto crop_base_y = output_space ? crop.output_base_y : crop.input_base_y;
        const auto crop_width = output_space ? crop.output_width : crop.input_width;
        const auto crop_height = output_space ? crop.output_height : crop.input_height;
        if (reference_width == 0U || reference_height == 0U) {
            finish_d3d12_streamline(command_list, evaluation.backend, false);
            evaluation.backend = nullptr;
            return false;
        }

        const auto crop_end_x = crop_base_x + crop_width;
        const auto crop_end_y = crop_base_y + crop_height;
        const auto left = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(crop_base_x) * width / reference_width
        );
        const auto top = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(crop_base_y) * height / reference_height
        );
        const auto right = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(crop_end_x) * width / reference_width
        );
        const auto bottom = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(crop_end_y) * height / reference_height
        );
        tag.extent.left += left;
        tag.extent.top += top;
        tag.extent.width = right - left;
        tag.extent.height = bottom - top;

        if (verbose && index == 2U) {
            trace_event(
                "SL MV crop space=%s ref=%ux%u crop=%ux%u@%u,%u -> tagged=%ux%u@%u,%u",
                output_space ? "output" : "input",
                reference_width,
                reference_height,
                crop_width,
                crop_height,
                crop_base_x,
                crop_base_y,
                tag.extent.width,
                tag.extent.height,
                tag.extent.left,
                tag.extent.top
            );
        }
    }

    auto& output_resource = evaluation.resources[3U];
    output_resource.native = d3d12_private_output(evaluation.backend);
    output_resource.memory = nullptr;
    output_resource.view = nullptr;
    output_resource.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    output_resource.width = reconstruction.output_width;
    output_resource.height = reconstruction.output_height;
    output_resource.mip_levels = 1U;
    output_resource.array_layers = 1U;
    output_tag.resource = &output_resource;
    output_tag.extent = {0U, 0U, reconstruction.output_width, reconstruction.output_height};
    if (verbose) trace_event("SL eval=%llu cropped tags prepared", static_cast<unsigned long long>(sequence));

    const bool resize_motion = evaluation.motion_vectors_output_space &&
        (reconstruction.output_width != crop.output_width || reconstruction.output_height != crop.output_height);
    float motion_resample_inverse_x = 1.0F, motion_resample_inverse_y = 1.0F;
    CropMotionOffset motion_offset{};
    if (!motion_reset && !constants.reset && !d3d12_evaluation_gaze_reset(evaluation.backend)) {
        const auto reference_width = evaluation.motion_vectors_output_space ? output_width : render_width;
        const auto reference_height = evaluation.motion_vectors_output_space ? output_height : render_height;
        if (constants.motion_vectors_3d || !crop_motion_offset(
                previous->crop, history_crop, !evaluation.motion_vectors_output_space,
                constants.motion_vector_scale.x * reference_width,
                constants.motion_vector_scale.y * reference_height, motion_offset)) {
            motion_reset = true;
            motion_offset = {};
        }
    }
    if (resize_motion || motion_offset.x != 0.0F || motion_offset.y != 0.0F) {
        auto& motion = evaluation.resources[2U];
        auto& tag = evaluation.tags[2U];
        const auto destination_width = resize_motion ? reconstruction.output_width : tag.extent.width;
        const auto destination_height = resize_motion ? reconstruction.output_height : tag.extent.height;
        ID3D12Resource* corrected{};
        if (!constants.motion_vectors_3d && motion.state != 0xFFFFFFFFU) {
            corrected = prepare_crop_motion12(command_list,
                static_cast<ID3D12Resource*>(motion.native), tag.extent.left, tag.extent.top,
                tag.extent.width, tag.extent.height, motion_offset,
                static_cast<D3D12_RESOURCE_STATES>(motion.state), destination_width, destination_height);
        }
        if (corrected) {
            motion_resample_inverse_x = static_cast<float>(tag.extent.width) / destination_width;
            motion_resample_inverse_y = static_cast<float>(tag.extent.height) / destination_height;
            motion.native = corrected;
            motion.memory = nullptr; motion.view = nullptr;
            motion.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            motion.width = destination_width; motion.height = destination_height;
            motion.native_format = DXGI_FORMAT_R32G32_FLOAT;
            motion.mip_levels = motion.array_layers = 1U;
            tag.extent = {0U, 0U, destination_width, destination_height};
        } else if (resize_motion) {
            finish_d3d12_streamline(command_list, evaluation.backend, false);
            evaluation.backend = nullptr;
            diagnostic_note_state(DiagnosticApi::d3d12, DiagnosticState::prepare_rejected);
            return false;
        } else motion_reset = true;
    }

    const auto tag_result = submit_streamline_private_tags(
        evaluation.frame_tagging, frame, evaluation.viewport, evaluation.cropped_viewport, evaluation.tags.data(),
        static_cast<std::uint32_t>(evaluation.tags.size()), command_list
    );
    if (tag_result != 0U) {
        trace_event(
            "SL eval=%llu cropped tag submission failed result=0x%08X",
            static_cast<unsigned long long>(sequence),
            tag_result
        );
        finish_d3d12_streamline(command_list, evaluation.backend, false);
        evaluation.backend = nullptr;
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::prepare_rejected
        );
        return false;
    }
    if (verbose) trace_event("SL eval=%llu cropped tags submitted", static_cast<unsigned long long>(sequence));

    if (set_constants != nullptr && frame != nullptr && has_constants) {
        auto cropped = constants;
        cropped.next = nullptr;
        if (motion_reset || d3d12_evaluation_gaze_reset(evaluation.backend)) {
            cropped.reset = 1;
        }
        const auto mv_reference_width = evaluation.motion_vectors_output_space
            ? output_width : render_width;
        const auto mv_reference_height = evaluation.motion_vectors_output_space
            ? output_height : render_height;
        const auto mv_crop_width = evaluation.motion_vectors_output_space
            ? crop.output_width : crop.input_width;
        const auto mv_crop_height = evaluation.motion_vectors_output_space
            ? crop.output_height : crop.input_height;
        cropped.motion_vector_scale.x *=
            static_cast<float>(mv_reference_width) / mv_crop_width * motion_resample_inverse_x;
        cropped.motion_vector_scale.y *=
            static_cast<float>(mv_reference_height) / mv_crop_height * motion_resample_inverse_y;
        evaluation.nr_constants = cropped;
        evaluation.has_nr_constants = true;
        if (verbose) {
            trace_event(
                "SL MV constants space=%s scale original=%.6f,%.6f cropped=%.6f,%.6f",
                evaluation.motion_vectors_output_space ? "output" : "input",
                constants.motion_vector_scale.x,
                constants.motion_vector_scale.y,
                cropped.motion_vector_scale.x,
                cropped.motion_vector_scale.y
            );
        }
        const auto constants_result = set_constants(&cropped, frame, &evaluation.cropped_viewport);
        if (constants_result == 0U) {
            if (verbose) trace_event("SL eval=%llu motion constants applied", static_cast<unsigned long long>(sequence));
        } else {
            static std::atomic<unsigned> failures{};
            const auto failure = failures.fetch_add(1U);
            if (failure < 8U || failure % 600U == 0U) {
                trace_event("SL cropped constants rejected viewport=%u private=%u result=0x%08X",
                    evaluation.viewport.value, evaluation.cropped_viewport.value, constants_result);
            }
            finish_d3d12_streamline(command_list, evaluation.backend, false);
            evaluation.backend = nullptr;
            return false;
        }
    } else if (has_constants) {
        evaluation.nr_constants = constants;
        evaluation.has_nr_constants = true;
    }
    streamline_foveation_active.store(true, std::memory_order_release);
    if (verbose) trace_event("SL eval=%llu prepare complete", static_cast<unsigned long long>(sequence));
    return true;
}

[[nodiscard]] bool prepare_streamline_nr_passthrough(
    StreamlineEvaluation& evaluation, const void* frame
) noexcept {
    constexpr std::array<std::uint32_t, 4U> required{
        sl_tag_scaling_input,
        sl_tag_depth,
        sl_tag_motion_vectors,
        sl_tag_scaling_output,
    };
    AcquireSRWLockShared(&streamline_lock);
    bool available = has_cached_sl_viewport && has_cached_sl_constants;
    if (available) {
        evaluation.viewport = cached_sl_viewport;
        evaluation.frame_tagging = cached_sl_frame_tagging;
        evaluation.nr_constants = cached_sl_constants;
        evaluation.has_nr_constants = true;
        evaluation.nr_projection = streamline_gaze_projections.find(evaluation.viewport.value,
            gaze_frame_key(frame), GetTickCount64());
        for (std::size_t index{}; index < required.size(); ++index) {
            const auto& source = cached_sl_tags[required[index]];
            if (!source.present || source.resource.native == nullptr) {
                available = false;
                break;
            }
            evaluation.resources[index] = source.resource;
            evaluation.tags[index] = source.tag;
            evaluation.resources[index].next = nullptr;
            evaluation.tags[index].next = nullptr;
            evaluation.tags[index].resource = &evaluation.resources[index];
        }
    }
    ReleaseSRWLockShared(&streamline_lock);
    if (!available) return false;
    const auto view_id = static_cast<DlssViewId>(evaluation.viewport.value) + 1U;
    register_stereo_view(view_id);
    evaluation.settings = settings_for_view(current_settings(), view_id);
    return true;
}

bool prepare_streamline_nr_current(StreamlineEvaluation& evaluation, const void* frame,
    const void* const* inputs, std::uint32_t count) noexcept {
    constexpr std::array<std::uint32_t, 4U> required{
        sl_tag_scaling_input, sl_tag_depth, sl_tag_motion_vectors, sl_tag_scaling_output};
    const auto key = gaze_frame_key(frame);
    bool available{};
    AcquireSRWLockShared(&streamline_lock);
    for (const auto& cached : nr_viewports) {
        SlViewportHandle cropped{};
        std::array<const void*, 16U> redirected{};
        if (!prepare_streamline_sr_inputs(inputs, count, cached.viewport, cropped, redirected)) continue;
        if (!cached.has_constants || cached.constants_frame != key ||
            (cached.frame_tagging && cached.tags_frame != key)) break;
        available = true;
        evaluation.viewport = cached.viewport;
        evaluation.frame_tagging = cached.frame_tagging;
        evaluation.nr_constants = cached.constants;
        evaluation.has_nr_constants = true;
        evaluation.nr_projection = streamline_gaze_projections.find(evaluation.viewport.value,
            key, GetTickCount64());
        for (std::size_t i = 0; i < required.size(); ++i) {
            const auto& source = cached.tags[required[i]];
            if (!source.present || !source.resource.native) { available = false; break; }
            evaluation.resources[i] = source.resource;
            evaluation.tags[i] = source.tag;
            evaluation.tags[i].resource = &evaluation.resources[i];
        }
        break;
    }
    ReleaseSRWLockShared(&streamline_lock);
    if (!available) return false;
    const auto view_id = static_cast<DlssViewId>(evaluation.viewport.value) + 1U;
    register_stereo_view(view_id);
    evaluation.settings = settings_for_view(current_settings(), view_id);
    return true;
}

bool streamline_nr_frame(ID3D12GraphicsCommandList* command_list,
    const StreamlineEvaluation& evaluation, DlssNrFrame& frame) noexcept {
    if (!captured_d3d12_create_flags_valid.load(std::memory_order_acquire)) {
        return false;
    }
    const auto& color = evaluation.tags[0U];
    const auto& depth = evaluation.tags[1U];
    const auto& motion = evaluation.tags[2U];
    const auto& output = evaluation.tags[3U];
    if (color.resource == nullptr || depth.resource == nullptr ||
        motion.resource == nullptr || output.resource == nullptr ||
        color.resource->native == nullptr || depth.resource->native == nullptr ||
        motion.resource->native == nullptr || output.resource->native == nullptr ||
        output.resource->state == 0xFFFFFFFFU) return false;
    const auto input_width = resource_width(color);
    const auto input_height = resource_height(color);
    const auto output_width = resource_width(output);
    const auto output_height = resource_height(output);
    const auto depth_width = resource_width(depth);
    const auto depth_height = resource_height(depth);
    const auto motion_width = resource_width(motion);
    const auto motion_height = resource_height(motion);
    const auto view_id = static_cast<DlssViewId>(evaluation.viewport.value) + 1U;
    frame = DlssNrFrame{
        view_id,
        DlssNrRoute::streamline,
        command_list,
        static_cast<ID3D12Resource*>(output.resource->native),
        static_cast<D3D12_RESOURCE_STATES>(output.resource->state),
        static_cast<ID3D12Resource*>(depth.resource->native),
        static_cast<ID3D12Resource*>(motion.resource->native),
        input_width,
        input_height,
        output_width,
        output_height,
        depth.extent.left,
        depth.extent.top,
        depth_width,
        depth_height,
        motion.extent.left,
        motion.extent.top,
        motion_width,
        motion_height,
        evaluation.nr_constants.motion_vector_scale.x,
        evaluation.nr_constants.motion_vector_scale.y,
        evaluation.nr_constants.depth_inverted != 0,
        evaluation.nr_constants.reset != 0,
        captured_d3d12_create_flags.load(std::memory_order_acquire),
        output.extent.left,
        output.extent.top,
        false,
    };
    frame.motion_state = static_cast<D3D12_RESOURCE_STATES>(motion.resource->state);
    frame.depth_state = static_cast<D3D12_RESOURCE_STATES>(depth.resource->state);
    frame.jitter_uv_x = dlss_nr_ngx_motion_uv_scale(evaluation.nr_constants.jitter_offset.x, input_width);
    frame.jitter_uv_y = dlss_nr_ngx_motion_uv_scale(evaluation.nr_constants.jitter_offset.y, input_height);
    frame.motion_vectors_jittered = evaluation.nr_constants.motion_vectors_jittered != 0;
    frame.motion_vectors_3d = evaluation.nr_constants.motion_vectors_3d != 0;
    frame.center = evaluation.nr_center;
    frame.has_center = evaluation.has_nr_center;
    const bool fixed_nr = nr_eye_tracking_disabled(evaluation.settings);
    frame.reset = frame.reset || (!fixed_nr && evaluation.nr_gaze_reset);
    if (!fixed_nr && !frame.has_center && (evaluation.settings.nr_foveated || nr_game_warp(evaluation.settings))) {
        bool reset{};
        const ScopedGazeProjection projection_scope(view_id, evaluation.nr_projection);
        frame.has_center = calculate_coordinated_center(current_settings(), view_id, frame.color,
            input_width, input_height, output_width, output_height,
            frame.color_base_x, frame.color_base_y, frame.center, reset);
        frame.reset = frame.reset || reset;
        if (!frame.has_center) return false;
    }
    return true;
}

struct StreamlineNrInputScope {
    StreamlineEvaluation original{};
    DlssNrFrame nr_frame{};
    CropGeometry crop{};
    ID3D12Resource* processed{};
    ID3D12GraphicsCommandList* list{};
    const void* token{};
    bool crop_ready{}, gaze_reset{}, history_reset{}, substituted{};
    bool previous_reset{streamline_nr_history_reset};
    bool attempted{}, available{};
    Settings captured_settings{};
    std::optional<NrTagSubstitution<SlResource, SlResourceTag>> tag_substitution;
    StreamlineNrInputScope(ID3D12GraphicsCommandList* command_list, const void* frame,
        const void* const* inputs, std::uint32_t count, const Settings& settings) noexcept
        : list(command_list), token(frame), captured_settings(settings) {
        if (!list) return;
        // Identify the evaluated viewport even when its NR metadata is missing.
        // Never borrow the most recently tagged viewport or consume a pending
        // transition when the evaluation's inputs cannot identify its owner.
        SlViewportHandle viewport{};
        AcquireSRWLockShared(&streamline_lock);
        const bool known = has_cached_sl_options;
        if (known) viewport = cached_sl_options_viewport;
        ReleaseSRWLockShared(&streamline_lock);
        SlViewportHandle private_view{};
        std::array<const void*, 16U> validated{};
        if (!known || !prepare_streamline_sr_inputs(inputs, count, viewport, private_view, validated)) return;
        const auto view_id = static_cast<DlssViewId>(viewport.value) + 1U;
        if (settings.nr_enabled && settings.nr_processing_order == NrProcessingOrder::before_upscaling)
            prepare(inputs, count);
        history_reset = dlss_nr_input_history_reset(view_id, settings.nr_processing_order,
            substituted, nr_frame.input_width, nr_frame.input_height);
        streamline_nr_history_reset = history_reset;
    }
    void prepare(const void* const* inputs, std::uint32_t count) noexcept {
        const auto& settings = captured_settings;
        available = prepare_streamline_nr_current(original, token, inputs, count);
        if (!available) return;
        if (!streamline_nr_frame(list, original, nr_frame)) return;
        {
            GazeProjection projection{};
            AcquireSRWLockShared(&streamline_lock);
            projection = streamline_gaze_projections.find(original.viewport.value,
                gaze_frame_key(token), GetTickCount64());
            ReleaseSRWLockShared(&streamline_lock);
            const ScopedGazeProjection projection_scope(nr_frame.view_id, projection);
            auto alignment_settings = settings;
            alignment_settings.enabled = true;
            crop_ready = calculate_coordinated_crop(alignment_settings, nr_frame.view_id, nr_frame.color,
                nr_frame.input_width, nr_frame.input_height, nr_frame.output_width, nr_frame.output_height,
                nr_frame.color_base_x, nr_frame.color_base_y, crop, gaze_reset, nullptr, &nr_frame.center);
            nr_frame.has_center = nr_frame.has_center || crop_ready;
        }
        nr_frame.shared_sr_crop = crop;
        nr_frame.has_shared_sr_crop = crop_ready;
        nr_frame.reset = nr_frame.reset || (!nr_eye_tracking_disabled(settings) && gaze_reset);
        const auto& color = original.tags[0U];
        nr_frame.color = static_cast<ID3D12Resource*>(color.resource->native);
        nr_frame.color_state = static_cast<D3D12_RESOURCE_STATES>(color.resource->state);
        nr_frame.color_base_x = color.extent.left;
        nr_frame.color_base_y = color.extent.top;
        D3D12NrTimingScope timing{list, settings.nr_foveated, true};
        if (color.resource->state != 0xFFFFFFFFU) {
            attempted = true;
            processed = prepare_dlss_nr_input(nr_frame, original.settings);
        }
        timing.finish(processed != nullptr);
        if (processed) {
            tag_substitution.emplace(original.resources, original.tags,
                [](void* context, const SlResourceTag* tags, std::uint32_t count) {
                    const auto& scope = *static_cast<StreamlineNrInputScope*>(context);
                    return submit_streamline_tags(scope.original.frame_tagging, scope.token,
                        scope.original.viewport, tags, count, scope.list);
                }, this);
            substituted = tag_substitution->apply(processed);
            if (!substituted) processed = nullptr;
        }
    }
    ~StreamlineNrInputScope() {
        if (!attempted && captured_settings.nr_enabled && captured_settings.nr_processing_order == NrProcessingOrder::before_upscaling)
            note_dlss_nr_skipped(DlssNrRoute::streamline, captured_settings, "Missing or mismatched viewport tags, constants, flags, or resource state");
        streamline_nr_history_reset = previous_reset;
        tag_substitution.reset();
    }
};

void evaluate_streamline_nr(ID3D12GraphicsCommandList* command_list,
    const StreamlineEvaluation& evaluation, std::uint32_t result) noexcept {
    if (result != 0U || !evaluation.settings.nr_enabled || !command_list ||
        !evaluation.has_nr_constants) return;
    DlssNrFrame frame{};
    if (!streamline_nr_frame(command_list, evaluation, frame)) return;
    if (evaluation.settings.nr_processing_order == NrProcessingOrder::before_upscaling) {
        bool reset{};
        frame.has_shared_sr_crop = calculate_coordinated_crop(current_settings(), frame.view_id,
            frame.color, frame.input_width, frame.input_height, frame.output_width, frame.output_height,
            frame.color_base_x, frame.color_base_y, frame.shared_sr_crop, reset);
        draw_dlss_nr_border(frame, evaluation.settings);
        return;
    }
    D3D12NrTimingScope timing{command_list, evaluation.settings.nr_foveated};
    const bool evaluated = evaluate_dlss_nr(frame, evaluation.settings);
    timing.finish(evaluated);
}

std::uint32_t hook_sl_dlss_set_options(
    const void* const viewport,
    const SlDlssOptions* const options
) {
    const auto original = real_sl_dlss_set_options.load(
        std::memory_order_acquire
    );
    if (original == nullptr) return 0x18U;
    // Preserve the game's complete options and extension chain. Our cropped
    // passes have separate viewports and use the trampoline directly.
    const auto result = original(viewport, options);
    if (result != 0U || viewport == nullptr || options == nullptr) return result;
    // The local layout describes v3. Never overread an older version, truncate
    // an unknown version, or reconstruct an extension chain we do not own.
    const auto* view = static_cast<const SlViewportHandle*>(viewport);
    const bool supported = options->struct_version == 3 && options->next == nullptr &&
        view->struct_version == 1 && view->next == nullptr;
    AcquireSRWLockExclusive(&streamline_lock);
    has_cached_sl_options = supported;
    if (supported) { cached_sl_options = *options; cached_sl_options_viewport = *view; }
    ReleaseSRWLockExclusive(&streamline_lock);
    if (!supported) return result;

    if (exposure_log_due(1, view->value)) {
        trace_event("EXPOSURE v1 tick=%llu api=Streamline viewport=%u options_version=%u pre=%.9g scale=%.9g hdr=%u auto_exposure=%u (game options; metadata_only; support_capture; 5s/view)",
            GetTickCount64(), view->value, options->struct_version, options->pre_exposure,
            options->exposure_scale, unsigned(options->color_buffers_hdr), unsigned(options->use_auto_exposure));
    }

    static std::atomic<bool> logged_state_initialized{};
    static std::atomic<std::uint32_t> logged_state_mode{0xFFFFFFFFU};
    static std::atomic<std::uint32_t> logged_state_width{};
    static std::atomic<std::uint32_t> logged_state_height{};
    const bool first_state =
        !logged_state_initialized.exchange(true, std::memory_order_relaxed);
    const auto previous_mode = logged_state_mode.exchange(
        options->mode,
        std::memory_order_relaxed
    );
    const auto previous_width = logged_state_width.exchange(
        options->output_width,
        std::memory_order_relaxed
    );
    const auto previous_height = logged_state_height.exchange(
        options->output_height,
        std::memory_order_relaxed
    );
    if (first_state || previous_mode != options->mode ||
        previous_width != options->output_width ||
        previous_height != options->output_height) {
        trace_event(
            "slDLSSSetOptions state viewport=%p mode=%u output=%ux%u",
            viewport,
            options->mode,
            options->output_width,
            options->output_height
        );
    }

    return result;
}

std::uint32_t hook_sl_set_tag(
    const void* const viewport,
    const void* const tags,
    const std::uint32_t count,
    void* const command_buffer
) {
    static std::atomic<std::uint32_t> tag_logs{};
    const auto log_index = tag_logs.fetch_add(1U, std::memory_order_relaxed);
    if (log_index < 8U) {
        trace_event(
            "slSetTag enter viewport=%p tags=%p count=%u command=%p",
            viewport,
            tags,
            count,
            command_buffer
        );
    }
    cache_streamline_tags(viewport, tags, count, false);
    if (log_index < 8U) trace_event("slSetTag cache complete index=%u", log_index);
    const auto original = real_sl_set_tag.load(std::memory_order_acquire);
    const auto result = original == nullptr
        ? 0x18U
        : original(viewport, tags, count, command_buffer);
    if (log_index < 4U) {
        trace_event("slSetTag forwarded index=%u result=0x%08X", log_index, result);
    }
    return result;
}

std::uint32_t hook_sl_set_tag_for_frame(
    const void* const frame,
    const void* const viewport,
    const void* const tags,
    const std::uint32_t count,
    void* const command_buffer
) {
    static std::atomic<std::uint32_t> frame_tag_logs{};
    const auto log_index = frame_tag_logs.fetch_add(1U, std::memory_order_relaxed);
    if (log_index < 8U) {
        trace_event(
            "slSetTagForFrame enter frame=%p viewport=%p tags=%p count=%u command=%p",
            frame,
            viewport,
            tags,
            count,
            command_buffer
        );
    }
    cache_streamline_tags(viewport, tags, count, true, frame);
    if (log_index < 8U) trace_event("slSetTagForFrame cache complete index=%u", log_index);
    const auto original = real_sl_set_tag_for_frame.load(
        std::memory_order_acquire
    );
    const auto result = original == nullptr
        ? 0x18U
        : original(frame, viewport, tags, count, command_buffer);
    if (log_index < 4U) {
        trace_event("slSetTagForFrame forwarded index=%u result=0x%08X", log_index, result);
    }
    return result;
}

std::uint32_t hook_sl_set_constants(
    const void* const values,
    const void* const frame,
    const void* const viewport
) {
    static std::atomic<std::uint32_t> constant_entry_logs{};
    if (constant_entry_logs.fetch_add(1U, std::memory_order_relaxed) < 8U) {
        trace_event(
            "slSetConstants enter values=%p frame=%p viewport=%p",
            values,
            frame,
            viewport
        );
    }
    if (values != nullptr) {
        AcquireSRWLockExclusive(&streamline_lock);
        cached_sl_constants = *static_cast<const SlConstants*>(values);
        cached_sl_constants.next = nullptr;
        has_cached_sl_constants = true;
        ReleaseSRWLockExclusive(&streamline_lock);
        static std::atomic<std::uint32_t> constant_logs{};
        if (constant_logs.fetch_add(1U, std::memory_order_relaxed) < 4U) {
            trace_event("slSetConstants captured values=%p frame=%p viewport=%p", values, frame, viewport);
        }
    }
    const auto original = real_sl_set_constants.load(
        std::memory_order_acquire
    );
    const auto result = original == nullptr ? 0x18U : original(values, frame, viewport);
    if (values && viewport && frame) {
        const auto id = static_cast<const SlViewportHandle*>(viewport)->value;
        auto projection = gaze_projection_from_matrix(
            static_cast<const SlConstants*>(values)->camera_view_to_clip.values);
        if (result != 0U || static_cast<const SlConstants*>(values)->orthographic_projection != 0)
            projection = {};
        const auto camera_frame_key = gaze_frame_key(frame);
        AcquireSRWLockExclusive(&streamline_lock);
        const auto* constants = static_cast<const SlConstants*>(values);
        const float camera_position[3]{constants->camera_position.x,
            constants->camera_position.y, constants->camera_position.z};
        const float camera_right[3]{constants->camera_right.x,
            constants->camera_right.y, constants->camera_right.z};
        const auto pose = result == 0U && constants->orthographic_projection == 0
            ? gaze_camera_pose(camera_position, camera_right) : GazeCameraPose{};
        streamline_gaze_projections.record(id, camera_frame_key, GetTickCount64(), projection, pose);
        auto& cached = nr_viewport_cache(*static_cast<const SlViewportHandle*>(viewport));
        cached.constants = *static_cast<const SlConstants*>(values);
        cached.constants.next = nullptr;
        cached.constants_frame = camera_frame_key;
        cached.has_constants = result == 0U;
        ReleaseSRWLockExclusive(&streamline_lock);
    }
    const auto n = constant_entry_logs.load(std::memory_order_relaxed);
    if (n <= 4U) {
        trace_event("slSetConstants forwarded n=%u result=0x%08X", n, result);
    }
    return result;
}

std::uint32_t hook_sl_get_feature_function(
    const std::uint32_t feature,
    const char* const name,
    void** const function
) {
    const auto original = real_sl_get_feature_function.load(
        std::memory_order_acquire
    );
    static std::atomic<std::uint32_t> get_feature_calls{};
    const auto call = get_feature_calls.fetch_add(1U, std::memory_order_relaxed);
    trace_event("HOOKDBG slGetFeatureFunction[%u] ENTER feature=%u name=%s function_slot=%p original=%p", call, feature, name != nullptr ? name : "<null>", function, reinterpret_cast<void*>(original));
    if (original == nullptr) {
        trace_event("HOOKDBG slGetFeatureFunction[%u] original=NULL", call);
        return 0x18U;
    }
    trace_event("HOOKDBG slGetFeatureFunction[%u] ORIGINAL CALL BEGIN", call);
    const auto result = original(feature, name, function);
    trace_event("HOOKDBG slGetFeatureFunction[%u] ORIGINAL CALL END result=0x%08X returned=%p", call, result, function != nullptr ? *function : nullptr);
    if (function != nullptr && *function != nullptr) trace_pointer_context("slGetFeatureFunction-return", *function);
    if (result == 0U && feature == 0U && name != nullptr &&
        function != nullptr && *function != nullptr &&
        std::strcmp(name, "slDLSSSetOptions") == 0) {
        const auto target = reinterpret_cast<SlDlssSetOptionsFn>(*function);
        if (target != &hook_sl_dlss_set_options) {
            // Detour the returned code address: previously cached pointers
            // must be intercepted too. Do not overwrite its trampoline later.
            static_cast<void>(capture_streamline_options_target(*function));
        }
        trace_event(
            "slGetFeatureFunction captured slDLSSSetOptions target=%p returned_wrapper=%p",
            reinterpret_cast<void*>(target),
            reinterpret_cast<void*>(&hook_sl_dlss_set_options)
        );
    }
    trace_event("HOOKDBG slGetFeatureFunction[%u] EXIT result=0x%08X returned=%p", call, result, function != nullptr ? *function : nullptr);
    return result;
}

void stamp_streamline_output(ID3D12GraphicsCommandList* list, std::uint32_t result) {
    if (result || !eye_calibration_enabled() || !list) return;
    SlResource resource{}; SlResourceTag tag{}; std::uint64_t view{};
    AcquireSRWLockShared(&streamline_lock);
    const auto& output = cached_sl_tags[sl_tag_scaling_output];
    if (has_cached_sl_viewport && output.present) {
        resource = output.resource; tag = output.tag; view = std::uint64_t(cached_sl_viewport.value) + 1;
    }
    ReleaseSRWLockShared(&streamline_lock);
    if (!view || !resource.native || resource.state == 0xFFFFFFFFU) return;
    tag.resource = &resource;
    register_stereo_view(view);
    (void)settings_for_view(current_settings(), view);
    eye_calibration_stamp12(list, static_cast<ID3D12Resource*>(resource.native), view,
        tag.extent.left, tag.extent.top, resource_width(tag), resource_height(tag),
        static_cast<D3D12_RESOURCE_STATES>(resource.state));
}

std::uint32_t hook_sl_evaluate_feature(
    const std::uint32_t feature,
    const void* const frame,
    const void* const* const inputs,
    const std::uint32_t input_count,
    void* const command_buffer
) {
    const auto original = real_sl_evaluate_feature.load(
        std::memory_order_acquire
    );
    static std::atomic<std::uint32_t> eval_entries{};
    const auto eval_entry = eval_entries.fetch_add(1U, std::memory_order_relaxed);
    if (eval_entry < 8U) {
        trace_event(
            "slEvaluateFeature[%u] feature=%u frame=%p count=%u command=%p original=%p",
            eval_entry, feature, frame, input_count, command_buffer,
            reinterpret_cast<void*>(original)
        );
    }
    if (original == nullptr) return 0x18U;
    // A Vulkan command buffer is a dispatchable handle, never an IUnknown.
    // Streamline's native NGX calls already carry the full Vulkan contract;
    // use that same processing path without rewriting tags or options twice.
    if(command_buffer && vulkan_command_device(static_cast<VkCommandBuffer>(command_buffer)))
        return original(feature,frame,inputs,input_count,command_buffer);
    detect_afw_runtime();
    if (feature == sl_feature_dlss_rr || ((d3d12_lower_hook_enabled() || quad_view_app_composited()) && feature == 0U)) {
        // Keep the game's viewport/tags/options intact through upstream hooks. The nested
        // native DX12 path owns lower-hook SR and all RR. RR must not enter
        // StreamlineEvaluationScope: that would suppress its nested NGX feature 13
        // before processing, gaze resolution, and calibration stamping can run.
        // NGX dispatch still selects the configured higher or lower hook for RR.
        // DX11 still needs normal option discovery and native-fallback handling.
        ID3D12GraphicsCommandList* dx12{};
        const bool dx12_call = command_buffer && SUCCEEDED(
            static_cast<IUnknown*>(command_buffer)->QueryInterface(IID_PPV_ARGS(&dx12)));
        if (dx12) dx12->Release();
        if (!command_buffer || dx12_call) {
            EnterCriticalSection(&streamline_evaluation_lock);
            // These private viewport histories miss this full-frame AFW call.
            // Reset them once if the host returns to ordinary Streamline SR/NR.
            for (auto& history : streamline_crop_history) {
                skip_dlss_nr_history(static_cast<DlssViewId>(history.viewport) + 1U);
                history.valid = false;
                history.afw_skipped = true;
            }
            const SlViewportHandle viewport_type{};
            if (inputs && input_count <= 32U) for (std::uint32_t i = 0; i < input_count; ++i) {
                const auto* base = static_cast<const SlBaseStructure*>(inputs[i]);
                if (base && std::memcmp(&base->struct_type, &viewport_type.struct_type, sizeof(SlStructType)) == 0)
                    skip_dlss_nr_history(static_cast<DlssViewId>(static_cast<const SlViewportHandle*>(inputs[i])->value) + 1U);
            }
            streamline_foveation_active.store(false, std::memory_order_release);
            LeaveCriticalSection(&streamline_evaluation_lock);
            return original(feature, frame, inputs, input_count, command_buffer);
        }
    }
    if (feature != 0U) {
        StreamlineEvaluationScope scope;
        const auto passthrough = original(feature, frame, inputs, input_count, command_buffer);
        if (eval_entry < 4U) {
            trace_event("slEvaluateFeature non-DLSS feature=%u result=0x%08X", feature, passthrough);
        }
        return passthrough;
    }
    EnterCriticalSection(&streamline_evaluation_lock);
    struct EvaluationUnlock { ~EvaluationUnlock() { LeaveCriticalSection(&streamline_evaluation_lock); } } unlock;
    bootstrap_streamline_options_hook();
    bool have_matching_options{};
    AcquireSRWLockShared(&streamline_lock);
    if (has_cached_sl_options && inputs && input_count <= 32U) {
        for (std::uint32_t i = 0; i < input_count; ++i) {
            const auto* base = static_cast<const SlBaseStructure*>(inputs[i]);
            if (base && std::memcmp(&base->struct_type, &cached_sl_options_viewport.struct_type,
                    sizeof(SlStructType)) == 0 &&
                static_cast<const SlViewportHandle*>(inputs[i])->value == cached_sl_options_viewport.value) {
                have_matching_options = true;
            }
        }
    }
    ReleaseSRWLockShared(&streamline_lock);
    if (have_matching_options) {
        ID3D12GraphicsCommandList* dx12{};
        const bool supported_renderer = command_buffer && SUCCEEDED(
            static_cast<IUnknown*>(command_buffer)->QueryInterface(IID_PPV_ARGS(&dx12)));
        if (dx12) dx12->Release();
        have_matching_options = supported_renderer;
    }
    streamline_native_fallback_active = !have_matching_options;
    if (!have_matching_options) {
        ++streamline_native_fallback_calls;
        diagnostic_note_state(DiagnosticApi::d3d12, DiagnosticState::streamline_waiting_for_ngx);
        // We did not observe this viewport's options. Forward the original
        // Streamline call unchanged WITHOUT suppressing the nested NGX hooks.
        // Those can build private features from complete evaluation metadata.
        // If no compatible NGX call occurs, the game continues in passthrough.
        const auto result = original(feature, frame, inputs, input_count, command_buffer);
        return result;
    }
    static std::atomic<std::uint64_t> evaluation_sequence{};
    const auto sequence = evaluation_sequence.fetch_add(
        1U,
        std::memory_order_relaxed
    );
    const bool verbose = sequence < 16U;
    if (verbose) {
        trace_event(
            "SL eval=%llu enter frame=%p inputs=%p count=%u command=%p enabled=%s",
            static_cast<unsigned long long>(sequence),
            frame,
            inputs,
            input_count,
            command_buffer,
            current_settings().enabled ? "yes" : "no"
        );
    }
    const DebugExposureScope exposure_scope(current_streamline_debug_exposure(frame, inputs, input_count));
    const auto live_settings = current_settings();
    NrPipelineTimingScope pipeline_timing{static_cast<ID3D12GraphicsCommandList*>(command_buffer), live_settings};
    StreamlineNrInputScope nr_input{static_cast<ID3D12GraphicsCommandList*>(command_buffer),
        frame, inputs, input_count, live_settings};
    ScopedCoordinatedCrop nr_crop{nr_input.crop_ready ? nr_input.nr_frame.view_id : 0U,
        nr_input.crop, nr_input.gaze_reset, nr_input.nr_frame.has_center ? &nr_input.nr_frame.center : nullptr};
    if (!live_settings.enabled) {
        streamline_crop_history.clear();
        restore_streamline_options();
        streamline_foveation_active.store(false, std::memory_order_release);
        diagnostic_note_state(DiagnosticApi::d3d12, DiagnosticState::disabled);
        StreamlineEvaluation nr_evaluation{};
        if (live_settings.nr_enabled) {
            static_cast<void>(prepare_streamline_nr_passthrough(nr_evaluation, frame));
        }
        StreamlineEvaluationScope scope;
        D3D12PeripheralTimingScope sr_timing{
            static_cast<ID3D12GraphicsCommandList*>(command_buffer),
            D3D12TimingKind::native_dlss
        };
        sr_timing.begin();
        const auto result = original(
            feature,
            frame,
            inputs,
            input_count,
            command_buffer
        );
        sr_timing.finish(result == 0U);
        evaluate_streamline_nr(
            static_cast<ID3D12GraphicsCommandList*>(command_buffer),
            live_settings.nr_processing_order == NrProcessingOrder::before_upscaling && nr_input.available
                ? nr_input.original : nr_evaluation,
            result
        );
        stamp_streamline_output(static_cast<ID3D12GraphicsCommandList*>(command_buffer), result);
        return result;
    }

    StreamlineEvaluation evaluation{};
    auto* const command_list = static_cast<ID3D12GraphicsCommandList*>(
        command_buffer
    );
    const bool prepared = prepare_streamline_evaluation(
        command_list,
        frame,
        inputs,
        input_count,
        evaluation,
        verbose,
        sequence,
        nr_input.processed,
        nr_input.history_reset,
        live_settings.nr_processing_order == NrProcessingOrder::before_upscaling && nr_input.available
            ? &nr_input.original : nullptr
    );
    if (!prepared) {
        // Preparation may have changed output dimensions before a later failure.
        // Restore them before forwarding the game's uncropped evaluation.
        restore_streamline_options();
        if (evaluation.has_original_tags) {
            static_cast<void>(submit_streamline_tags(evaluation.frame_tagging, frame,
                evaluation.viewport, evaluation.original_tags.data(),
                static_cast<std::uint32_t>(evaluation.original_tags.size()), command_list));
        }
        streamline_foveation_active.store(false, std::memory_order_release);
    }
    D3D12PeripheralTimingScope sr_timing{
        command_list, prepared ? D3D12TimingKind::foveated_dlss
                               : D3D12TimingKind::native_dlss
    };
    sr_timing.begin();
    if (verbose) trace_event("SL eval=%llu original begin foveated=%s", static_cast<unsigned long long>(sequence), evaluation.backend != nullptr ? "yes" : "no");
    std::uint32_t result{};
    {
        const auto display = prepared ? d3d12_evaluation_crop(evaluation.backend) : CropGeometry{};
        const auto reconstruction = prepared ? d3d12_reconstruction_crop(evaluation.backend) : CropGeometry{};
        const bool scaled = prepared && (display.output_width != reconstruction.output_width ||
            display.output_height != reconstruction.output_height);
        StreamlineEvaluationScope scope(scaled ? display.input_width : 0U,
            scaled ? display.input_height : 0U);
        result = original(
            feature,
            frame,
            prepared ? evaluation.cropped_inputs.data() : inputs,
            input_count,
            command_buffer
        );
    }
    sr_timing.finish(result == 0U);
    if (verbose) trace_event("SL eval=%llu original end result=0x%08X", static_cast<unsigned long long>(sequence), result);
    evaluation.history.valid = prepared && result == 0U;
    bool updated_history{};
    for (auto& item : streamline_crop_history) {
        if (item.viewport == evaluation.viewport.value) {
            item = evaluation.history;
            item.viewport = evaluation.viewport.value;
            updated_history = true;
            break;
        }
    }
    if (!updated_history && prepared) streamline_crop_history.push_back(evaluation.history);
    const bool foveated = evaluation.backend != nullptr;
    if (verbose) trace_event("SL eval=%llu composite begin", static_cast<unsigned long long>(sequence));
    finish_d3d12_streamline(
        command_list,
        evaluation.backend,
        result == 0U
    );
    if (evaluation.peripheral_ready) {
        restore_peripheral_dlaa_output(
            command_list,
            evaluation.peripheral
        );
    }
    if (result == 0U && live_settings.nr_enabled &&
        live_settings.nr_processing_order == NrProcessingOrder::before_upscaling && nr_input.available) {
        evaluate_streamline_nr(command_list, nr_input.original, result);
    } else if (result == 0U && live_settings.nr_enabled &&
        live_settings.nr_processing_order == NrProcessingOrder::after_upscaling) {
        StreamlineEvaluation nr_evaluation{};
        if (prepare_streamline_nr_passthrough(nr_evaluation, frame)) {
            nr_evaluation.nr_center = evaluation.nr_center;
            nr_evaluation.has_nr_center = evaluation.has_nr_center;
            nr_evaluation.nr_gaze_reset = evaluation.nr_gaze_reset;
            evaluate_streamline_nr(command_list, nr_evaluation, result);
        }
    }
    if (verbose) trace_event("SL eval=%llu composite end", static_cast<unsigned long long>(sequence));
    diagnostic_note_result(DiagnosticApi::d3d12, result);
    if (foveated && result == 0U) {
        diagnostic_note_state(DiagnosticApi::d3d12, DiagnosticState::active);
    } else if (foveated) {
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::ngx_evaluation_failed
        );
    }
    stamp_streamline_output(command_list, result);
    return result;
}

[[nodiscard]] std::uint32_t d3d12_game_feature(const NgxHandle*) noexcept;
void note_evaluation_begin(
    const DiagnosticApi api,
    const NgxParameters* const parameters,
    const NgxHandle* const handle,
    const NgxOutputExtent output = {}
) noexcept {
    auto input_width = get_ui(
        parameters,
        "DLSS.Render.Subrect.Dimensions.Width"
    );
    auto input_height = get_ui(
        parameters,
        "DLSS.Render.Subrect.Dimensions.Height"
    );
    if (input_width == 0U) input_width = get_ui(parameters, "Width");
    if (input_height == 0U) input_height = get_ui(parameters, "Height");
    diagnostic_note_evaluate(
        api,
        input_width,
        input_height,
        get_ui(parameters, "OutWidth"),
        get_ui(parameters, "OutHeight")
    );
    note_stereo_view_evaluation(reinterpret_cast<std::uintptr_t>(handle),
        api == DiagnosticApi::d3d11 ? 11U : 12U, input_width, input_height,
        get_ui(parameters, "OutWidth") ? get_ui(parameters, "OutWidth") : output.width,
        get_ui(parameters, "OutHeight") ? get_ui(parameters, "OutHeight") : output.height);
    if(api==DiagnosticApi::d3d12&&!inside_streamline_evaluation&&
        (d3d12_game_feature(handle)==1U||d3d12_game_feature(handle)==13U)) {
        const auto id=reinterpret_cast<std::uintptr_t>(handle);
        quad_view_observe12(id,stereo_view_generation(id),
            get_ui(parameters,"OutWidth")?get_ui(parameters,"OutWidth"):output.width,
            get_ui(parameters,"OutHeight")?get_ui(parameters,"OutHeight"):output.height);
        static std::atomic<bool> previous_quad{};const bool active=quad_view_app_composited();
        if(previous_quad.exchange(active)!=active)trace_event(active?
            "DLSS QUAD application-composited mode: four recurring game views, default order=peripheral-left,center-left,peripheral-right,center-right; FG uses peripheral guides":
            "DLSS QUAD application-composited mode ended: returning to ordinary view processing");
    }
}

[[nodiscard]] bool is_dlss_feature(const std::uint32_t feature) noexcept {
    return feature == 1U || feature == 13U;
}

void remember_d3d12_game_view(
    const NgxHandle* const handle,
    const std::uint32_t feature,
    const NgxOutputExtent output = {}
) {
    if (handle == nullptr || !is_dlss_feature(feature)) return;
    register_stereo_view(static_cast<DlssViewId>(
        reinterpret_cast<std::uintptr_t>(handle)
    ));
    std::lock_guard lock(d3d12_game_views_mutex);
    for (auto& view : d3d12_game_views) {
        if (view.handle == handle) {
            view.feature = feature;
            if (output.width && output.height) view.output = output;
            return;
        }
    }
    d3d12_game_views.push_back({handle, feature, output});
}

[[nodiscard]] NgxOutputExtent d3d12_game_output_extent(const NgxHandle* handle) noexcept {
    std::lock_guard lock(d3d12_game_views_mutex);
    for (const auto& view : d3d12_game_views)
        if (view.handle == handle) return view.output;
    return {}; // Late attachment retains the existing evaluation dimensions.
}

[[nodiscard]] std::uint32_t d3d12_game_feature(
    const NgxHandle* const handle
) noexcept {
    std::lock_guard lock(d3d12_game_views_mutex);
    for (const auto& view : d3d12_game_views) {
        if (view.handle == handle) return view.feature;
    }
    return 1U;
}

[[nodiscard]] bool has_d3d12_game_view(
    const NgxHandle* const handle
) noexcept {
    if (handle == nullptr) return false;
    std::lock_guard lock(d3d12_game_views_mutex);
    for (const auto& view : d3d12_game_views) {
        if (view.handle == handle) return true;
    }
    return false;
}

void forget_d3d12_game_view(const NgxHandle* const handle) noexcept {
    fg_forget_feature(handle);
    if (handle == nullptr) return;
    const auto view_id = static_cast<DlssViewId>(
        reinterpret_cast<std::uintptr_t>(handle)
    );
    {
        std::lock_guard lock(d3d12_game_views_mutex);
        for (auto iterator = d3d12_game_views.begin();
             iterator != d3d12_game_views.end(); ++iterator) {
            if (iterator->handle != handle) continue;
            d3d12_game_views.erase(iterator);
            break;
        }
    }
    release_peripheral_dlaa_view(view_id);
    release_d3d12_view(view_id);
    unregister_stereo_view(view_id);
    forget_gaze_view(view_id);
}

void enable_output_subrects(
    const std::uint32_t feature,
    NgxParameters* const parameters
) noexcept {
    if (is_dlss_feature(feature) && parameters != nullptr) {
        parameters->Set("DLSS.Enable.Output.Subrects", 1);
    }
}

NgxResult runtime_init_d3d11(const D3D11RuntimeCallbacks& runtime,
    const unsigned long long application_id,
    const wchar_t* const application_data_path,
    ID3D11Device* const device,
    const void* const feature_common_info,
    const std::uint32_t sdk_version
) {
    const auto original = runtime.init.load(std::memory_order_acquire);
    if (original == nullptr) return 0xBAD00007U;
    const auto result = original(
        application_id, application_data_path, device,
        feature_common_info, sdk_version
    );
    if (ngx_succeeded(result)) {
        remember_d3d11_ngx_init(
            application_id, application_data_path,
            feature_common_info, sdk_version
        );
        trace_event(
            "Captured public D3D11 NGX init app=%llu sdk=%u",
            application_id,
            sdk_version
        );
    }
    return result;
}

NgxResult hook_core_init_d3d11(
    const unsigned long long application_id,
    const wchar_t* const application_data_path,
    ID3D11Device* const device,
    const void* const feature_common_info,
    const std::uint32_t sdk_version
) {
    const auto original = real_core_init_d3d11.load(std::memory_order_acquire);
    if (original == nullptr) return 0xBAD00007U;
    const auto result = original(
        application_id, application_data_path, device,
        feature_common_info, sdk_version
    );
    if (ngx_succeeded(result)) {
        remember_d3d11_ngx_init(
            application_id, application_data_path,
            feature_common_info, sdk_version
        );
        trace_event(
            "Captured core D3D11 NGX init app=%llu sdk=%u",
            application_id,
            sdk_version
        );
    }
    return result;
}

NgxResult hook_init_d3d12(
    const unsigned long long application_id,
    const wchar_t* const application_data_path,
    ID3D12Device* const device,
    const void* const feature_common_info,
    const std::uint32_t sdk_version
) {
    const auto original = real_init_d3d12.load(std::memory_order_acquire);
    return original == nullptr ? 0xBAD00007U : original(
        application_id, application_data_path, device,
        feature_common_info, sdk_version
    );
}

NgxResult hook_core_init_d3d12(
    const unsigned long long application_id,
    const wchar_t* const application_data_path,
    ID3D12Device* const device,
    const void* const feature_common_info,
    const std::uint32_t sdk_version
) {
    const auto original = real_core_init_d3d12.load(std::memory_order_acquire);
    return original == nullptr ? 0xBAD00007U : original(
        application_id, application_data_path, device,
        feature_common_info, sdk_version
    );
}

NgxResult hook_shutdown_d3d12_1(ID3D12Device* const device) {
    const auto original = real_shutdown_d3d12_1.load(std::memory_order_acquire);
    return original == nullptr ? 0xBAD00007U : original(device);
}

NgxResult hook_core_shutdown_d3d12_1(ID3D12Device* const device) {
    const auto original = real_core_shutdown_d3d12_1.load(std::memory_order_acquire);
    return original == nullptr ? 0xBAD00007U : original(device);
}

[[nodiscard]] HMODULE find_core_runtime() noexcept {
    // Keep exactly one core callback family for the process. In particular,
    // NVIDIA's nvngx.dll can later load _nvngx.dll internally; switching then
    // would cross-wire its wrappers with the second DLL's feature handles.
    static std::atomic<HMODULE> selected{};
    if (const auto result = selected.load(std::memory_order_acquire)) return result;
    static std::mutex discovery_mutex;
    static HMODULE rejected_alias{};
    try {
        std::lock_guard lock(discovery_mutex);
        if (const auto result = selected.load(std::memory_order_relaxed)) return result;
        auto candidate = GetModuleHandleW(L"_nvngx.dll");
        if (!candidate) {
            candidate = GetModuleHandleW(L"nvngx.dll");
            if (!candidate || candidate == rejected_alias) return nullptr;
            std::array<wchar_t, 32768> path{};
            const auto length = GetModuleFileNameW(candidate, path.data(), static_cast<DWORD>(path.size()));
            if (!length || length >= path.size()) return nullptr;
            const auto complete_api = [&](const char* create, const char* evaluate, const char* release) {
                return GetProcAddress(candidate, create) && GetProcAddress(candidate, evaluate) &&
                    GetProcAddress(candidate, release);
            };
            const bool complete_exports = complete_api("NVSDK_NGX_D3D11_CreateFeature",
                "NVSDK_NGX_D3D11_EvaluateFeature", "NVSDK_NGX_D3D11_ReleaseFeature") ||
                complete_api("NVSDK_NGX_D3D12_CreateFeature", "NVSDK_NGX_D3D12_EvaluateFeature",
                    "NVSDK_NGX_D3D12_ReleaseFeature");
            const bool proxy_exports = GetProcAddress(candidate, "InitializeASI") ||
                GetProcAddress(candidate, "CreateDXGIFactory") || GetProcAddress(candidate, "NVSDK_NGX_GetSnippetVersion");
            DWORD unused{};
            const DWORD bytes = GetFileVersionInfoSizeW(path.data(), &unused);
            bool accepted{};
            if (bytes && bytes <= 1024U * 1024U && complete_exports && !proxy_exports) {
                std::vector<std::byte> version(bytes);
                if (GetFileVersionInfoW(path.data(), 0, bytes, version.data())) {
                    struct Translation { WORD language, code_page; };
                    Translation* translations{};
                    UINT size{};
                    if (VerQueryValueW(version.data(), L"\\VarFileInfo\\Translation",
                            reinterpret_cast<void**>(&translations), &size)) {
                        for (UINT i = 0; i < size / sizeof(Translation) && i < 32U && !accepted; ++i) {
                            const auto field = [&](const wchar_t* key) -> std::wstring_view {
                                wchar_t query[128]{};
                                swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\%ls",
                                    translations[i].language, translations[i].code_page, key);
                                wchar_t* value{}; UINT chars{};
                                if (!VerQueryValueW(version.data(), query, reinterpret_cast<void**>(&value), &chars) ||
                                    !value || !chars) return {};
                                return {value, wcsnlen_s(value, chars)};
                            };
                            accepted = is_nvidia_ngx_core_alias_identity({path.data(), length}, field(L"CompanyName"),
                                field(L"OriginalFilename"), field(L"ProductName"), complete_exports, proxy_exports);
                        }
                    }
                }
            }
            if (!accepted) {
                rejected_alias = candidate;
                trace_event("NGX core alias ignored: nvngx.dll is not an identified NVIDIA core (%ls)", path.data());
                return nullptr;
            }
        }
        HMODULE retained{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(candidate), &retained) || retained != candidate) return nullptr;
        selected.store(retained, std::memory_order_release);
        trace_event("NGX core callback owner selected module=%p (retained until game exit)", retained);
        return retained;
    } catch (...) { return nullptr; }
}

// Private transport must bypass Cheeky's public hooks while retaining the
// exact snippet selected by the incoming DX11 call (including NVIDIA OTA).
[[nodiscard]] FARPROC transport_export(HMODULE module, const char* name) noexcept {
    const auto get_proc = real_get_proc_address.load(std::memory_order_acquire);
    const auto target = get_proc ? get_proc(module, name) : nullptr;
    AcquireSRWLockShared(&direct_hook_lock);
    auto original = target;
    for (std::size_t i = 0; i < direct_hook_count; ++i) {
        if (direct_hook_targets[i] == reinterpret_cast<void*>(target)) {
            original = reinterpret_cast<FARPROC>(direct_hook_originals[i]); break;
        }
    }
    ReleaseSRWLockShared(&direct_hook_lock);
    return original;
}
[[nodiscard]] D3D11TransportNgx current_transport_ngx(const D3D11RuntimeCallbacks& runtime) noexcept {
    // Core Init_Ext initializes the selected snippet on the private device.
    // Feature callbacks must come from that same snippet, never a cached
    // selection of the game's DLL or RealVR's intercepted core evaluator.
    static std::mutex selection_mutex;
    static std::array<D3D11TransportNgx, d3d11_runtime_capacity> selections{};
    std::lock_guard lock(selection_mutex);
    const auto public_runtime = runtime.module.load(std::memory_order_acquire);
    if (!public_runtime) return {};
    D3D11TransportNgx* selected{};
    for (auto& entry : selections) {
        if (entry.feature_module == public_runtime) return entry;
        if (!entry.feature_module && !selected) selected = &entry;
    }
    const auto core_runtime = find_core_runtime();
    if (!selected || !core_runtime) return {};
    D3D11TransportNgx ngx{};
    ngx.init_ext = reinterpret_cast<NgxD3D12InitExtFn>(transport_export(core_runtime, "NVSDK_NGX_D3D12_Init_Ext"));
    ngx.allocate_parameters = reinterpret_cast<NgxD3D12AllocateParametersFn>(transport_export(core_runtime, "NVSDK_NGX_D3D12_AllocateParameters"));
    ngx.backend = {
        reinterpret_cast<CreateD3D12Fn>(transport_export(public_runtime, "NVSDK_NGX_D3D12_CreateFeature")),
        reinterpret_cast<EvaluateD3D12Fn>(transport_export(public_runtime, "NVSDK_NGX_D3D12_EvaluateFeature")),
        reinterpret_cast<ReleaseD3D12Fn>(transport_export(public_runtime, "NVSDK_NGX_D3D12_ReleaseFeature")),
    };
    ngx.shutdown = reinterpret_cast<NgxD3D12Shutdown1Fn>(transport_export(public_runtime, "NVSDK_NGX_D3D12_Shutdown1"));
    ngx.get_application_id = reinterpret_cast<NgxGetApplicationIdFn>(transport_export(public_runtime, "NVSDK_NGX_GetApplicationId"));
    ngx.get_api_version = reinterpret_cast<NgxGetApiVersionFn>(transport_export(public_runtime, "NVSDK_NGX_GetAPIVersion"));
    if (!ngx.init_ext || !ngx.allocate_parameters || !ngx.shutdown || !ngx.backend.create_feature ||
        !ngx.backend.evaluate_feature || !ngx.backend.release_feature) return {};
    HMODULE retained{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(public_runtime), &retained) || retained != public_runtime) return {};
    ngx.runtime_module = core_runtime;
    ngx.feature_module = retained;
    *selected = ngx;
    std::array<wchar_t, 2048> path{};
    GetModuleFileNameW(retained, path.data(), static_cast<DWORD>(path.size()));
    trace_event("Private DX12 transport uses core initialization module=%p and active DX11 SR snippet module=%p path=%ls",
        core_runtime, retained, path.data());
    return ngx;
}

constexpr std::array<const char*, 6U> dlss_preset_parameter_names{
    "DLSS.Hint.Render.Preset.DLAA",
    "DLSS.Hint.Render.Preset.Quality",
    "DLSS.Hint.Render.Preset.Balanced",
    "DLSS.Hint.Render.Preset.Performance",
    "DLSS.Hint.Render.Preset.UltraPerformance",
    "DLSS.Hint.Render.Preset.UltraQuality",
};

class NgxPresetOverrideScope {
public:
    NgxPresetOverrideScope(
        const NgxParameters* const parameters,
        const std::uint32_t preset,
        const bool rr = false
    ) noexcept {
        names_ = rr ? rr_presets : dlss_preset_parameter_names.data();
        if (parameters == nullptr || preset == 0U) return;
        parameters_ = const_cast<NgxParameters*>(parameters);
        for (std::size_t index{}; index < saved_.size(); ++index) {
            int signed_value{};
            if (ngx_succeeded(parameters_->Get(
                    names_[index],
                    &signed_value
                ))) {
                saved_[index] = static_cast<std::uint32_t>(signed_value);
            } else {
                saved_[index] = get_ui(
                    parameters_,
                    names_[index]
                );
            }
            parameters_->Set(
                names_[index],
                preset
            );
        }
        active_ = true;
    }

    void restore() noexcept {
        if (!active_ || parameters_ == nullptr) return;
        for (std::size_t index{}; index < saved_.size(); ++index) {
            parameters_->Set(
                names_[index],
                saved_[index]
            );
        }
        active_ = false;
    }

    ~NgxPresetOverrideScope() { restore(); }

private:
    const char* const* names_{};
    NgxParameters* parameters_{};
    std::array<std::uint32_t, 6U> saved_{};
    bool active_{};
};

void prepare_d3d11_direct_peripheral(const D3D11RuntimeCallbacks& runtime,
    ID3D11DeviceContext* const context,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    const Settings& settings,
    const D3D11PeripheralEvaluateFeatureFn evaluate_feature,
    D3D11PeripheralDlaaResult& result
) noexcept {
    if (!settings.enabled || !settings.peripheral_dlaa_enabled) {
        release_d3d11_peripheral_dlaa_view(handle);
        return;
    }
    auto create_feature = runtime.create.load(std::memory_order_acquire);
    if (create_feature == nullptr) {
        create_feature = real_core_create_d3d11.load(std::memory_order_acquire);
    }
    auto release_feature = runtime.release.load(std::memory_order_acquire);
    if (release_feature == nullptr) {
        release_feature = real_core_release_d3d11.load(
            std::memory_order_acquire
        );
    }
    if (create_feature == nullptr || evaluate_feature == nullptr ||
        release_feature == nullptr) {
        return;
    }
    static_cast<void>(evaluate_d3d11_peripheral_dlaa(
        context, handle, parameters, settings,
        create_feature, evaluate_feature, release_feature, result
    ));
}

bool evaluate_d3d11_quad_periphery(const D3D11RuntimeCallbacks& runtime,
    ID3D11DeviceContext* context,const NgxHandle* handle,const NgxParameters* parameters,const Settings& settings) noexcept {
    D3D11PeripheralDlaaResult peripheral{};
    prepare_d3d11_direct_peripheral(runtime,context,handle,parameters,settings,
        runtime.evaluate.load(std::memory_order_acquire),peripheral);
    const bool composed=compose_d3d11_peripheral_view(context,handle,parameters,peripheral);
    release_d3d11_peripheral_dlaa_result(peripheral);
    if(composed){
        diagnostic_note_state(DiagnosticApi::d3d11,DiagnosticState::active);
        diagnostic_note_d3d11_execution_path(D3D11ExecutionPath::dx11_direct);
        diagnostic_note_d3d11_transport_status(D3D11TransportStatus::not_attempted);
        diagnostic_note_result(DiagnosticApi::d3d11,1U);
    }else{
        static std::atomic<unsigned> failures{};
        const auto n=++failures;if(n<=8||(n%300)==0)trace_event("Quad peripheral full-view DLSS rejected handle=%p; retaining game full-view DLSS preset=%u scale=%.3f",
            handle,settings.peripheral_dlaa_preset,settings.peripheral_dlaa_scale);
    }
    return composed;
}

// Bound creation diagnostics per route and feature: first eight, then powers of two.
// These report observed calls, not proof that a created feature was evaluated.
template<class Fn, class Context>
NgxResult traced_feature_create(Fn original, Context context, std::uint32_t feature,
    NgxParameters* parameters, NgxHandle** handle, unsigned route) {
    static std::array<std::array<std::atomic<std::uint64_t>, 16>, 4> counts{};
    const auto count = ++counts[route][(std::min)(feature, 15U)];
    const bool report = count <= 8 || (count & (count-1)) == 0;
    const char* routes[]{"D3D11-public", "D3D11-core", "D3D12-public", "D3D12-core"};
    const char* name = feature == 1 ? "SR" : feature == 11 ? "FrameGeneration" :
        feature == 13 ? "RayReconstruction" : "Other";
    const auto creation_started = GetTickCount64();
    if (report) trace_event("FEATURE_CREATE begin route=%s feature=%u(%s) count=%llu input=%ux%u output=%ux%u flags=0x%08X original=%p context=%p",
        routes[route], feature, name, count, parameters ? get_ui(parameters,"Width") : 0,
        parameters ? get_ui(parameters,"Height") : 0, parameters ? get_ui(parameters,"OutWidth") : 0,
        parameters ? get_ui(parameters,"OutHeight") : 0,
        parameters && (feature == 1 || feature == 13) ? get_ngx_integer_bits(parameters,"DLSS.Feature.Create.Flags") : 0,
        reinterpret_cast<void*>(original), context);
    const auto result = original(context, feature, parameters, handle);
    if (report) trace_event("FEATURE_CREATE end route=%s feature=%u(%s) count=%llu result=0x%08X handle=%p elapsed_ms=%llu",
        routes[route], feature, name, count, unsigned(result),
        ngx_succeeded(result) && handle ? *handle : nullptr, GetTickCount64()-creation_started);
    return result;
}

NgxResult runtime_create_d3d11(const D3D11RuntimeCallbacks& runtime,
    ID3D11DeviceContext* const context,
    const std::uint32_t feature,
    NgxParameters* const parameters,
    NgxHandle** const handle
) {
    const auto original = runtime.create.load(std::memory_order_acquire);
    if (original == nullptr) return 0xBAD00007U;
    diagnostic_note_create(DiagnosticApi::d3d11);

    // Do not force output subrects on the game's feature. The foveated DX11
    // path uses a separate private feature whose creation-time output size is
    // the crop size, so the game feature can keep its original contract.
    const NgxOutputExtent output_extent{get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight")};
    const auto result = traced_feature_create(original, context, feature, parameters, handle, 0);
    if (ngx_succeeded(result) && handle != nullptr && *handle != nullptr &&
        feature == 1U) {
        fg_remember_feature(*handle,parameters);
        register_d3d11_game_feature(
            *handle,
            feature,
            original,
            runtime.release.load(std::memory_order_acquire),
            output_extent
        );
        register_stereo_view(static_cast<DlssViewId>(
            reinterpret_cast<std::uintptr_t>(*handle)
        ));
    }
    return result;
}

NgxResult hook_core_create_d3d11(
    ID3D11DeviceContext* const context,
    const std::uint32_t feature,
    NgxParameters* const parameters,
    NgxHandle** const handle
) {
    const auto original = real_core_create_d3d11.load(std::memory_order_acquire);
    if (original == nullptr) return 0xBAD00007U;
    diagnostic_note_create(DiagnosticApi::d3d11);

    const NgxOutputExtent output_extent{get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight")};
    const auto result = traced_feature_create(original, context, feature, parameters, handle, 1);
    if (ngx_succeeded(result) && handle != nullptr && *handle != nullptr &&
        feature == 1U) {
        fg_remember_feature(*handle,parameters);
        register_d3d11_game_feature(
            *handle,
            feature,
            original,
            real_core_release_d3d11.load(std::memory_order_acquire),
            output_extent, true
        );
    }
    return result;
}

NgxResult evaluate_d3d11_impl(const D3D11RuntimeCallbacks& runtime,
    ID3D11DeviceContext* const context,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    const NgxProgressCallback callback
) {
    const auto original = runtime.evaluate.load(std::memory_order_acquire);
    if (original == nullptr) return 0xBAD00007U;
    if (!is_d3d11_private_handle(handle)) {
        if (!adopt_d3d11_game_feature(handle, parameters,
                runtime.create.load(std::memory_order_acquire),
                runtime.release.load(std::memory_order_acquire))) {
            // Passed through untouched, but still a DLSS call the game made.
            diagnostic_note_evaluate(DiagnosticApi::d3d11, get_ui(parameters, "Width"), get_ui(parameters, "Height"),
                get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight"));
            diagnostic_note_state(DiagnosticApi::d3d11, DiagnosticState::late_attach_incomplete);
            return original(context, handle, parameters, callback);
        }
        register_stereo_view(static_cast<DlssViewId>(
            reinterpret_cast<std::uintptr_t>(handle)
        ));
    }
    note_evaluation_begin(DiagnosticApi::d3d11, parameters, handle, d3d11_game_output_extent(handle));
    const auto settings = settings_for_view(current_settings(),reinterpret_cast<uintptr_t>(handle));

    if (!settings.enabled && !settings.fg.enabled &&
        !settings.nr_enabled) {
        diagnostic_note_state(DiagnosticApi::d3d11, DiagnosticState::disabled);
        diagnostic_note_d3d11_execution_path(
            D3D11ExecutionPath::disabled_passthrough
        );
        diagnostic_note_d3d11_transport_status(
            D3D11TransportStatus::not_attempted
        );
        D3D11DlssTimingScope timing{
            context, settings.quad_view_region==1?D3D11DlssTimingKind::native_peripheral:D3D11DlssTimingKind::native
        };
        const auto result = original(context, handle, parameters, callback);
        diagnostic_note_result(DiagnosticApi::d3d11, result);
        return result;
    }

    if(settings.quad_view_region==1){
        if(evaluate_d3d11_quad_periphery(runtime,context,handle,parameters,settings))return 1U;
        NgxPresetOverrideScope preset{parameters,settings.peripheral_dlaa_preset};
        D3D11DlssTimingScope native_timing{context,D3D11DlssTimingKind::native_peripheral};
        const auto result=original(context,handle,parameters,callback);
        diagnostic_note_state(DiagnosticApi::d3d11,DiagnosticState::prepare_rejected);
        diagnostic_note_d3d11_execution_path(D3D11ExecutionPath::game_fallback);
        diagnostic_note_result(DiagnosticApi::d3d11,result);return result;
    }
    NgxResult transport_result{};
    if (!uses_d3d12_transport(settings)) {
        diagnostic_note_d3d11_transport_status(
            D3D11TransportStatus::not_attempted
        );
    }
    if (uses_d3d12_transport(settings)) {
        NgxPresetOverrideScope center_preset{
            parameters, settings.center_preset
        };
        if (evaluate_d3d11_via_d3d12(
                context, handle, parameters, settings,
                current_transport_ngx(runtime), transport_result)) {
            release_d3d11_peripheral_dlaa_view(handle);
            diagnostic_note_d3d11_execution_path(
                D3D11ExecutionPath::dx12_transport
            );
            diagnostic_note_state(DiagnosticApi::d3d11, DiagnosticState::active);
            diagnostic_note_result(DiagnosticApi::d3d11, transport_result);
            return transport_result;
        }
    }

    D3D11PeripheralDlaaResult peripheral{};
    prepare_d3d11_direct_peripheral(runtime,
        context,
        handle,
        parameters,
        settings,
        original,
        peripheral
    );
    NgxPresetOverrideScope center_preset{
        parameters, settings.center_preset
    };
    auto* const evaluation = prepare_d3d11_private(
        context,
        handle,
        parameters,
        settings
    );
    if (evaluation != nullptr && peripheral.output_srv != nullptr) {
        d3d11_set_composite_base(
            evaluation,
            peripheral.output_srv,
            peripheral.working_width,
            peripheral.working_height
        );
    }
    release_d3d11_peripheral_dlaa_result(peripheral);
    const auto* const private_handle = d3d11_private_handle(evaluation);
    if (evaluation == nullptr || private_handle == nullptr) {
        if(!settings.quad_view_mode)center_preset.restore();
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::prepare_rejected
        );
        diagnostic_note_d3d11_execution_path(
            D3D11ExecutionPath::game_fallback
        );
        D3D11DlssTimingScope timing{
            context, settings.quad_view_region==1?D3D11DlssTimingKind::native_peripheral:D3D11DlssTimingKind::native
        };
        const auto result = original(context, handle, parameters, callback);
        diagnostic_note_result(DiagnosticApi::d3d11, result);
        return result;
    }

    NgxResult result{};
    {
        D3D11DlssTimingScope timing{
            context, D3D11DlssTimingKind::foveated
        };
        result = original(context, private_handle, parameters, callback);
    }
    finish_d3d11(context, parameters, evaluation, result);
    center_preset.restore();

    // If the private feature ever rejects a frame, its parameter block has now
    // been restored by finish_d3d11. Fall back to the game's original feature
    // so a bad mod frame does not blank the game's output.
    if (!ngx_succeeded(result)) {
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::ngx_evaluation_failed
        );
        diagnostic_note_d3d11_execution_path(
            D3D11ExecutionPath::game_fallback
        );
        D3D11DlssTimingScope timing{
            context, settings.quad_view_region==1?D3D11DlssTimingKind::native_peripheral:D3D11DlssTimingKind::native
        };
        NgxPresetOverrideScope fallback_preset{settings.quad_view_mode?parameters:nullptr,settings.center_preset};
        result = original(context, handle, parameters, callback);
    } else {
        diagnostic_note_d3d11_execution_path(
            D3D11ExecutionPath::dx11_direct
        );
        diagnostic_note_state(DiagnosticApi::d3d11, DiagnosticState::active);
    }

    diagnostic_note_result(DiagnosticApi::d3d11, result);
    return result;
}

NgxResult evaluate_d3d11_c_impl(const D3D11RuntimeCallbacks& runtime,
    ID3D11DeviceContext* const context,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    const NgxProgressCallbackC callback
) {
    const auto original = runtime.evaluate_c.load(std::memory_order_acquire);
    if (original == nullptr) return 0xBAD00007U;
    if (!is_d3d11_private_handle(handle)) {
        if (!adopt_d3d11_game_feature(handle, parameters,
                runtime.create.load(std::memory_order_acquire),
                runtime.release.load(std::memory_order_acquire))) {
            // Passed through untouched, but still a DLSS call the game made.
            diagnostic_note_evaluate(DiagnosticApi::d3d11, get_ui(parameters, "Width"), get_ui(parameters, "Height"),
                get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight"));
            diagnostic_note_state(DiagnosticApi::d3d11, DiagnosticState::late_attach_incomplete);
            return original(context, handle, parameters, callback);
        }
        register_stereo_view(static_cast<DlssViewId>(
            reinterpret_cast<std::uintptr_t>(handle)
        ));
    }
    note_evaluation_begin(DiagnosticApi::d3d11, parameters, handle, d3d11_game_output_extent(handle));
    const auto settings = settings_for_view(current_settings(),reinterpret_cast<uintptr_t>(handle));

    if (!settings.enabled && !settings.fg.enabled &&
        !settings.nr_enabled) {
        diagnostic_note_state(DiagnosticApi::d3d11, DiagnosticState::disabled);
        diagnostic_note_d3d11_execution_path(
            D3D11ExecutionPath::disabled_passthrough
        );
        diagnostic_note_d3d11_transport_status(
            D3D11TransportStatus::not_attempted
        );
        D3D11DlssTimingScope timing{
            context, settings.quad_view_region==1?D3D11DlssTimingKind::native_peripheral:D3D11DlssTimingKind::native
        };
        const auto result = original(context, handle, parameters, callback);
        diagnostic_note_result(DiagnosticApi::d3d11, result);
        return result;
    }

    if(settings.quad_view_region==1){
        if(evaluate_d3d11_quad_periphery(runtime,context,handle,parameters,settings))return 1U;
        NgxPresetOverrideScope preset{parameters,settings.peripheral_dlaa_preset};
        D3D11DlssTimingScope native_timing{context,D3D11DlssTimingKind::native_peripheral};
        const auto result=original(context,handle,parameters,callback);
        diagnostic_note_state(DiagnosticApi::d3d11,DiagnosticState::prepare_rejected);
        diagnostic_note_d3d11_execution_path(D3D11ExecutionPath::game_fallback);
        diagnostic_note_result(DiagnosticApi::d3d11,result);return result;
    }
    NgxResult transport_result{};
    if (!uses_d3d12_transport(settings)) {
        diagnostic_note_d3d11_transport_status(
            D3D11TransportStatus::not_attempted
        );
    }
    if (uses_d3d12_transport(settings)) {
        NgxPresetOverrideScope center_preset{
            parameters, settings.center_preset
        };
        if (evaluate_d3d11_via_d3d12(
                context, handle, parameters, settings,
                current_transport_ngx(runtime), transport_result)) {
            release_d3d11_peripheral_dlaa_view(handle);
            diagnostic_note_d3d11_execution_path(
                D3D11ExecutionPath::dx12_transport
            );
            diagnostic_note_state(DiagnosticApi::d3d11, DiagnosticState::active);
            diagnostic_note_result(DiagnosticApi::d3d11, transport_result);
            return transport_result;
        }
    }

    D3D11PeripheralDlaaResult peripheral{};
    prepare_d3d11_direct_peripheral(runtime,
        context,
        handle,
        parameters,
        settings,
        runtime.evaluate.load(std::memory_order_acquire),
        peripheral
    );
    NgxPresetOverrideScope center_preset{
        parameters, settings.center_preset
    };
    auto* const evaluation = prepare_d3d11_private(
        context,
        handle,
        parameters,
        settings
    );
    if (evaluation != nullptr && peripheral.output_srv != nullptr) {
        d3d11_set_composite_base(
            evaluation,
            peripheral.output_srv,
            peripheral.working_width,
            peripheral.working_height
        );
    }
    release_d3d11_peripheral_dlaa_result(peripheral);
    const auto* const private_handle = d3d11_private_handle(evaluation);
    if (evaluation == nullptr || private_handle == nullptr) {
        if(!settings.quad_view_mode)center_preset.restore();
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::prepare_rejected
        );
        diagnostic_note_d3d11_execution_path(
            D3D11ExecutionPath::game_fallback
        );
        D3D11DlssTimingScope timing{
            context, settings.quad_view_region==1?D3D11DlssTimingKind::native_peripheral:D3D11DlssTimingKind::native
        };
        const auto result = original(context, handle, parameters, callback);
        diagnostic_note_result(DiagnosticApi::d3d11, result);
        return result;
    }

    NgxResult result{};
    {
        D3D11DlssTimingScope timing{
            context, D3D11DlssTimingKind::foveated
        };
        result = original(context, private_handle, parameters, callback);
    }
    finish_d3d11(context, parameters, evaluation, result);
    center_preset.restore();
    if (!ngx_succeeded(result)) {
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::ngx_evaluation_failed
        );
        diagnostic_note_d3d11_execution_path(
            D3D11ExecutionPath::game_fallback
        );
        D3D11DlssTimingScope timing{
            context, settings.quad_view_region==1?D3D11DlssTimingKind::native_peripheral:D3D11DlssTimingKind::native
        };
        NgxPresetOverrideScope fallback_preset{settings.quad_view_mode?parameters:nullptr,settings.center_preset};
        result = original(context, handle, parameters, callback);
    } else {
        diagnostic_note_d3d11_execution_path(
            D3D11ExecutionPath::dx11_direct
        );
        diagnostic_note_state(DiagnosticApi::d3d11, DiagnosticState::active);
    }

    diagnostic_note_result(DiagnosticApi::d3d11, result);
    return result;
}

thread_local unsigned calibration_evaluation_depth{};
template<class Invoke>
NgxResult evaluate_with_eye_calibration(ID3D11DeviceContext* context, const NgxHandle* handle,
    const NgxParameters* parameters, Invoke invoke) {
    struct Depth {
        bool outer = calibration_evaluation_depth++ == 0;
        ~Depth() { --calibration_evaluation_depth; }
    } depth;
    // Games can reuse the parameter bag for an optimal-settings query (BG3
    // leaves its flat-window size in OutWidth). Native DLSS keeps the created
    // output, so normalize before foveation, transport and marker stamping;
    // otherwise only a corner of the output is composited. Streamline supplies
    // its own extents, as in the DX12 path.
    const bool normalize = depth.outer && !inside_streamline_evaluation && !is_d3d11_private_handle(handle);
    const auto created_output = normalize ? d3d11_game_output_extent(handle) : NgxOutputExtent{};
    const auto evaluated_width = get_ui(parameters, "OutWidth");
    const auto evaluated_height = get_ui(parameters, "OutHeight");
    // Late-adopted features have no observed creation contract. Preserve both
    // input and output dimensions until the game recreates the feature.
    const NgxEvaluationExtentScope extent_scope(
        created_output.width && created_output.height ? parameters : nullptr, created_output);
    if (created_output.width && created_output.height && evaluated_width && evaluated_height &&
        (evaluated_width != created_output.width || evaluated_height != created_output.height)) {
        static std::atomic<std::uint64_t> normalized{};
        const auto count = ++normalized;
        if (count <= 8U || (count & (count - 1U)) == 0U)
            trace_event("D3D11 evaluation output normalized handle=%p OutWidth=%ux%u created=%ux%u count=%llu",
                handle, evaluated_width, evaluated_height, created_output.width, created_output.height,
                static_cast<unsigned long long>(count));
    }
    if (depth.outer && !is_d3d11_private_handle(handle))
        log_ngx_exposure<ID3D11Resource>(11, handle, parameters);
    const QuadD3D11DispatchScope quad_dispatch{context,depth.outer};
    if(quad_dispatch.ticket){static std::atomic<bool> noted{};if(!noted.exchange(true))
        trace_event("FG NGX D3D11/runtime dispatch gate active (stereo or quad)");}
    const EyeIdentitySampleScope eye_identity_sample;
    const auto result = invoke();
    // All temporary NGX parameters and private composites have been restored
    // before this point. Tag only the outer game evaluation's final output.
    if (depth.outer && ngx_succeeded(result) && parameters && !is_d3d11_private_handle(handle)) {
        ID3D11Resource *output{}, *color{}, *z{}, *motion{};
        if (ngx_succeeded(parameters->Get("Output", &output)) && output &&
            ngx_succeeded(parameters->Get("Color", &color)) && color &&
            ngx_succeeded(parameters->Get("Depth", &z)) && z &&
            ngx_succeeded(parameters->Get("MotionVectors", &motion)) && motion) {
            const auto settings=current_settings();quad_view_configure(settings.quad_manual_assignment,settings.quad_show_numbers,settings.quad_saved_roles.data(),settings.quad_saved_source_count);
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;output->QueryInterface(IID_PPV_ARGS(&texture));
            CheekyQuadSourceD3D11V1 source{};source.version=CHEEKY_QUAD_VIEWS_VERSION;source.size=sizeof(source);
            source.dlss_view=reinterpret_cast<std::uint64_t>(handle);source.registration_generation=stereo_view_generation(source.dlss_view);
            source.context=context;source.texture=texture.Get();source.x=get_ui(parameters,"DLSS.Output.Subrect.Base.X");source.y=get_ui(parameters,"DLSS.Output.Subrect.Base.Y");
            source.width=get_ui(parameters,"OutWidth");source.height=get_ui(parameters,"OutHeight");
            if(!quad_view_observe11(source)&&eye_calibration_enabled())eye_calibration_stamp(context, output, source.dlss_view,source.x,source.y,source.width,source.height);
            fg_publish_shader11(context,handle,parameters);
            fg_publish_quad11(context,handle,parameters);
            if (!eye_identity_sample.sampled()) eye_identity_sample_d3d11_passthrough(context, handle, parameters);
        }
    }
    return result;
}
NgxResult runtime_release_d3d11(const D3D11RuntimeCallbacks& runtime, NgxHandle* const handle) {
    fg_forget_feature(handle);
    const auto original = runtime.release.load(std::memory_order_acquire);
    release_d3d11_transport_view(handle);
    release_d3d11_peripheral_dlaa_view(handle);
    unregister_d3d11_game_feature(handle);
    const auto view_id = static_cast<DlssViewId>(
        reinterpret_cast<std::uintptr_t>(handle)
    );
    unregister_stereo_view(view_id);
    forget_gaze_view(view_id);
    return original == nullptr ? 0xBAD00007U : original(handle);
}

template<std::size_t Slot> struct D3D11RuntimeHooks {
    static NgxResult init(unsigned long long app, const wchar_t* path, ID3D11Device* device,
        const void* info, std::uint32_t sdk) {
        return runtime_init_d3d11(d3d11_runtimes[Slot], app, path, device, info, sdk);
    }
    static NgxResult create(ID3D11DeviceContext* context, std::uint32_t feature,
        NgxParameters* parameters, NgxHandle** handle) {
        return runtime_create_d3d11(d3d11_runtimes[Slot], context, feature, parameters, handle);
    }
    static NgxResult evaluate(ID3D11DeviceContext* context, const NgxHandle* handle,
        const NgxParameters* parameters, NgxProgressCallback callback) {
        const auto& runtime = d3d11_runtimes[Slot];
        if (Slot != 0 || !calibration_evaluation_depth)
            diagnostic_note_dlss_source(DiagnosticApi::d3d11, Slot != 0);
        // A named DLL can forward into an OTA DLL, including during private
        // evaluation. Only the outer call may foveate, count, and stamp it.
        if (calibration_evaluation_depth) {
            const auto original = runtime.evaluate.load(std::memory_order_acquire);
            return original ? original(context, handle, parameters, callback) : 0xBAD00007U;
        }
        return evaluate_with_eye_calibration(context, handle, parameters,
            [&] { return evaluate_d3d11_impl(runtime, context, handle, parameters, callback); });
    }
    static NgxResult evaluate_c(ID3D11DeviceContext* context, const NgxHandle* handle,
        const NgxParameters* parameters, NgxProgressCallbackC callback) {
        const auto& runtime = d3d11_runtimes[Slot];
        if (Slot != 0 || !calibration_evaluation_depth)
            diagnostic_note_dlss_source(DiagnosticApi::d3d11, Slot != 0);
        if (calibration_evaluation_depth) {
            const auto original = runtime.evaluate_c.load(std::memory_order_acquire);
            return original ? original(context, handle, parameters, callback) : 0xBAD00007U;
        }
        return evaluate_with_eye_calibration(context, handle, parameters,
            [&] { return evaluate_d3d11_c_impl(runtime, context, handle, parameters, callback); });
    }
    static NgxResult release(NgxHandle* handle) {
        return runtime_release_d3d11(d3d11_runtimes[Slot], handle);
    }
};
NgxResult hook_init_d3d11(unsigned long long app, const wchar_t* path, ID3D11Device* device,
    const void* info, std::uint32_t sdk) {
    return D3D11RuntimeHooks<0>::init(app, path, device, info, sdk);
}
NgxResult hook_create_d3d11(ID3D11DeviceContext* context, std::uint32_t feature,
    NgxParameters* parameters, NgxHandle** handle) {
    return D3D11RuntimeHooks<0>::create(context, feature, parameters, handle);
}
NgxResult hook_evaluate_d3d11(ID3D11DeviceContext* context, const NgxHandle* handle,
    const NgxParameters* parameters, NgxProgressCallback callback) {
    return D3D11RuntimeHooks<0>::evaluate(context, handle, parameters, callback);
}
NgxResult hook_evaluate_d3d11_c(ID3D11DeviceContext* context, const NgxHandle* handle,
    const NgxParameters* parameters, NgxProgressCallbackC callback) {
    return D3D11RuntimeHooks<0>::evaluate_c(context, handle, parameters, callback);
}
NgxResult hook_release_d3d11(NgxHandle* handle) {
    return D3D11RuntimeHooks<0>::release(handle);
}

NgxResult hook_core_release_d3d11(NgxHandle* const handle) {
    fg_forget_feature(handle);
    const auto original = real_core_release_d3d11.load(std::memory_order_acquire);
    release_d3d11_transport_view(handle);
    release_d3d11_peripheral_dlaa_view(handle);
    unregister_d3d11_game_feature(handle);
    const auto view_id = static_cast<DlssViewId>(
        reinterpret_cast<std::uintptr_t>(handle)
    );
    unregister_stereo_view(view_id);
    forget_gaze_view(view_id);
    return original == nullptr ? 0xBAD00007U : original(handle);
}

NgxResult runtime_create_d3d12(
    ID3D12GraphicsCommandList* const command_list,
    const std::uint32_t feature,
    NgxParameters* const parameters,
    NgxHandle** const handle
) {
    const auto original = (inside_rr_runtime ? real_rr_create_d3d12 : current_d3d12_runtime ? current_d3d12_runtime->create : real_create_d3d12).load(std::memory_order_acquire);
    if (original == nullptr) return 0xBAD00007U;
    detect_afw_runtime();
    D3D12NgxInterceptionScope scope;
    if (!scope.outermost()) {
        return traced_feature_create(original, command_list, feature, parameters, handle, 2);
    }
    if (feature == 1U && parameters && streamline_create_width && streamline_create_height) {
        trace_event("SL center NGX create input optimal=%ux%u actual=%ux%u output=%ux%u flags=0x%08X",
            get_ui(parameters, "Width"), get_ui(parameters, "Height"),
            streamline_create_width, streamline_create_height,
            get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight"),
            get_ngx_integer_bits(parameters, "DLSS.Feature.Create.Flags"));
    }
    StreamlineCreateExtentScope extent_scope(parameters,
        feature == 1U ? streamline_create_width : 0U,
        feature == 1U ? streamline_create_height : 0U);
    diagnostic_note_create(DiagnosticApi::d3d12);
    if (is_dlss_feature(feature) && parameters != nullptr) {
        captured_d3d12_create_flags.store(
            get_ngx_integer_bits(parameters, "DLSS.Feature.Create.Flags"),
            std::memory_order_release
        );
        captured_d3d12_create_flags_valid.store(true, std::memory_order_release);
    }
    const NgxOutputExtent output_extent{get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight")};
    const auto result = traced_feature_create(original, command_list, feature, parameters, handle, 2);
    if (ngx_succeeded(result) && handle != nullptr) {
        remember_d3d12_game_view(*handle, feature, output_extent);
        if (feature == 1U) fg_remember_feature(*handle,parameters);
    }
    return result;
}

NgxResult hook_core_create_d3d12(
    ID3D12GraphicsCommandList* const command_list,
    const std::uint32_t feature,
    NgxParameters* const parameters,
    NgxHandle** const handle
) {
    const auto original = real_core_create_d3d12.load(std::memory_order_acquire);
    if (original == nullptr) return 0xBAD00007U;
    detect_afw_runtime();
    if (protected_ngx_core_enabled()) {
        if (afw_reject_core_reentry()) return 0xBAD00007U;
        // Let the lower create hook track its own handle and output contract.
        return traced_feature_create(original, command_list, feature, parameters, handle, 3);
    }
    D3D12NgxInterceptionScope scope;
    if (!scope.outermost()) {
        return traced_feature_create(original, command_list, feature, parameters, handle, 3);
    }
    if (feature == 1U && parameters && streamline_create_width && streamline_create_height) {
        trace_event("SL center NGX create input optimal=%ux%u actual=%ux%u output=%ux%u flags=0x%08X",
            get_ui(parameters, "Width"), get_ui(parameters, "Height"),
            streamline_create_width, streamline_create_height,
            get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight"),
            get_ngx_integer_bits(parameters, "DLSS.Feature.Create.Flags"));
    }
    StreamlineCreateExtentScope extent_scope(parameters,
        feature == 1U ? streamline_create_width : 0U,
        feature == 1U ? streamline_create_height : 0U);
    diagnostic_note_create(DiagnosticApi::d3d12);
    if (is_dlss_feature(feature) && parameters != nullptr) {
        captured_d3d12_create_flags.store(
            get_ngx_integer_bits(parameters, "DLSS.Feature.Create.Flags"),
            std::memory_order_release
        );
        captured_d3d12_create_flags_valid.store(true, std::memory_order_release);
    }
    const NgxOutputExtent output_extent{get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight")};
    const auto result = traced_feature_create(original, command_list, feature, parameters, handle, 3);
    if (ngx_succeeded(result) && handle != nullptr) {
        remember_d3d12_game_view(*handle, feature, output_extent);
        if (feature == 1U) fg_remember_feature(*handle,parameters);
    }
    return result;
}

[[nodiscard]] ID3D12Resource* get_d3d12_parameter_resource(
    const NgxParameters* const parameters,
    const char* const name
) noexcept {
    ID3D12Resource* resource{};
    return parameters != nullptr && ngx_succeeded(parameters->Get(name, &resource))
        ? resource
        : nullptr;
}

[[nodiscard]] float get_d3d12_parameter_float(
    const NgxParameters* const parameters,
    const char* const name,
    const float fallback
) noexcept {
    float value{};
    return parameters != nullptr && ngx_succeeded(parameters->Get(name, &value))
        ? value
        : fallback;
}

[[nodiscard]] DlssNrFrame native_nr_frame(ID3D12GraphicsCommandList* command_list,
    const NgxHandle* handle, const NgxParameters* parameters) noexcept {
    auto input_width = get_ui(parameters, "DLSS.Render.Subrect.Dimensions.Width");
    auto input_height = get_ui(parameters, "DLSS.Render.Subrect.Dimensions.Height");
    if (input_width == 0U) input_width = get_ui(parameters, "Width");
    if (input_height == 0U) input_height = get_ui(parameters, "Height");
    const auto output_width = get_ui(parameters, "OutWidth");
    const auto output_height = get_ui(parameters, "OutHeight");
    const auto flags = get_ngx_integer_bits(
        parameters, "DLSS.Feature.Create.Flags"
    );
    const bool low_resolution_motion = (flags & (1U << 1U)) != 0U;
    const auto view_id = static_cast<DlssViewId>(
        reinterpret_cast<std::uintptr_t>(handle)
    );
    DlssNrFrame frame{
        view_id,
        DlssNrRoute::d3d12_native,
        command_list,
        get_d3d12_parameter_resource(parameters, "Output"),
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        get_d3d12_parameter_resource(parameters, "Depth"),
        get_d3d12_parameter_resource(parameters, "MotionVectors"),
        input_width,
        input_height,
        output_width,
        output_height,
        get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.X"),
        get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.Y"),
        input_width,
        input_height,
        get_ui(parameters, "DLSS.Input.MV.Subrect.Base.X"),
        get_ui(parameters, "DLSS.Input.MV.Subrect.Base.Y"),
        low_resolution_motion ? input_width : output_width,
        low_resolution_motion ? input_height : output_height,
        dlss_nr_ngx_motion_uv_scale(get_d3d12_parameter_float(parameters, "MV.Scale.X", 1.0F), input_width),
        dlss_nr_ngx_motion_uv_scale(get_d3d12_parameter_float(parameters, "MV.Scale.Y", 1.0F), input_height),
        (flags & (1U << 3U)) != 0U,
        get_ui(parameters, "Reset") != 0U,
        flags,
        get_ui(parameters, "DLSS.Output.Subrect.Base.X"),
        get_ui(parameters, "DLSS.Output.Subrect.Base.Y"),
        false,
    };
    frame.jitter_uv_x = dlss_nr_ngx_motion_uv_scale(get_d3d12_parameter_float(parameters, "Jitter.Offset.X", 0.0F), input_width);
    frame.jitter_uv_y = dlss_nr_ngx_motion_uv_scale(get_d3d12_parameter_float(parameters, "Jitter.Offset.Y", 0.0F), input_height);
    frame.motion_vectors_jittered = (flags & (1U << 2U)) != 0U;
    frame.view_output_base_x = frame.color_base_x; frame.view_output_base_y = frame.color_base_y;
    return frame;
}

struct NativeNrInputScope {
    std::optional<NgxNrInputSubstitution> substitution;
    ID3D12Resource* original_color{};
    DlssNrFrame frame{};
    CropGeometry crop{};
    bool crop_ready{}, gaze_reset{};
    NativeNrInputScope(ID3D12GraphicsCommandList* list, const NgxHandle* handle,
        const NgxParameters* params, const Settings& settings) noexcept {
        if (!list || !handle || !params || !is_dlss_feature(d3d12_game_feature(handle))) return;
        if (settings.eye_independent_coverage && !settings.nr_enabled)
            skip_dlss_nr_history(static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(handle)));
        if (!settings.nr_enabled || settings.nr_processing_order != NrProcessingOrder::before_upscaling) {
            const auto view_id = static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(handle));
            const bool reset = dlss_nr_input_history_reset(view_id, settings.nr_processing_order, false, 0U, 0U);
            substitution.emplace(params, nullptr, nullptr, reset);
            return;
        }
        frame = native_nr_frame(list, handle, params);
        original_color = get_d3d12_parameter_resource(params, "Color");
        auto* processed = prepare(list, params, settings);
        if (!processed && settings.eye_independent_coverage) skip_dlss_nr_history(frame.view_id);
        const bool reset = dlss_nr_input_history_reset(frame.view_id, settings.nr_processing_order,
            processed != nullptr, frame.input_width, frame.input_height);
        substitution.emplace(params, original_color, processed, reset || gaze_reset);
    }
    ID3D12Resource* prepare(ID3D12GraphicsCommandList* list, const NgxParameters* params,
        const Settings& settings) noexcept {
        if (!nr_eye_tracking_disabled(settings) && (settings.nr_foveated || nr_game_warp(settings)) && !settings.eye_independent_coverage) {
            frame.has_center = calculate_coordinated_center(settings, frame.view_id, frame.color,
                frame.input_width, frame.input_height, frame.output_width, frame.output_height,
                frame.color_base_x, frame.color_base_y, frame.center, gaze_reset);
            if (!frame.has_center) return nullptr;
            frame.reset = frame.reset || gaze_reset;
        }
        {
            auto alignment_settings = settings;
            alignment_settings.enabled = true;
            crop_ready = calculate_coordinated_crop(alignment_settings, frame.view_id, frame.color,
                frame.input_width, frame.input_height, frame.output_width, frame.output_height,
                frame.color_base_x, frame.color_base_y, crop, gaze_reset, nullptr, &frame.center);
            frame.has_center = frame.has_center || crop_ready;
        }
        frame.color = original_color;
        frame.color_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        frame.color_base_x = get_ui(params, "DLSS.Input.Color.Subrect.Base.X");
        frame.color_base_y = get_ui(params, "DLSS.Input.Color.Subrect.Base.Y");
        frame.shared_sr_crop = crop;
        frame.has_shared_sr_crop = crop_ready;
        frame.reset = frame.reset || (!nr_eye_tracking_disabled(settings) && gaze_reset);
        D3D12NrTimingScope timing{list, settings.nr_foveated, true};
        auto* processed = prepare_dlss_nr_input(frame, settings_for_view(settings, frame.view_id));
        timing.finish(processed != nullptr);
        return processed;
    }
};


void evaluate_nr_after_native_d3d12(
    ID3D12GraphicsCommandList* const command_list,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    const Settings& settings,
    const NgxResult result,
    const FoveationCenter* const resolved_center = nullptr,
    bool center_reset = false,
    const CropGeometry* const resolved_crop = nullptr
) noexcept {
    if (settings.nr_processing_order == NrProcessingOrder::before_upscaling) {
        if (ngx_succeeded(result) && parameters && command_list && handle) {
            auto border_frame = native_nr_frame(command_list, handle, parameters);
            if (resolved_center) { border_frame.center = *resolved_center; border_frame.has_center = true; }
            else {
                bool reset{};
                border_frame.has_center = calculate_coordinated_center(settings, border_frame.view_id,
                    border_frame.color, border_frame.input_width, border_frame.input_height,
                    border_frame.output_width, border_frame.output_height, border_frame.color_base_x,
                    border_frame.color_base_y, border_frame.center, reset);
            }
            draw_dlss_nr_border(border_frame, settings_for_view(settings, border_frame.view_id));
        }
        return;
    }
    if (settings.eye_independent_coverage && !ngx_succeeded(result))
        skip_dlss_nr_history(static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(handle)));
    if (!settings.nr_enabled || !ngx_succeeded(result) ||
        command_list == nullptr || handle == nullptr || parameters == nullptr ||
        !is_dlss_feature(d3d12_game_feature(handle))) return;
    auto frame = native_nr_frame(command_list, handle, parameters);
    if (resolved_crop) { frame.shared_sr_crop = *resolved_crop; frame.has_shared_sr_crop = true; }
    const bool fixed_nr = nr_eye_tracking_disabled(settings);
    frame.reset = frame.reset || (!fixed_nr && center_reset);
    if (!fixed_nr && resolved_center != nullptr) {
        frame.center = *resolved_center;
        frame.has_center = true;
    } else if (!fixed_nr && (settings.nr_foveated || nr_game_warp(settings)) && !settings.eye_independent_coverage) {
        bool reset{};
        frame.has_center = calculate_coordinated_center(settings, frame.view_id, frame.color,
            frame.input_width, frame.input_height, frame.output_width, frame.output_height,
            frame.color_base_x, frame.color_base_y, frame.center, reset);
        frame.reset = frame.reset || reset;
        if (!frame.has_center) return;
    }
    const auto view_settings = settings_for_view(settings, frame.view_id);
    D3D12NrTimingScope timing{command_list, view_settings.nr_foveated};
    const bool evaluated = evaluate_dlss_nr(
        frame,
        view_settings
    );
    timing.finish(evaluated);
}

// Eye identity samples of a view's final output, recorded into the game's
// list after everything that writes the output. Depth is sampled inside the
// foveated crop when there is one: each eye's crop is centred on the same view
// direction, so far content lines up and the disparity search range covers
// near content. A whole image on a headset with asymmetric or canted eyes
// puts far content outside that range. Without a crop (Cheeky's SR off), a
// window around the view's forward point does the same.
void record_eye_identity_d3d12(ID3D12GraphicsCommandList* const list, const DlssFrameContract& contract,
    const NgxParameters* const parameters, const CropGeometry* const crop) {
    const bool low_res = (contract.create_flags & 2U) != 0U;
    EyeIdentityGpuEvaluation12 sample{};
    sample.list = list;
    sample.view = contract.view_id;
    sample.depth = get_d3d12_parameter_resource(parameters, "Depth");
    sample.depth_x = contract.depth_base_x;
    sample.depth_y = contract.depth_base_y;
    sample.render_width = contract.render_width;
    sample.render_height = contract.render_height;
    std::uint32_t window_x{}, window_y{}, window_w{}, window_h{};
    if (crop) {
        if (crop->input_width >= 64U && crop->input_height >= 64U &&
            crop->input_base_x + crop->input_width <= contract.render_width &&
            crop->input_base_y + crop->input_height <= contract.render_height) {
            sample.depth_x += crop->input_base_x;
            sample.depth_y += crop->input_base_y;
            sample.render_width = crop->input_width;
            sample.render_height = crop->input_height;
        }
    } else if (eye_identity_forward_window(contract.view_id, eye_identity_ngx_projection(parameters),
                   contract.render_width, contract.render_height, window_x, window_y, window_w, window_h)) {
        sample.depth_x += window_x;
        sample.depth_y += window_y;
        sample.render_width = window_w;
        sample.render_height = window_h;
    }
    sample.depth_inverted = contract.depth_inverted;
    sample.motion = get_d3d12_parameter_resource(parameters, "MotionVectors");
    sample.mv_x = contract.mv_base_x;
    sample.mv_y = contract.mv_base_y;
    sample.mv_width = low_res ? contract.render_width : contract.output_width;
    sample.mv_height = low_res ? contract.render_height : contract.output_height;
    const float to_output_x = low_res && contract.render_width
        ? static_cast<float>(contract.output_width) / static_cast<float>(contract.render_width) : 1.F;
    const float to_output_y = low_res && contract.render_height
        ? static_cast<float>(contract.output_height) / static_cast<float>(contract.render_height) : 1.F;
    sample.mv_scale_x = contract.motion_vector_scale_x * to_output_x;
    sample.mv_scale_y = contract.motion_vector_scale_y * to_output_y;
    sample.output = get_d3d12_parameter_resource(parameters, "Output");
    sample.output_x = contract.output_base_x;
    sample.output_y = contract.output_base_y;
    sample.output_width = contract.output_width;
    sample.output_height = contract.output_height;
    eye_identity_gpu12_evaluation(sample);
    eye_identity_evaluation_sampled = true;
}

[[nodiscard]] bool evaluate_native_d3d12_canonical(
    ID3D12GraphicsCommandList* const command_list,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    const Settings& settings,
    const D3D12BackendCallbacks& callbacks,
    NgxResult& result,
    bool& private_attempted
) noexcept {
    private_attempted = false;
    if (!settings.enabled || command_list == nullptr || handle == nullptr ||
        parameters == nullptr || callbacks.create_feature == nullptr ||
        callbacks.evaluate_feature == nullptr ||
        callbacks.release_feature == nullptr) return false;

    AfwPrivateWorkScope afw_private_work;
    DlssFrameContract contract{};
    if (!read_ngx_frame_contract(parameters, reinterpret_cast<std::uintptr_t>(handle),
            d3d12_game_feature(handle), contract)) return false;

    const bool rr = contract.feature_id == 13U;
    if (rr && !rr_crop_supported(parameters, contract)) {
        static std::atomic<unsigned> unsupported_rr{};
        if (unsupported_rr.fetch_add(1) < 8)
            trace_event("RR crop unavailable: missing/invalid guides, output alpha, high-resolution motion or legacy research input; keeping native RR and optional NR");
        return false;
    }

    const auto effective_settings = settings_for_view(settings, contract.view_id);
    if(effective_settings.quad_view_region==1)skip_d3d12_history(contract.view_id);

    auto* const full_color = get_d3d12_parameter_resource(parameters, "Color");
    auto* const full_depth = get_d3d12_parameter_resource(parameters, "Depth");
    auto* const full_motion =
        get_d3d12_parameter_resource(parameters, "MotionVectors");
    auto* const full_output = get_d3d12_parameter_resource(parameters, "Output");
    if (!full_color || !full_depth || !full_motion || !full_output) return false;
    // Check tracking before peripheral DLSS as well as center allocation. A
    // rejected center must not leave private work recorded on an untracked list.
    if (!ensure_dlss_nr_recording(command_list)) {
        static std::atomic<unsigned> rejected{};
        if (rejected.fetch_add(1) < 8)
            trace_event("D3D12 SR preparation rejected: command-list recording/observer unavailable list=%p", command_list);
        return false;
    }
    const auto full_color_x = contract.color_base_x;
    const auto full_color_y = contract.color_base_y;
    const auto full_depth_x = contract.depth_base_x;
    const auto full_depth_y = contract.depth_base_y;
    const auto full_mv_x = contract.mv_base_x;
    const auto full_mv_y = contract.mv_base_y;

    const bool motion_vectors_output_space = !contract.motion_vectors_low_res;

    PeripheralDlaaResources peripheral{};
    bool peripheral_ready{};
    if ((effective_settings.quad_view_region==1 ||
            (!effective_settings.quad_view_mode&&(rr || effective_settings.peripheral_dlaa_enabled))) &&
        (contract.feature_id == 1U || rr) &&
        full_color != nullptr && full_depth != nullptr &&
        full_motion != nullptr && full_output != nullptr) {
        PeripheralDlaaRequest peripheral_request{};
        peripheral_request.view_id = contract.view_id;
        peripheral_request.feature_id = contract.feature_id;
        peripheral_request.command_list = command_list;
        peripheral_request.color = full_color;
        peripheral_request.depth = full_depth;
        peripheral_request.motion_vectors = full_motion;
        peripheral_request.output_template = full_output;
        peripheral_request.render_width = contract.render_width;
        peripheral_request.render_height = contract.render_height;
        peripheral_request.source_output_width = contract.output_width;
        peripheral_request.source_output_height = contract.output_height;
        peripheral_request.scale = rr && !effective_settings.peripheral_dlaa_enabled ? 1.F : effective_settings.peripheral_dlaa_scale;
        peripheral_request.preset = rr ? effective_settings.rr_peripheral_preset : effective_settings.peripheral_dlaa_preset;
        peripheral_request.color_base_x = full_color_x;
        peripheral_request.color_base_y = full_color_y;
        peripheral_request.depth_base_x = full_depth_x;
        peripheral_request.depth_base_y = full_depth_y;
        peripheral_request.mv_base_x = full_mv_x;
        peripheral_request.mv_base_y = full_mv_y;
        peripheral_request.motion_vectors_output_space =
            motion_vectors_output_space;
        peripheral_request.motion_vector_scale_x =
            contract.motion_vector_scale_x;
        peripheral_request.motion_vector_scale_y =
            contract.motion_vector_scale_y;
        peripheral_request.depth_inverted = contract.depth_inverted;
        peripheral_request.reset = contract.reset;
        peripheral_request.create_flags = contract.create_flags;
        peripheral_request.parameters =
            const_cast<NgxParameters*>(parameters);
        peripheral_request.callbacks = callbacks;
        D3D12PeripheralTimingScope peripheral_timing{command_list};
        NgxResult peripheral_result{};
        peripheral_ready = evaluate_peripheral_dlaa_ngx(
            peripheral_request,
            peripheral,
            peripheral_result,
            peripheral_timing.backend()
        );
        peripheral_timing.finish(peripheral_ready);
    }

    if(effective_settings.quad_view_region==1){
        private_attempted=true;
        const bool composed=peripheral_ready&&compose_d3d12_peripheral_view(command_list,peripheral.output,full_output,
            contract.output_width,contract.output_height,contract.output_base_x,contract.output_base_y,
            contract.view_id,effective_settings);
        if(peripheral_ready)restore_peripheral_dlaa_output(command_list,peripheral);
        if(composed){result=1U;return true;}
        static std::atomic<unsigned> failures{};const auto n=++failures;
        if(n<=8||n%300==0)trace_event("Quad D3D12 peripheral full-view DLSS rejected view=%llu preset=%u scale=%.3f; retaining game DLSS",
            contract.view_id,effective_settings.peripheral_dlaa_preset,effective_settings.peripheral_dlaa_scale);
        return false;
    }

    // No raw noisy ray-traced color may become the RR composite background.
    if (rr && !effective_settings.quad_view_mode && !peripheral_ready) return false;

    // The periphery owns a separate temporal feature. Skipping it invalidates
    // that history even when the center continues to evaluate successfully.
    if (!peripheral_ready) skip_d3d12_history(peripheral_dlaa_view_id(contract.view_id));

    NgxPresetOverrideScope center_preset{
        parameters, rr ? effective_settings.rr_center_preset : effective_settings.center_preset, rr
    };
    auto* const evaluation = prepare_d3d12(
        command_list,
        parameters,
        contract.view_id,
        settings
    );
    if (evaluation == nullptr) {
        if (peripheral_ready) {
            restore_peripheral_dlaa_output(command_list, peripheral);
        }
        return false;
    }
    contract.reset = contract.reset || d3d12_evaluation_gaze_reset(evaluation);
    contract.motion_vectors_low_res = d3d12_evaluation_low_res_motion(evaluation);
    // RR also accumulates temporal history. Its cropped projection/guide bases
    // and the backend's crop-relative vectors must describe the same movement.
    // Resetting on every small movement prevents the denoiser from converging.
    contract.preserve_history_on_crop_move =
        rr || uses_coordinated_center(settings) || settings.eye_independent_coverage;
    private_attempted = true;

    if (peripheral_ready && !d3d12_set_composite_base(
            evaluation,
            peripheral.output,
            0U,
            0U
        )) {
        restore_peripheral_dlaa_output(command_list, peripheral);
        peripheral_ready = false;
        if (rr) {
            finish_d3d12(command_list, parameters, evaluation, 0xBAD00005U);
            return false;
        }
    }

    D3D12DlssInputs inputs{};
    inputs.fix_motion_blur = !rr && effective_settings.fix_motion_blur;
    inputs.color = get_d3d12_parameter_resource(parameters, "Color");
    inputs.depth = get_d3d12_parameter_resource(parameters, "Depth");
    inputs.motion_vectors = get_d3d12_parameter_resource(parameters, "MotionVectors");
    inputs.exposure = get_d3d12_parameter_resource(parameters, "ExposureTexture");
    inputs.output = d3d12_private_output(evaluation);
    inputs.color_base_x = get_ui(parameters, "DLSS.Input.Color.Subrect.Base.X");
    inputs.color_base_y = get_ui(parameters, "DLSS.Input.Color.Subrect.Base.Y");
    inputs.depth_base_x = get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.X");
    inputs.depth_base_y = get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.Y");
    inputs.mv_base_x = get_ui(parameters, "DLSS.Input.MV.Subrect.Base.X");
    inputs.mv_base_y = get_ui(parameters, "DLSS.Input.MV.Subrect.Base.Y");

    const auto crop = d3d12_evaluation_crop(evaluation);
    note_stereo_view_geometry(
        contract.view_id,
        contract.render_width,
        contract.render_height,
        contract.output_width,
        contract.output_height,
        crop
    );
    D3D12PeripheralTimingScope sr_timing{
        command_list, D3D12TimingKind::foveated_dlss
    };
    const auto evaluate_center = [&] { return evaluate_d3d12_backend(
        command_list, contract, inputs,
        const_cast<NgxParameters*>(parameters),
        d3d12_reconstruction_crop(evaluation), callbacks, sr_timing.backend(), &crop
    ); };
    if (rr) {
        d3d12_align_reconstruction_grid(evaluation);
        RrCropScope rr_crop{const_cast<NgxParameters*>(parameters), contract, crop};
        RrInputCopiesScope copies{command_list,const_cast<NgxParameters*>(parameters),crop};
        if (copies.ready()) {
            inputs.color=get_d3d12_parameter_resource(parameters,"Color");
            inputs.depth=get_d3d12_parameter_resource(parameters,"Depth");
            inputs.motion_vectors=get_d3d12_parameter_resource(parameters,"MotionVectors");
            inputs.color_base_x=inputs.color_base_y=inputs.depth_base_x=inputs.depth_base_y=inputs.mv_base_x=inputs.mv_base_y=0;
            result = evaluate_center();
        } else result=0xBAD00005U;
    } else result = evaluate_center();
    sr_timing.finish(ngx_succeeded(result));
    diagnostic_note_private_result(DiagnosticApi::d3d12, result);
    const auto nr_center = d3d12_evaluation_center(evaluation);
    const auto nr_center_reset = d3d12_evaluation_gaze_reset(evaluation);
    finish_d3d12(command_list, parameters, evaluation, result);
    if (peripheral_ready) {
        restore_peripheral_dlaa_output(command_list, peripheral);
    }
    if (!ngx_succeeded(result)) return false;
    evaluate_nr_after_native_d3d12(
        command_list, handle, parameters, settings, result, &nr_center, nr_center_reset, &crop
    );
    // Cheeky's SR observed this evaluation's eye identity already.
    eye_identity_evaluation_sampled = true;
    if (eye_identity_gpu_enabled()) record_eye_identity_d3d12(command_list, contract, parameters, &crop);
    diagnostic_note_activation(DiagnosticApi::d3d12, crop);
    return true;
}

[[nodiscard]] D3D12BackendCallbacks d3d12_backend_callbacks(
    const D3D12NgxRoute route
) noexcept {
    if (inside_rr_runtime) return {
        real_rr_create_d3d12.load(std::memory_order_acquire),
        real_rr_evaluate_d3d12.load(std::memory_order_acquire),
        real_rr_release_d3d12.load(std::memory_order_acquire)};
    if (route == D3D12NgxRoute::core_runtime) {
        return {
            real_core_create_d3d12.load(std::memory_order_acquire),
            real_core_evaluate_d3d12.load(std::memory_order_acquire),
            real_core_release_d3d12.load(std::memory_order_acquire),
        };
    }
    return {
        (current_d3d12_runtime ? current_d3d12_runtime->create : real_create_d3d12).load(std::memory_order_acquire),
        (current_d3d12_runtime ? current_d3d12_runtime->evaluate : real_evaluate_d3d12).load(std::memory_order_acquire),
        (current_d3d12_runtime ? current_d3d12_runtime->release : real_release_d3d12).load(std::memory_order_acquire),
    };
}

[[nodiscard]] bool recognizable_d3d12_dlss_evaluation(
    const D3D12NgxEvaluationCall& call
) noexcept {
    if (call.handle == nullptr || call.parameters == nullptr) return false;
    const auto input_width = get_ui(call.parameters, "Width") != 0U
        ? get_ui(call.parameters, "Width")
        : get_ui(call.parameters, "DLSS.Render.Subrect.Dimensions.Width");
    const auto input_height = get_ui(call.parameters, "Height") != 0U
        ? get_ui(call.parameters, "Height")
        : get_ui(call.parameters, "DLSS.Render.Subrect.Dimensions.Height");
    return input_width != 0U && input_height != 0U &&
        get_ui(call.parameters, "OutWidth") != 0U &&
        get_ui(call.parameters, "OutHeight") != 0U &&
        get_d3d12_parameter_resource(call.parameters, "Color") != nullptr &&
        get_d3d12_parameter_resource(call.parameters, "Depth") != nullptr &&
        get_d3d12_parameter_resource(
            call.parameters, "MotionVectors"
        ) != nullptr &&
        get_d3d12_parameter_resource(call.parameters, "Output") != nullptr;
}

NgxResult process_d3d12_evaluation_impl(
    const D3D12NgxEvaluationCall& call,
    const D3D12NgxEvaluateFn original,
    void*
) {
    log_ngx_exposure<ID3D12Resource>(12, call.handle, call.parameters);
    if (!has_d3d12_game_view(call.handle)) {
        if (!recognizable_d3d12_dlss_evaluation(call)) {
            return original(
                call.command_list,
                call.handle,
                call.parameters,
                call.callback
            );
        }
        // Both public and core runtimes can predate injection. Track adopted
        // game handles so release also cleans up private views and GPU state.
        remember_d3d12_game_view(call.handle, inside_rr_runtime ? 13U : 1U);
    }
    diagnostic_note_reconstruction_feature(DiagnosticApi::d3d12, d3d12_game_feature(call.handle));
    note_evaluation_begin(DiagnosticApi::d3d12, call.parameters, call.handle, d3d12_game_output_extent(call.handle));
    diagnostic_note_d3d12_ngx_route(call.route);
    static std::atomic<std::uint32_t> route_logs{};
    const auto route_log = route_logs.fetch_add(1U, std::memory_order_relaxed);
    if (route_log < 8U) {
        trace_event(
            "D3D12 NGX evaluation route=%s handle=%p command=%p",
            d3d12_ngx_route_name(call.route),
            call.handle,
            call.command_list
        );
    }
    if (inside_streamline_evaluation) {
        NrResetOverride nr_reset{call.parameters};
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::streamline_direct_path_suppressed
        );
        const auto result = original(
            call.command_list,
            call.handle,
            call.parameters,
            call.callback
        );
        diagnostic_note_result(DiagnosticApi::d3d12, result);
        return result;
    }
    auto settings = current_settings();
    if(quad_view_snapshot().active)settings=settings_for_view(settings,reinterpret_cast<std::uintptr_t>(call.handle));
    if (!settings.quad_view_mode && afw_coverage_enabled()) {
        settings.afw_source_eye = afw_current_source_eye();
        auto projection = afw_stereo_projection();
        projection.valid = afw_projection_matches_output(projection, get_ui(call.parameters, "OutWidth"), get_ui(call.parameters, "OutHeight"),
            get_ui(call.parameters, "DLSS.Output.Subrect.Base.X"), get_ui(call.parameters, "DLSS.Output.Subrect.Base.Y"));
        settings = afw_experiment_settings(settings, &projection);
        note_afw_coverage(settings, projection.valid);
    }
    if(settings.quad_view_mode&&!settings.nr_enabled)skip_dlss_nr_history(reinterpret_cast<std::uintptr_t>(call.handle));
    NrPipelineTimingScope pipeline_timing{call.command_list, settings};
    NativeNrInputScope nr_input{call.command_list, call.handle, call.parameters, settings};
    ScopedCoordinatedCrop nr_crop{nr_input.crop_ready ? nr_input.frame.view_id : 0U,
        nr_input.crop, nr_input.gaze_reset, nr_input.frame.has_center ? &nr_input.frame.center : nullptr};
    NgxResult result{};
    bool private_attempted{};
    const auto callbacks = d3d12_backend_callbacks(call.route);
    if (evaluate_native_d3d12_canonical(
            call.command_list,
            call.handle,
            call.parameters,
            settings,
            callbacks,
            result,
            private_attempted)) {
        afw_private_succeeded(call.handle);
        diagnostic_note_state(DiagnosticApi::d3d12, DiagnosticState::active);
        diagnostic_note_result(DiagnosticApi::d3d12, result);
        return result;
    }
    // A native fallback skips this private feature's history. Its next use
    // cannot reproject across the missing evaluation with single-frame vectors.
    skip_d3d12_history(static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(call.handle)));
    skip_d3d12_history(peripheral_dlaa_view_id(static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(call.handle))));
    diagnostic_note_state(
        DiagnosticApi::d3d12,
        !settings.enabled ? DiagnosticState::disabled
        : private_attempted ? DiagnosticState::ngx_evaluation_failed
                            : DiagnosticState::prepare_rejected
    );
    D3D12PeripheralTimingScope sr_timing{
        call.command_list, settings.quad_view_region==1?D3D12TimingKind::native_peripheral_dlss:D3D12TimingKind::native_dlss
    };
    sr_timing.begin();
    AfwNativeResetScope native_reset{call.handle, call.parameters};
    NgxPresetOverrideScope quad_preset{call.parameters,settings.quad_view_mode&&settings.enabled?settings.center_preset:0U,
        d3d12_game_feature(call.handle)==13U};
    result = original(
        call.command_list,
        call.handle,
        call.parameters,
        call.callback
    );
    native_reset.complete(result);
    sr_timing.finish(ngx_succeeded(result));
    evaluate_nr_after_native_d3d12(
        call.command_list, call.handle, call.parameters, settings, result
    );
    diagnostic_note_result(DiagnosticApi::d3d12, result);
    if (!ngx_succeeded(result)) {
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::ngx_evaluation_failed
        );
    }
    return result;
}

DebugExposure native_d3d12_exposure(const NgxParameters* parameters) noexcept {
    return {get_d3d12_parameter_resource(parameters,"ExposureTexture"),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        ngx_float(parameters,"DLSS.Pre.Exposure",1.F),ngx_float(parameters,"DLSS.Exposure.Scale",1.F)};
}
void stamp_d3d12_game_output(ID3D12GraphicsCommandList* list, const NgxHandle* handle,
    const NgxParameters* parameters, NgxResult result) {
    if (calibration_evaluation_depth || inside_streamline_evaluation || !ngx_succeeded(result)) return;
    const D3D12NgxEvaluationCall call{D3D12NgxRoute::public_runtime, list, handle, parameters, nullptr};
    if (!recognizable_d3d12_dlss_evaluation(call) || !has_d3d12_game_view(handle)) return;
    const DebugExposureScope exposure_scope{native_d3d12_exposure(parameters)};
    if(quad_view_stamp12(list,get_d3d12_parameter_resource(parameters,"Output"),reinterpret_cast<uint64_t>(handle),
        get_ui(parameters,"DLSS.Output.Subrect.Base.X"),get_ui(parameters,"DLSS.Output.Subrect.Base.Y"),
        get_ui(parameters,"OutWidth"),get_ui(parameters,"OutHeight")))return;
    if(!eye_calibration_enabled())return;
    eye_calibration_stamp12(list, get_d3d12_parameter_resource(parameters, "Output"), reinterpret_cast<std::uint64_t>(handle),
        get_ui(parameters, "DLSS.Output.Subrect.Base.X"), get_ui(parameters, "DLSS.Output.Subrect.Base.Y"),
        get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight"));
}
NgxResult process_d3d12_evaluation(const D3D12NgxEvaluationCall& call,
    D3D12NgxEvaluateFn original, void* context) {
    // Streamline supplies its own tagged extents. Restrict normalization to
    // recognizable native DLSS calls, including handles adopted after attach.
    const bool native_dlss = !inside_streamline_evaluation && recognizable_d3d12_dlss_evaluation(call);
    const NgxEvaluationExtentScope extent_scope(native_dlss ? call.parameters : nullptr,
        native_dlss ? d3d12_game_output_extent(call.handle) : NgxOutputExtent{});
    const DebugExposureScope exposure_scope{native_d3d12_exposure(call.parameters)};
    const auto result = process_d3d12_evaluation_impl(call, original, context);
    stamp_d3d12_game_output(call.command_list, call.handle, call.parameters, result);
    return result;
}

void skip_d3d12_evaluation(const D3D12NgxEvaluationCall& call) {
    const auto view_id = static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(call.handle));
    skip_d3d12_history(view_id);
    skip_d3d12_history(peripheral_dlaa_view_id(view_id));
    skip_dlss_nr_history(view_id);
}

NgxResult runtime_evaluate_d3d12(
    ID3D12GraphicsCommandList* const command_list,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    const NgxProgressCallback callback
) {
    const auto original = (inside_rr_runtime ? real_rr_evaluate_d3d12 : current_d3d12_runtime ? current_d3d12_runtime->evaluate : real_evaluate_d3d12).load(std::memory_order_acquire);
    detect_afw_runtime();
    return dispatch_d3d12_ngx_evaluation(
        {
            D3D12NgxRoute::public_runtime,
            command_list,
            handle,
            parameters,
            callback,
        },
        original,
        &process_d3d12_evaluation,
        nullptr,
        &skip_d3d12_evaluation
    );
}

NgxResult hook_core_evaluate_d3d12(
    ID3D12GraphicsCommandList* const command_list,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    const NgxProgressCallback callback
) {
    detect_afw_runtime();
    const auto original = real_core_evaluate_d3d12.load(
        std::memory_order_acquire
    );
    return dispatch_d3d12_ngx_evaluation(
        {
            D3D12NgxRoute::core_runtime,
            command_list,
            handle,
            parameters,
            callback,
        },
        original,
        &process_d3d12_evaluation
    );
}

NgxResult evaluate_d3d12_c_impl(
    ID3D12GraphicsCommandList* const command_list,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    const NgxProgressCallbackC callback
) {
    const auto original = (inside_rr_runtime ? real_rr_evaluate_d3d12_c : current_d3d12_runtime ? current_d3d12_runtime->evaluate_c : real_evaluate_d3d12_c).load(std::memory_order_acquire);
    if (original == nullptr) return 0xBAD00007U;
    detect_afw_runtime();
    if (!d3d12_ngx_interception_active() && !afw_claim_lower_evaluation()) {
        skip_d3d12_evaluation({D3D12NgxRoute::public_runtime, command_list, handle, parameters, nullptr});
        return original(command_list, handle, parameters, callback);
    }
    D3D12NgxInterceptionScope scope;
    if (!scope.outermost()) {
        return original(command_list, handle, parameters, callback);
    }
    if (!has_d3d12_game_view(handle)) {
        const D3D12NgxEvaluationCall call{D3D12NgxRoute::public_runtime,
            command_list, handle, parameters, nullptr};
        if (!recognizable_d3d12_dlss_evaluation(call))
            return original(command_list, handle, parameters, callback);
        remember_d3d12_game_view(handle, inside_rr_runtime ? 13U : 1U);
    }
    diagnostic_note_reconstruction_feature(DiagnosticApi::d3d12, d3d12_game_feature(handle));
    note_evaluation_begin(DiagnosticApi::d3d12, parameters, handle, d3d12_game_output_extent(handle));
    diagnostic_note_d3d12_ngx_route(D3D12NgxRoute::public_runtime);
    if (inside_streamline_evaluation) {
        NrResetOverride nr_reset{parameters};
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::streamline_direct_path_suppressed
        );
        const auto result = original(
            command_list,
            handle,
            parameters,
            callback
        );
        diagnostic_note_result(DiagnosticApi::d3d12, result);
        return result;
    }
    auto settings = current_settings();
    if(quad_view_snapshot().active)settings=settings_for_view(settings,reinterpret_cast<std::uintptr_t>(handle));
    if (!settings.quad_view_mode && afw_coverage_enabled()) {
        settings.afw_source_eye = afw_current_source_eye();
        auto projection = afw_stereo_projection();
        projection.valid = afw_projection_matches_output(projection, get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight"),
            get_ui(parameters, "DLSS.Output.Subrect.Base.X"), get_ui(parameters, "DLSS.Output.Subrect.Base.Y"));
        settings = afw_experiment_settings(settings, &projection);
        note_afw_coverage(settings, projection.valid);
    }
    if(settings.quad_view_mode&&!settings.nr_enabled)skip_dlss_nr_history(reinterpret_cast<std::uintptr_t>(handle));
    NrPipelineTimingScope pipeline_timing{command_list, settings};
    NativeNrInputScope nr_input{command_list, handle, parameters, settings};
    ScopedCoordinatedCrop nr_crop{nr_input.crop_ready ? nr_input.frame.view_id : 0U,
        nr_input.crop, nr_input.gaze_reset, nr_input.frame.has_center ? &nr_input.frame.center : nullptr};
    NgxResult result{};
    bool private_attempted{};
    const auto callbacks = d3d12_backend_callbacks(
        D3D12NgxRoute::public_runtime
    );
    if (evaluate_native_d3d12_canonical(
            command_list, handle, parameters, settings,
            callbacks, result, private_attempted)) {
        afw_private_succeeded(handle);
        diagnostic_note_state(DiagnosticApi::d3d12, DiagnosticState::active);
        diagnostic_note_result(DiagnosticApi::d3d12, result);
        return result;
    }
    skip_d3d12_history(static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(handle)));
    skip_d3d12_history(peripheral_dlaa_view_id(static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(handle))));
    diagnostic_note_state(
        DiagnosticApi::d3d12,
        !settings.enabled ? DiagnosticState::disabled
        : private_attempted ? DiagnosticState::ngx_evaluation_failed
                            : DiagnosticState::prepare_rejected
    );
    D3D12PeripheralTimingScope sr_timing{
        command_list, settings.quad_view_region==1?D3D12TimingKind::native_peripheral_dlss:D3D12TimingKind::native_dlss
    };
    sr_timing.begin();
    AfwNativeResetScope native_reset{handle, parameters};
    NgxPresetOverrideScope quad_preset{parameters,settings.quad_view_mode&&settings.enabled?settings.center_preset:0U,
        d3d12_game_feature(handle)==13U};
    result = original(command_list, handle, parameters, callback);
    native_reset.complete(result);
    sr_timing.finish(ngx_succeeded(result));
    evaluate_nr_after_native_d3d12(
        command_list, handle, parameters, settings, result
    );
    diagnostic_note_result(DiagnosticApi::d3d12, result);
    if (!ngx_succeeded(result)) {
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::ngx_evaluation_failed
        );
    }
    return result;
}

NgxResult runtime_evaluate_d3d12_c(ID3D12GraphicsCommandList* list, const NgxHandle* handle,
    const NgxParameters* parameters, NgxProgressCallbackC callback) {
    const DebugExposureScope exposure_scope{native_d3d12_exposure(parameters)};
    const bool outer = !d3d12_ngx_interception_active();
    // The regular EvaluateFeature path publishes FG guides in
    // dispatch_d3d12_ngx_evaluation(). The _C ABI doesn't use that dispatcher:
    // without this publication a title using both entrypoints loses an eye.
    if (outer) fg_sr_begin_evaluation(reinterpret_cast<std::uintptr_t>(handle));
    const EyeIdentitySampleScope eye_identity_sample;
    const auto result = evaluate_d3d12_c_impl(list, handle, parameters, callback);
    if (outer) {
        stamp_d3d12_game_output(list, handle, parameters, result);
        // Only feature 1 is an SR eye; feature 11 is native DLSS-G.
        if (fg_is_registered_sr_feature(handle)) {
            fg_publish_ngx(list, handle, parameters, result);
            if (!eye_identity_sample.sampled()) eye_identity_sample_d3d12_passthrough(list, handle, parameters, result);
        }
    }
    return result;
}

NgxResult runtime_release_d3d12(NgxHandle* const handle) {
    const auto original = (inside_rr_runtime ? real_rr_release_d3d12 : current_d3d12_runtime ? current_d3d12_runtime->release : real_release_d3d12).load(std::memory_order_acquire);
    if (original == nullptr) return 0xBAD00007U;
    D3D12NgxInterceptionScope scope;
    if (!scope.outermost()) return original(handle);
    if (has_d3d12_game_view(handle)) forget_d3d12_game_view(handle);
    return original(handle);
}

NgxResult hook_core_release_d3d12(NgxHandle* const handle) {
    const auto original = real_core_release_d3d12.load(
        std::memory_order_acquire
    );
    if (original == nullptr) return 0xBAD00007U;
    detect_afw_runtime();
    if (protected_ngx_core_enabled()) {
        if (afw_reject_core_reentry()) return 0xBAD00007U;
        return original(handle);
    }
    D3D12NgxInterceptionScope scope;
    if (!scope.outermost()) return original(handle);
    if (has_d3d12_game_view(handle)) forget_d3d12_game_view(handle);
    return original(handle);
}

NgxResult hook_create_d3d12(ID3D12GraphicsCommandList* list, unsigned feature,
    NgxParameters* parameters, NgxHandle** handle) {
    RrRuntimeScope scope{false};
    D3D12RuntimeScope runtime_scope{nullptr};
    return runtime_create_d3d12(list, feature, parameters, handle);
}
NgxResult hook_evaluate_d3d12(ID3D12GraphicsCommandList* list, const NgxHandle* handle,
    const NgxParameters* parameters, NgxProgressCallback callback) {
    RrRuntimeScope scope{false};
    D3D12RuntimeScope runtime_scope{nullptr};
    if (!runtime_scope.previous) diagnostic_note_dlss_source(DiagnosticApi::d3d12, false);
    return runtime_evaluate_d3d12(list, handle, parameters, callback);
}
NgxResult hook_evaluate_d3d12_c(ID3D12GraphicsCommandList* list, const NgxHandle* handle,
    const NgxParameters* parameters, NgxProgressCallbackC callback) {
    RrRuntimeScope scope{false};
    D3D12RuntimeScope runtime_scope{nullptr};
    if (!runtime_scope.previous) diagnostic_note_dlss_source(DiagnosticApi::d3d12, false);
    return runtime_evaluate_d3d12_c(list, handle, parameters, callback);
}
NgxResult hook_release_d3d12(NgxHandle* handle) {
    RrRuntimeScope scope{false};
    D3D12RuntimeScope runtime_scope{nullptr};
    return runtime_release_d3d12(handle);
}

template<std::size_t Slot> struct CachedD3D12Hooks {
    static NgxResult create(ID3D12GraphicsCommandList* list, unsigned feature, NgxParameters* p, NgxHandle** h) {
        RrRuntimeScope rr{false}; D3D12RuntimeScope runtime{&cached_d3d12_runtimes[Slot]};
        return runtime_create_d3d12(list, feature, p, h);
    }
    static NgxResult evaluate(ID3D12GraphicsCommandList* list, const NgxHandle* h, const NgxParameters* p, NgxProgressCallback cb) {
        RrRuntimeScope rr{false}; D3D12RuntimeScope runtime{&cached_d3d12_runtimes[Slot]};
        diagnostic_note_dlss_source(DiagnosticApi::d3d12, true);
        return runtime_evaluate_d3d12(list, h, p, cb);
    }
    static NgxResult evaluate_c(ID3D12GraphicsCommandList* list, const NgxHandle* h, const NgxParameters* p, NgxProgressCallbackC cb) {
        RrRuntimeScope rr{false}; D3D12RuntimeScope runtime{&cached_d3d12_runtimes[Slot]};
        diagnostic_note_dlss_source(DiagnosticApi::d3d12, true);
        return runtime_evaluate_d3d12_c(list, h, p, cb);
    }
    static NgxResult release(NgxHandle* h) {
        RrRuntimeScope rr{false}; D3D12RuntimeScope runtime{&cached_d3d12_runtimes[Slot]};
        return runtime_release_d3d12(h);
    }
};

NgxResult hook_rr_create_d3d12(ID3D12GraphicsCommandList* list, unsigned feature,
    NgxParameters* parameters, NgxHandle** handle) {
    RrRuntimeScope scope;
    return runtime_create_d3d12(list, feature, parameters, handle);
}
NgxResult hook_rr_evaluate_d3d12(ID3D12GraphicsCommandList* list, const NgxHandle* handle,
    const NgxParameters* parameters, NgxProgressCallback callback) {
    RrRuntimeScope scope;
    return runtime_evaluate_d3d12(list, handle, parameters, callback);
}
NgxResult hook_rr_evaluate_d3d12_c(ID3D12GraphicsCommandList* list, const NgxHandle* handle,
    const NgxParameters* parameters, NgxProgressCallbackC callback) {
    RrRuntimeScope scope;
    return runtime_evaluate_d3d12_c(list, handle, parameters, callback);
}
NgxResult hook_rr_release_d3d12(NgxHandle* handle) {
    RrRuntimeScope scope;
    return runtime_release_d3d12(handle);
}

template <typename Function>
[[nodiscard]] bool install_streamline_minhook(
    const char* const name,
    void* const target,
    void* const detour,
    std::atomic<Function>& storage
) noexcept {
    if (target == nullptr || detour == nullptr) return false;
    void* trampoline{};
    const auto create_result = MH_CreateHook(target, detour, &trampoline);
    if (create_result != MH_OK) {
        trace_event(
            "Streamline MinHook create failed name=%s target=%p result=%d",
            name, target, static_cast<int>(create_result)
        );
        return false;
    }
    // Publish the trampoline before enabling the detour. The detour is not
    // reachable until MH_EnableHook succeeds, so this avoids a tiny window where
    // a newly enabled hook could observe a null original. If enable fails, clear
    // storage before removing the hook/trampoline.
    storage.store(reinterpret_cast<Function>(trampoline), std::memory_order_release);
    const auto enable_result = MH_EnableHook(target);
    if (enable_result != MH_OK && enable_result != MH_ERROR_ENABLED) {
        storage.store(nullptr, std::memory_order_release);
        const auto remove_result = MH_RemoveHook(target);
        trace_event(
            "Streamline MinHook enable failed name=%s target=%p result=%d remove=%d",
            name, target, static_cast<int>(enable_result),
            static_cast<int>(remove_result)
        );
        return false;
    }
    trace_event(
        "Streamline MinHook installed name=%s target=%p trampoline=%p detour=%p",
        name, target, trampoline, detour
    );
    return true;
}

bool capture_streamline_options_target(void* target) noexcept {
    if (!target || target == reinterpret_cast<void*>(&hook_sl_dlss_set_options)) return false;
    AcquireSRWLockExclusive(&streamline_options_hook_lock);
    const auto installed = streamline_options_target.load(std::memory_order_acquire);
    bool result = installed == target;
    if (!installed) {
        result = install_streamline_minhook("slDLSSSetOptions", target,
            reinterpret_cast<void*>(&hook_sl_dlss_set_options), real_sl_dlss_set_options);
        if (result) streamline_options_target.store(target, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&streamline_options_hook_lock);
    return result;
}

void bootstrap_streamline_options_hook() noexcept {
    if (streamline_options_target.load(std::memory_order_acquire)) return;
    static ULONGLONG next_attempt{}; // Serialized by streamline_evaluation_lock.
    const auto now = GetTickCount64();
    if (now < next_attempt) return;
    next_attempt = now + 1000;
    const auto get = real_sl_get_feature_function.load(std::memory_order_acquire);
    if (!get) return;
    void* target{};
    // Called on a game SL evaluation, after its initialization. Resolve only;
    // never invent historical options or initialize Streamline a second time.
    if (get(0U, "slDLSSSetOptions", &target) == 0U && target)
        static_cast<void>(capture_streamline_options_target(target));
}

// The Streamline exports this add-on intercepts: the import name, its detour
// and its bit in streamline_inline_hooked.
struct StreamlineImport {
    const char* name;
    const void* detour;
    unsigned bit;
};
constexpr unsigned kStreamlineEvaluate = 1U, kStreamlineSetTag = 2U,
    kStreamlineSetTagForFrame = 4U, kStreamlineSetConstants = 8U,
    kStreamlineGetFeature = 16U;
const StreamlineImport kStreamlineImports[] = {
    {"slEvaluateFeature", reinterpret_cast<const void*>(&hook_sl_evaluate_feature), kStreamlineEvaluate},
    {"slSetTag", reinterpret_cast<const void*>(&hook_sl_set_tag), kStreamlineSetTag},
    {"slSetTagForFrame", reinterpret_cast<const void*>(&hook_sl_set_tag_for_frame), kStreamlineSetTagForFrame},
    {"slSetConstants", reinterpret_cast<const void*>(&hook_sl_set_constants), kStreamlineSetConstants},
    {"slGetFeatureFunction", reinterpret_cast<const void*>(&hook_sl_get_feature_function), kStreamlineGetFeature},
};

// Whether the inline hook on this export is in place, so its import slot can
// be left to the export.
[[nodiscard]] bool streamline_inline_carries(const char* const function_name) noexcept {
    const auto hooked = streamline_inline_hooked.load(std::memory_order_acquire);
    for (const auto& import : kStreamlineImports)
        if (std::strcmp(function_name, import.name) == 0) return (hooked & import.bit) != 0U;
    return false;
}

// Import slots patched while the inline hooks were unavailable send the host's
// calls straight to the detours, past the exports. Once an inline hook is in
// place it carries those calls, so that export's slots go back to the export.
void restore_streamline_import_slots() noexcept {
    const auto hooked = streamline_inline_hooked.load(std::memory_order_acquire);
    unsigned restored{};
    AcquireSRWLockExclusive(&patch_lock);
    for (std::size_t index{}; index < patched_slot_count;) {
        auto& patch = patched_slots[index];
        bool ours{};
        MEMORY_BASIC_INFORMATION memory{};
        if (patch.slot != nullptr &&
            VirtualQuery(patch.slot, &memory, sizeof(memory)) != 0U &&
            memory.State == MEM_COMMIT) {
            for (const auto& import : kStreamlineImports)
                ours |= *patch.slot == import.detour && (hooked & import.bit) != 0U;
        }
        DWORD old_protection{};
        if (!ours ||
            !VirtualProtect(
                patch.slot,
                sizeof(*patch.slot),
                PAGE_READWRITE,
                &old_protection
            )) {
            ++index;
            continue;
        }
        InterlockedExchangePointer(
            reinterpret_cast<PVOID volatile*>(patch.slot),
            patch.original
        );
        DWORD ignored{};
        VirtualProtect(
            patch.slot,
            sizeof(*patch.slot),
            old_protection,
            &ignored
        );
        ++restored;
        patch = patched_slots[--patched_slot_count];
        patched_slots[patched_slot_count] = {};
    }
    ReleaseSRWLockExclusive(&patch_lock);
    if (restored != 0U) {
        trace_event(
            "Streamline import slots restored to the exports count=%u",
            restored
        );
    }
}

[[nodiscard]] bool install_streamline_inline_hooks() noexcept {
    if (streamline_inline_mode.load(std::memory_order_acquire)) return true;
    if (streamline_inline_install_failed.load(std::memory_order_acquire)) {
        return false;
    }

    const auto module = GetModuleHandleW(L"sl.interposer.dll");
    if (module == nullptr) return false;
    const auto resolve = [module](const char* const name) noexcept {
        return reinterpret_cast<void*>(GetProcAddress(module, name));
    };

    auto* const evaluate_target = resolve("slEvaluateFeature");
    auto* const set_tag_target = resolve("slSetTag");
    auto* const set_constants_target = resolve("slSetConstants");
    auto* const get_feature_target = resolve("slGetFeatureFunction");
    auto* const set_for_frame_target = resolve("slSetTagForFrame");
    trace_event(
        "SL persistent-hook resolve module=%p evaluate=%p setTag=%p setTagForFrame=%p setConstants=%p getFeature=%p",
        module, evaluate_target, set_tag_target, set_for_frame_target,
        set_constants_target, get_feature_target
    );
    if (evaluate_target == nullptr || set_tag_target == nullptr ||
        set_constants_target == nullptr || get_feature_target == nullptr) {
        return false;
    }

    if (!streamline_hook_lock_ready.exchange(true, std::memory_order_acq_rel)) {
        InitializeCriticalSection(&streamline_hook_lock);
        InitializeCriticalSection(&streamline_evaluation_lock);
    }

    const bool evaluate = install_streamline_minhook(
        "slEvaluateFeature", evaluate_target,
        reinterpret_cast<void*>(&hook_sl_evaluate_feature),
        real_sl_evaluate_feature
    );
    const bool set_tag = install_streamline_minhook(
        "slSetTag", set_tag_target,
        reinterpret_cast<void*>(&hook_sl_set_tag),
        real_sl_set_tag
    );
    const bool set_tag_for_frame = set_for_frame_target != nullptr &&
        install_streamline_minhook(
            "slSetTagForFrame", set_for_frame_target,
            reinterpret_cast<void*>(&hook_sl_set_tag_for_frame),
            real_sl_set_tag_for_frame
        );
    const bool set_constants = install_streamline_minhook(
        "slSetConstants", set_constants_target,
        reinterpret_cast<void*>(&hook_sl_set_constants),
        real_sl_set_constants
    );
    const bool get_feature = install_streamline_minhook(
        "slGetFeatureFunction", get_feature_target,
        reinterpret_cast<void*>(&hook_sl_get_feature_function),
        real_sl_get_feature_function
    );

    const bool essential = evaluate && set_tag && set_constants && get_feature;
    if (!essential) {
        streamline_inline_install_failed.store(true, std::memory_order_release);
    }
    trace_event(
        "Streamline persistent hooks evaluate=%s setTag=%s setTagForFrame=%s setConstants=%s getFeatureFunction=%s",
        evaluate ? "yes" : "no",
        set_tag ? "yes" : "no",
        set_tag_for_frame ? "yes" : "no",
        set_constants ? "yes" : "no",
        get_feature ? "yes" : "no"
    );
    streamline_inline_hooked.store(!essential ? 0U :
        (evaluate ? kStreamlineEvaluate : 0U) | (set_tag ? kStreamlineSetTag : 0U) |
        (set_tag_for_frame ? kStreamlineSetTagForFrame : 0U) |
        (set_constants ? kStreamlineSetConstants : 0U) | (get_feature ? kStreamlineGetFeature : 0U),
        std::memory_order_release);
    streamline_inline_mode.store(essential, std::memory_order_release);
    if (essential) restore_streamline_import_slots();
    diagnostic_note_streamline_detected();
    if (essential) diagnostic_note_direct_detour(DiagnosticApi::d3d12);
    return essential;
}

void uninstall_streamline_inline_hooks() noexcept {
    if (const auto target = streamline_options_target.exchange(nullptr)) {
        static_cast<void>(MH_DisableHook(target));
        static_cast<void>(MH_RemoveHook(target));
    }
    const auto module = GetModuleHandleW(L"sl.interposer.dll");
    if (module != nullptr) {
        constexpr const char* names[] = {
            "slGetFeatureFunction",
            "slSetConstants",
            "slSetTagForFrame",
            "slSetTag",
            "slEvaluateFeature",
        };
        for (const auto* const name : names) {
            auto* const target = reinterpret_cast<void*>(GetProcAddress(module, name));
            if (target == nullptr) continue;
            static_cast<void>(MH_DisableHook(target));
            static_cast<void>(MH_RemoveHook(target));
        }
    }
    if (streamline_hook_lock_ready.load(std::memory_order_acquire)) {
        DeleteCriticalSection(&streamline_hook_lock);
        DeleteCriticalSection(&streamline_evaluation_lock);
    }
    streamline_hook_lock_ready.store(false, std::memory_order_release);
    streamline_inline_mode.store(false, std::memory_order_release);
    streamline_inline_hooked.store(0U, std::memory_order_release);
    streamline_inline_install_failed.store(false, std::memory_order_release);
    real_sl_evaluate_feature.store(nullptr, std::memory_order_release);
    real_sl_set_tag.store(nullptr, std::memory_order_release);
    real_sl_set_tag_for_frame.store(nullptr, std::memory_order_release);
    real_sl_set_constants.store(nullptr, std::memory_order_release);
    real_sl_get_feature_function.store(nullptr, std::memory_order_release);
    real_sl_dlss_set_options.store(nullptr, std::memory_order_release);
}

[[nodiscard]] bool runtime_ready_for_direct_hooks(
    const HMODULE module,
    RuntimeStability& stability,
    const wchar_t* const label,
    const bool require_stability
) noexcept {
    AcquireSRWLockExclusive(&runtime_stability_lock);

    if (module == nullptr) {
        if (stability.module != nullptr && !stability.admitted) {
            trace_event(
                "NGX runtime vanished before stabilization runtime=%ls module=%p scans=%u",
                label,
                stability.module,
                stability.consecutive_scans
            );
        }
        stability = {};
        ReleaseSRWLockExclusive(&runtime_stability_lock);
        return false;
    }

    if (!require_stability) {
        stability.module = module;
        stability.consecutive_scans = runtime_stability_required_scans;
        stability.admitted = true;
        ReleaseSRWLockExclusive(&runtime_stability_lock);
        trace_event(
            "NGX runtime admitted immediately runtime=%ls module=%p phase=startup",
            label,
            module
        );
        return true;
    }

    if (stability.module != module) {
        if (stability.module != nullptr) {
            trace_event(
                "NGX runtime instance changed runtime=%ls old=%p new=%p old_scans=%u old_admitted=%s",
                label,
                stability.module,
                module,
                stability.consecutive_scans,
                stability.admitted ? "yes" : "no"
            );
        }
        stability.module = module;
        stability.consecutive_scans = 1U;
        stability.admitted = false;
        ReleaseSRWLockExclusive(&runtime_stability_lock);
        trace_event(
            "NGX runtime first sighting runtime=%ls module=%p scans=1/%u; deferring direct hooks",
            label,
            module,
            runtime_stability_required_scans
        );
        return false;
    }

    if (stability.admitted) {
        ReleaseSRWLockExclusive(&runtime_stability_lock);
        return true;
    }

    if (stability.consecutive_scans < runtime_stability_required_scans) {
        ++stability.consecutive_scans;
    }
    const auto scans = stability.consecutive_scans;
    if (scans >= runtime_stability_required_scans) {
        stability.admitted = true;
        ReleaseSRWLockExclusive(&runtime_stability_lock);
        trace_event(
            "NGX runtime stabilized runtime=%ls module=%p scans=%u/%u; direct hooks allowed",
            label,
            module,
            scans,
            runtime_stability_required_scans
        );
        return true;
    }

    ReleaseSRWLockExclusive(&runtime_stability_lock);
    return false;
}

const char* hook_debug_minhook_status_name(const MH_STATUS status) noexcept {
    switch (static_cast<int>(status)) {
        case 0: return "MH_OK";
        case 1: return "MH_ERROR_ALREADY_INITIALIZED";
        case 2: return "MH_ERROR_NOT_INITIALIZED";
        case 3: return "MH_ERROR_ALREADY_CREATED";
        case 4: return "MH_ERROR_NOT_CREATED";
        case 5: return "MH_ERROR_ENABLED";
        case 6: return "MH_ERROR_DISABLED";
        case 7: return "MH_ERROR_NOT_EXECUTABLE";
        case 8: return "MH_ERROR_UNSUPPORTED_FUNCTION";
        case 9: return "MH_ERROR_MEMORY_ALLOC";
        case 10: return "MH_ERROR_MEMORY_PROTECT";
        case 11: return "MH_ERROR_MODULE_NOT_FOUND";
        case 12: return "MH_ERROR_FUNCTION_NOT_FOUND";
        default: return "MH_UNKNOWN";
    }
}

template <typename T>
[[nodiscard]] bool install_direct_hook(
    const HMODULE module,
    const char* const export_name,
    void* const detour,
    std::atomic<T>& original_storage,
    const DiagnosticApi api,
    const bool report_ngx_detour = true
) noexcept {
    if (module == nullptr || export_name == nullptr || detour == nullptr) {
        return false;
    }
    const auto get_proc = real_get_proc_address.load(std::memory_order_acquire);
    if (get_proc == nullptr) return false;
    void* const target = reinterpret_cast<void*>(get_proc(module, export_name));
    if (target == nullptr || target == detour) return false;

    AcquireSRWLockExclusive(&direct_hook_lock);
    for (std::size_t index{}; index < direct_hook_count; ++index) {
        if (direct_hook_targets[index] == target) {
            ReleaseSRWLockExclusive(&direct_hook_lock);
            return false;
        }
    }
    wchar_t module_path[MAX_PATH]{};
    static_cast<void>(GetModuleFileNameW(
        module, module_path, static_cast<DWORD>(std::size(module_path))
    ));
    trace_event(
        "HOOKDBG MinHook attempt export=%s module=%p path=%ls target=%p detour=%p",
        export_name, module,
        module_path[0] != L'\0' ? module_path : L"<unknown>",
        target, detour
    );
    if (direct_hook_count >= direct_hook_targets.size()) {
        ReleaseSRWLockExclusive(&direct_hook_lock);
        return false;
    }

    void* trampoline{};
    const auto create_result = MH_CreateHook(target, detour, &trampoline);
    trace_event(
        "HOOKDBG MinHook create export=%s target=%p result=%d(%s) trampoline=%p",
        export_name, target, static_cast<int>(create_result),
        hook_debug_minhook_status_name(create_result), trampoline
    );
    if (create_result != MH_OK) {
        trace_event(
            "Direct detour create failed export=%s module=%p target=%p result=%d",
            export_name,
            module,
            target,
            static_cast<int>(create_result)
        );
        ReleaseSRWLockExclusive(&direct_hook_lock);
        return false;
    }

    // Publish the trampoline before enabling the detour. The hook becomes
    // reachable on another thread as soon as MH_EnableHook succeeds.
    const auto previous_original = original_storage.exchange(
        reinterpret_cast<T>(trampoline),
        std::memory_order_acq_rel
    );
    const auto enable_result = MH_EnableHook(target);
    trace_event(
        "HOOKDBG MinHook enable export=%s target=%p result=%d(%s)",
        export_name, target, static_cast<int>(enable_result),
        hook_debug_minhook_status_name(enable_result)
    );
    if (enable_result != MH_OK && enable_result != MH_ERROR_ENABLED) {
        original_storage.store(previous_original, std::memory_order_release);
        const auto remove_result = MH_RemoveHook(target);
        trace_event(
            "Direct detour enable failed export=%s module=%p target=%p result=%d(%s) remove=%d(%s) trampoline=%p NOT_PUBLISHED",
            export_name,
            module,
            target,
            static_cast<int>(enable_result),
            hook_debug_minhook_status_name(enable_result),
            static_cast<int>(remove_result),
            hook_debug_minhook_status_name(remove_result),
            trampoline
        );
        ReleaseSRWLockExclusive(&direct_hook_lock);
        return false;
    }

    direct_hook_originals[direct_hook_count] = trampoline;
    direct_hook_targets[direct_hook_count++] = target;
    ReleaseSRWLockExclusive(&direct_hook_lock);
    if (report_ngx_detour) diagnostic_note_direct_detour(api);
    trace_event("Direct detour installed export=%s target=%p detour=%p", export_name, target, detour);
    return true;
}

// OTA SR runtimes export the same DX11 ABI under generated .bin/.dll names.
// Discover every loaded SR cache module, including ones arriving after the
// game's named DLL, and retain independent callbacks for each lifetime.
[[nodiscard]] bool install_cached_d3d11_hooks(bool require_stability) noexcept {
    struct Entry { HMODULE module{}; RuntimeStability stability{}; };
    static std::array<Entry, d3d11_runtime_capacity> entries{};
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    struct Detours {
        InitD3D11Fn init; CreateD3D11Fn create; EvaluateD3D11Fn evaluate;
        EvaluateD3D11CFn evaluate_c; ReleaseD3D11Fn release;
    };
    static const auto detours = []<std::size_t... I>(std::index_sequence<I...>) {
        return std::array<Detours, sizeof...(I)>{{{D3D11RuntimeHooks<I>::init,
            D3D11RuntimeHooks<I>::create, D3D11RuntimeHooks<I>::evaluate,
            D3D11RuntimeHooks<I>::evaluate_c, D3D11RuntimeHooks<I>::release}...}};
    }(std::make_index_sequence<d3d11_runtime_capacity>{});
    std::array<HMODULE, 2048> modules{};
    DWORD required{};
    if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(), sizeof(modules), &required) ||
        required > sizeof(modules)) return false;
    bool installed{};
    for (std::size_t i = 0; i < required / sizeof(HMODULE); ++i) {
        std::array<wchar_t, 2048> path{};
        const auto length = GetModuleFileNameW(modules[i], path.data(), static_cast<DWORD>(path.size()));
        if (!length || length >= path.size() || !is_dlss_sr_runtime_path({path.data(), length})) continue;
        const std::wstring_view full_path(path.data(), length);
        const auto name = full_path.substr(full_path.find_last_of(L"/\\") + 1);
        if (ngx_identity_equal(name, L"nvngx_dlss.dll")) continue; // Slot zero owns the named route.
        if (!GetProcAddress(modules[i], "NVSDK_NGX_GetSnippetVersion") ||
            !GetProcAddress(modules[i], "NVSDK_NGX_D3D11_CreateFeature") ||
            !GetProcAddress(modules[i], "NVSDK_NGX_D3D11_EvaluateFeature") ||
            !GetProcAddress(modules[i], "NVSDK_NGX_D3D11_ReleaseFeature")) continue;
        std::size_t slot = 1;
        while (slot < entries.size() && entries[slot].module != modules[i]) ++slot;
        if (slot == entries.size()) {
            slot = 1;
            while (slot < entries.size() && entries[slot].module) ++slot;
            if (slot == entries.size()) {
                static bool reported{};
                if (!reported) trace_event("DX11 OTA runtime capacity reached; additional modules pass through");
                reported = true;
                continue;
            }
            HMODULE retained{};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<LPCWSTR>(modules[i]), &retained)) continue;
            entries[slot].module = retained;
            d3d11_runtimes[slot].module.store(retained, std::memory_order_release);
            diagnostic_note_cached_dlss_loaded();
            trace_event("DX11 OTA runtime discovered slot=%zu module=%p path=%ls (retained until game exit)",
                slot, retained, path.data());
        }
        if (!runtime_ready_for_direct_hooks(entries[slot].module, entries[slot].stability,
                path.data(), require_stability)) continue;
        auto& callbacks = d3d11_runtimes[slot];
        const auto& hooks = detours[slot];
        const auto install = [&](const char* export_name, const char* dx12_name, auto hook, auto& original) {
            // Preserve the existing lower-DX12 alias exclusion for old snippets.
            const auto target = GetProcAddress(entries[slot].module, export_name);
            if (protected_ngx_core_enabled() && target &&
                target == GetProcAddress(entries[slot].module, dx12_name)) return false;
            return install_direct_hook(entries[slot].module, export_name,
                reinterpret_cast<void*>(hook), original, DiagnosticApi::d3d11);
        };
        installed |= install("NVSDK_NGX_D3D11_Init", "NVSDK_NGX_D3D12_Init", hooks.init, callbacks.init);
        installed |= install("NVSDK_NGX_D3D11_CreateFeature", "NVSDK_NGX_D3D12_CreateFeature", hooks.create, callbacks.create);
        installed |= install("NVSDK_NGX_D3D11_EvaluateFeature", "NVSDK_NGX_D3D12_EvaluateFeature", hooks.evaluate, callbacks.evaluate);
        installed |= install("NVSDK_NGX_D3D11_EvaluateFeature_C", "NVSDK_NGX_D3D12_EvaluateFeature_C", hooks.evaluate_c, callbacks.evaluate_c);
        installed |= install("NVSDK_NGX_D3D11_ReleaseFeature", "NVSDK_NGX_D3D12_ReleaseFeature", hooks.release, callbacks.release);
    }
    return installed;
}

// Discover late-loaded snippets even when the game cached its export pointers
// before our GetProcAddress hook. Named SR remains on the existing slot.
[[nodiscard]] bool install_cached_graphics_hooks(bool require_stability) noexcept {
    struct Entry { HMODULE module{}; RuntimeStability stability{}; };
    static std::array<Entry, 8> entries{};
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    struct Detours { CreateD3D12Fn create; EvaluateD3D12Fn evaluate; EvaluateD3D12CFn evaluate_c; ReleaseD3D12Fn release; };
    static const auto detours = []<std::size_t... I>(std::index_sequence<I...>) {
        return std::array<Detours, sizeof...(I)>{{{CachedD3D12Hooks<I>::create, CachedD3D12Hooks<I>::evaluate,
            CachedD3D12Hooks<I>::evaluate_c, CachedD3D12Hooks<I>::release}...}};
    }(std::make_index_sequence<8>{});
    std::array<HMODULE, 2048> modules{}; DWORD required{};
    if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(), sizeof(modules), &required) || required > sizeof(modules)) return false;
    bool installed{}; unsigned candidates{};
    for (std::size_t i = 0; i < required / sizeof(HMODULE); ++i) {
        std::array<wchar_t, 2048> path{};
        const auto length = GetModuleFileNameW(modules[i], path.data(), static_cast<DWORD>(path.size()));
        if (!length || length >= path.size() || !is_dlss_sr_runtime_path({path.data(), length}) ||
            !GetProcAddress(modules[i], "NVSDK_NGX_GetSnippetVersion")) continue;
        const bool dx12 = GetProcAddress(modules[i], "NVSDK_NGX_D3D12_CreateFeature") &&
            GetProcAddress(modules[i], "NVSDK_NGX_D3D12_EvaluateFeature") && GetProcAddress(modules[i], "NVSDK_NGX_D3D12_ReleaseFeature");
        if (dx12) ++candidates;
        const std::wstring_view full(path.data(), length);
        if (ngx_identity_equal(full.substr(full.find_last_of(L"/\\") + 1), L"nvngx_dlss.dll")) continue;
        if (!dx12 && !GetProcAddress(modules[i], "NVSDK_NGX_VULKAN_EvaluateFeature")) continue;
        std::size_t slot{};
        while (slot < entries.size() && entries[slot].module != modules[i]) ++slot;
        if (slot == entries.size()) {
            slot = 0; while (slot < entries.size() && entries[slot].module) ++slot;
            if (slot == entries.size()) continue;
            HMODULE retained{};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<LPCWSTR>(modules[i]), &retained)) continue;
            entries[slot].module = retained;
            diagnostic_note_cached_dlss_loaded();
            trace_event("Graphics OTA runtime discovered slot=%zu module=%p path=%ls", slot, retained, path.data());
        }
        if (!runtime_ready_for_direct_hooks(entries[slot].module, entries[slot].stability, path.data(), require_stability)) continue;
        vulkan_install_ngx_hooks(entries[slot].module);
        if (!dx12) continue;
        auto& c = cached_d3d12_runtimes[slot]; const auto& h = detours[slot];
        installed |= install_direct_hook(entries[slot].module, "NVSDK_NGX_D3D12_CreateFeature", reinterpret_cast<void*>(h.create), c.create, DiagnosticApi::d3d12);
        installed |= install_direct_hook(entries[slot].module, "NVSDK_NGX_D3D12_EvaluateFeature", reinterpret_cast<void*>(h.evaluate), c.evaluate, DiagnosticApi::d3d12);
        installed |= install_direct_hook(entries[slot].module, "NVSDK_NGX_D3D12_EvaluateFeature_C", reinterpret_cast<void*>(h.evaluate_c), c.evaluate_c, DiagnosticApi::d3d12);
        installed |= install_direct_hook(entries[slot].module, "NVSDK_NGX_D3D12_ReleaseFeature", reinterpret_cast<void*>(h.release), c.release, DiagnosticApi::d3d12);
    }
    afw_note_runtime_discovery(candidates, candidates != 0);
    return installed;
}

[[nodiscard]] HMODULE find_rr_runtime(const bool require_stability) noexcept {
    // One callback set owns one snippet for this process. Retain the selected
    // image so a later unload/reload cannot leave its detours or private feature
    // callbacks pointing into freed memory. Never switch them to another DLL.
    static HMODULE selected{};
    if (selected) return selected;
    std::array<HMODULE, 2048> modules{};
    DWORD required{};
    if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(), sizeof(modules), &required) || required > sizeof(modules)) {
        return nullptr;
    }
    HMODULE candidate{};
    unsigned count{};
    std::array<wchar_t, 2048> candidate_path{};
    for (std::size_t i = 0; i < required / sizeof(HMODULE); ++i) {
        std::array<wchar_t, 2048> path{};
        const auto length = GetModuleFileNameW(modules[i], path.data(), static_cast<DWORD>(path.size()));
        if (!length || length >= path.size() || !is_dlss_rr_runtime_path({path.data(), length})) continue;
        if (!GetProcAddress(modules[i], "NVSDK_NGX_GetSnippetVersion") ||
            !GetProcAddress(modules[i], "NVSDK_NGX_D3D12_CreateFeature") ||
            !GetProcAddress(modules[i], "NVSDK_NGX_D3D12_EvaluateFeature") ||
            !GetProcAddress(modules[i], "NVSDK_NGX_D3D12_ReleaseFeature")) continue;
        candidate = modules[i]; candidate_path = path; ++count;
    }
    static unsigned previous_count = ~0U;
    if (count != previous_count) {
        trace_event("RR lower-runtime discovery candidates=%u; %s", count,
            count == 1 ? "one RR snippet found" : count ? "ambiguous RR snippets; passing through" : "waiting for an RR snippet");
        previous_count = count;
    }
    // NGX briefly loads the shipped DLSSD DLL while selecting an OTA model.
    // Pinning that probe would keep it resident and strand this callback set on
    // an unused image. Stabilize the sole candidate before retaining it.
    static HMODULE observed{};
    static ULONGLONG observed_since{};
    const auto current = count == 1 ? candidate : nullptr;
    const auto now = GetTickCount64();
    if (observed != current) { observed = current; observed_since = now; }
    if (require_stability && (!current || now - observed_since < 1500U)) return nullptr;
    if (count == 1 && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(candidate), &selected)) {
        trace_event("RR lower-runtime selected module=%p path=%ls (retained until game exit)", selected, candidate_path.data());
    }
    return selected;
}

[[nodiscard]] bool install_direct_export_hooks(
    const bool require_runtime_stability = false
) noexcept {
    if (!minhook_initialized.load(std::memory_order_acquire)) return false;
    bool installed{};

    detect_afw_runtime();
    if (afw_compatibility_enabled() && !afw_compatibility_status().warp_observer_ready) {
        static RuntimeStability warp_stability{};
        static HMODULE attempted_module{};
        const auto observed = GetModuleHandleW(L"PDAFWPlugin.dll");
        HMODULE module{};
        // Keep the observer's module alive with its trampoline. A failed
        // observer is optional and never prevents ordinary SR routing.
        if (observed != attempted_module && runtime_ready_for_direct_hooks(observed,
                warp_stability, L"PDAFWPlugin.dll", require_runtime_stability) &&
                GetModuleHandleExW(0, L"PDAFWPlugin.dll", &module)) {
            attempted_module = module;
            const auto known_abi = known_afw_warp_runtime(module);
            afw_known_warp_abi.store(known_abi, std::memory_order_release);
            afw_note_warp_abi(known_abi);
            trace_event("AFW warp metadata ABI verified=%s; unknown builds use opaque call observation", known_abi ? "yes" : "no");
            if (install_direct_hook(module, "EvaluateFrameWarp",
                    reinterpret_cast<void*>(&hook_afw_evaluate_warp), real_afw_evaluate_warp,
                    DiagnosticApi::d3d12, false)) {
                afw_note_warp_observer(true);
                installed = true;
            } else FreeLibrary(module);
        }
    }

    const auto observed_public_runtime = GetModuleHandleW(L"nvngx_dlss.dll");
    const auto public_runtime = runtime_ready_for_direct_hooks(
        observed_public_runtime,
        public_runtime_stability,
        L"nvngx_dlss.dll",
        require_runtime_stability
    ) ? observed_public_runtime : nullptr;
    // DX11 discovery remains independent of AFW's DX12 snippet requirements.
    // Loading AFW must not disable a game's ordinary cached DX11 exports.
    static RuntimeStability public_d3d11_stability{};
    const auto observed_d3d11_runtime = GetModuleHandleW(L"nvngx_dlss.dll");
    const auto public_d3d11_runtime = runtime_ready_for_direct_hooks(
        observed_d3d11_runtime, public_d3d11_stability, L"nvngx_dlss.dll",
        require_runtime_stability) ? observed_d3d11_runtime : nullptr;
    if (public_d3d11_runtime) d3d11_runtimes[0].module.store(public_d3d11_runtime, std::memory_order_release);
    const auto install_public_d3d11_hook = [&](const char* name, const char* dx12_name,
        void* detour, auto& storage) {
        const auto get_proc = real_get_proc_address.load(std::memory_order_acquire);
        // Some older snippets share entry points. Reserve only actual aliases
        // for AFW's DX12 hooks; distinct DX11 entry points remain usable.
        if (protected_ngx_core_enabled() && public_d3d11_runtime && get_proc &&
            get_proc(public_d3d11_runtime, name) == get_proc(public_d3d11_runtime, dx12_name)) return false;
        return install_direct_hook(public_d3d11_runtime, name, detour, storage, DiagnosticApi::d3d11);
    };

    if (public_runtime != nullptr) {
        diagnostic_note_runtime_loaded(DiagnosticApi::d3d11);
        diagnostic_note_runtime_loaded(DiagnosticApi::d3d12);
    }
    {
        installed |= install_public_d3d11_hook(
            "NVSDK_NGX_D3D11_Init",
            "NVSDK_NGX_D3D12_Init",
            reinterpret_cast<void*>(&hook_init_d3d11),
            real_init_d3d11
        );
        installed |= install_direct_hook(
            public_runtime,
            "NVSDK_NGX_D3D12_Init",
            reinterpret_cast<void*>(&hook_init_d3d12),
            real_init_d3d12,
            DiagnosticApi::d3d12
        );
        installed |= install_direct_hook(
            public_runtime,
            "NVSDK_NGX_D3D12_Shutdown1",
            reinterpret_cast<void*>(&hook_shutdown_d3d12_1),
            real_shutdown_d3d12_1,
            DiagnosticApi::d3d12
        );
        installed |= install_public_d3d11_hook(
            "NVSDK_NGX_D3D11_CreateFeature",
            "NVSDK_NGX_D3D12_CreateFeature",
            reinterpret_cast<void*>(&hook_create_d3d11),
            real_create_d3d11
        );
        installed |= install_public_d3d11_hook(
            "NVSDK_NGX_D3D11_EvaluateFeature",
            "NVSDK_NGX_D3D12_EvaluateFeature",
            reinterpret_cast<void*>(&hook_evaluate_d3d11),
            real_evaluate_d3d11
        );
        installed |= install_public_d3d11_hook(
            "NVSDK_NGX_D3D11_EvaluateFeature_C",
            "NVSDK_NGX_D3D12_EvaluateFeature_C",
            reinterpret_cast<void*>(&hook_evaluate_d3d11_c),
            real_evaluate_d3d11_c
        );
        installed |= install_public_d3d11_hook(
            "NVSDK_NGX_D3D11_ReleaseFeature",
            "NVSDK_NGX_D3D12_ReleaseFeature",
            reinterpret_cast<void*>(&hook_release_d3d11),
            real_release_d3d11
        );
        installed |= install_direct_hook(
            public_runtime,
            "NVSDK_NGX_D3D12_CreateFeature",
            reinterpret_cast<void*>(&hook_create_d3d12),
            real_create_d3d12,
            DiagnosticApi::d3d12
        );
        installed |= install_direct_hook(
            public_runtime,
            "NVSDK_NGX_D3D12_EvaluateFeature",
            reinterpret_cast<void*>(&hook_evaluate_d3d12),
            real_evaluate_d3d12,
            DiagnosticApi::d3d12
        );
        installed |= install_direct_hook(
            public_runtime,
            "NVSDK_NGX_D3D12_EvaluateFeature_C",
            reinterpret_cast<void*>(&hook_evaluate_d3d12_c),
            real_evaluate_d3d12_c,
            DiagnosticApi::d3d12
        );
        installed |= install_direct_hook(
            public_runtime,
            "NVSDK_NGX_D3D12_ReleaseFeature",
            reinterpret_cast<void*>(&hook_release_d3d12),
            real_release_d3d12,
            DiagnosticApi::d3d12
        );
    }

    installed |= install_cached_graphics_hooks(require_runtime_stability);
    installed |= install_cached_d3d11_hooks(require_runtime_stability);

    // SR and RR may coexist. Never overwrite SR trampolines with RR exports.
    static RuntimeStability rr_stability{};
    const auto rr = find_rr_runtime(require_runtime_stability);
    if (runtime_ready_for_direct_hooks(rr, rr_stability, L"nvngx_dlssd.dll", require_runtime_stability)) {
        installed |= install_direct_hook(rr, "NVSDK_NGX_D3D12_CreateFeature",
            reinterpret_cast<void*>(&hook_rr_create_d3d12), real_rr_create_d3d12, DiagnosticApi::d3d12);
        installed |= install_direct_hook(rr, "NVSDK_NGX_D3D12_EvaluateFeature",
            reinterpret_cast<void*>(&hook_rr_evaluate_d3d12), real_rr_evaluate_d3d12, DiagnosticApi::d3d12);
        installed |= install_direct_hook(rr, "NVSDK_NGX_D3D12_EvaluateFeature_C",
            reinterpret_cast<void*>(&hook_rr_evaluate_d3d12_c), real_rr_evaluate_d3d12_c, DiagnosticApi::d3d12);
        installed |= install_direct_hook(rr, "NVSDK_NGX_D3D12_ReleaseFeature",
            reinterpret_cast<void*>(&hook_rr_release_d3d12), real_rr_release_d3d12, DiagnosticApi::d3d12);
    }

    const auto observed_core_runtime = find_core_runtime();
    const auto core_runtime = runtime_ready_for_direct_hooks(
        observed_core_runtime,
        core_runtime_stability,
        L"_nvngx.dll",
        require_runtime_stability
    ) ? observed_core_runtime : nullptr;
    if (core_runtime != nullptr) {
        diagnostic_note_runtime_loaded(DiagnosticApi::d3d11);
        diagnostic_note_runtime_loaded(DiagnosticApi::d3d12);
    }
    {
        installed |= install_direct_hook(
            core_runtime,
            "NVSDK_NGX_D3D11_Init",
            reinterpret_cast<void*>(&hook_core_init_d3d11),
            real_core_init_d3d11,
            DiagnosticApi::d3d11
        );
        installed |= install_direct_hook(
            core_runtime,
            "NVSDK_NGX_D3D12_Init",
            reinterpret_cast<void*>(&hook_core_init_d3d12),
            real_core_init_d3d12,
            DiagnosticApi::d3d12
        );
        installed |= install_direct_hook(
            core_runtime,
            "NVSDK_NGX_D3D12_Shutdown1",
            reinterpret_cast<void*>(&hook_core_shutdown_d3d12_1),
            real_core_shutdown_d3d12_1,
            DiagnosticApi::d3d12
        );
        installed |= install_direct_hook(
            core_runtime,
            "NVSDK_NGX_D3D11_CreateFeature",
            reinterpret_cast<void*>(&hook_core_create_d3d11),
            real_core_create_d3d11,
            DiagnosticApi::d3d11
        );
        installed |= install_direct_hook(
            core_runtime,
            "NVSDK_NGX_D3D11_ReleaseFeature",
            reinterpret_cast<void*>(&hook_core_release_d3d11),
            real_core_release_d3d11,
            DiagnosticApi::d3d11
        );
        installed |= install_direct_hook(
            core_runtime,
            "NVSDK_NGX_D3D12_CreateFeature",
            reinterpret_cast<void*>(&hook_core_create_d3d12),
            real_core_create_d3d12,
            DiagnosticApi::d3d12
        );
        installed |= install_direct_hook(
            core_runtime,
            "NVSDK_NGX_D3D12_EvaluateFeature",
            reinterpret_cast<void*>(&hook_core_evaluate_d3d12),
            real_core_evaluate_d3d12,
            DiagnosticApi::d3d12
        );
        installed |= install_direct_hook(
            core_runtime,
            "NVSDK_NGX_D3D12_ReleaseFeature",
            reinterpret_cast<void*>(&hook_core_release_d3d12),
            real_core_release_d3d12,
            DiagnosticApi::d3d12
        );
    }
    vulkan_install_ngx_hooks(public_runtime);
    vulkan_install_ngx_hooks(core_runtime);
    return installed;
}

void shutdown_direct_export_hooks() noexcept {
    afw_note_warp_observer(false);
    if (!minhook_initialized.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    AcquireSRWLockExclusive(&direct_hook_lock);
    // Recorded marker work can outlive host detach. Keep its Execute/Reset
    // observer installed so retained GPU resources can still be retired safely.
    if (native_observer_status().ready) {
        for (std::size_t i = 0; i < direct_hook_count; ++i) {
            static_cast<void>(MH_DisableHook(direct_hook_targets[i]));
            static_cast<void>(MH_RemoveHook(direct_hook_targets[i]));
        }
    } else {
        static_cast<void>(MH_DisableHook(MH_ALL_HOOKS));
        static_cast<void>(MH_Uninitialize());
    }
    direct_hook_count = 0U;
    direct_hook_targets.fill(nullptr);
    direct_hook_originals.fill(nullptr);
    ReleaseSRWLockExclusive(&direct_hook_lock);

    AcquireSRWLockExclusive(&runtime_stability_lock);
    public_runtime_stability = {};
    core_runtime_stability = {};
    ReleaseSRWLockExclusive(&runtime_stability_lock);
}

template <typename T>
void remember_original(
    std::atomic<T>& storage,
    const FARPROC original,
    const FARPROC replacement
) noexcept {
    if (original == nullptr || original == replacement) return;
    T expected{};
    storage.compare_exchange_strong(
        expected,
        reinterpret_cast<T>(original),
        std::memory_order_acq_rel
    );
}

[[nodiscard]] bool module_name(
    const HMODULE module,
    wchar_t* const output,
    const std::size_t capacity
) noexcept {
    if (module == nullptr || output == nullptr || capacity == 0U) return false;
    const auto length = GetModuleFileNameW(
        module,
        output,
        static_cast<DWORD>(capacity)
    );
    if (length == 0U || length >= capacity) return false;
    wchar_t* name = output;
    for (DWORD index{}; index < length; ++index) {
        if (output[index] == L'\\' || output[index] == L'/') {
            name = output + index + 1U;
        }
    }
    if (name != output) {
        std::memmove(output, name, (std::wcslen(name) + 1U) * sizeof(wchar_t));
    }
    return true;
}

[[nodiscard]] FARPROC replacement_for_name(
    const wchar_t* const target_name,
    const char* const function_name,
    const FARPROC original
) noexcept {
    if (target_name == nullptr || function_name == nullptr || original == nullptr) {
        return original;
    }
    const bool streamline = _wcsicmp(target_name, L"sl.interposer.dll") == 0;
    if (streamline) {
        diagnostic_note_streamline_detected();
        // With the inline hook on an sl.interposer.dll export in place, the
        // host's calls reach the detour through that export. Leave its import
        // slot alone: a slot pointing straight at a detour carries the call
        // past anything hooked on the export after this add-on (OFXR Bridge
        // reads the camera from slSetConstants that way). A slot is patched
        // only while its export's inline hook is unavailable.
        if (streamline_inline_carries(function_name)) {
            static std::atomic<bool> noted{};
            if (!noted.exchange(true, std::memory_order_acq_rel)) {
                trace_event(
                    "Streamline imports left unpatched; the inline export hooks carry them"
                );
            }
            return original;
        }
#define CHEEKY_REPLACE_SL(export_name, storage, hook) \
        if (std::strcmp(function_name, export_name) == 0) { \
            remember_original( \
                storage, \
                original, \
                reinterpret_cast<FARPROC>(&hook) \
            ); \
            diagnostic_note_hook(DiagnosticApi::d3d12); \
            return reinterpret_cast<FARPROC>(&hook); \
        }
        CHEEKY_REPLACE_SL(
            "slEvaluateFeature",
            real_sl_evaluate_feature,
            hook_sl_evaluate_feature
        )
        CHEEKY_REPLACE_SL("slSetTag", real_sl_set_tag, hook_sl_set_tag)
        CHEEKY_REPLACE_SL(
            "slSetTagForFrame",
            real_sl_set_tag_for_frame,
            hook_sl_set_tag_for_frame
        )
        CHEEKY_REPLACE_SL(
            "slSetConstants",
            real_sl_set_constants,
            hook_sl_set_constants
        )
        CHEEKY_REPLACE_SL(
            "slGetFeatureFunction",
            real_sl_get_feature_function,
            hook_sl_get_feature_function
        )
#undef CHEEKY_REPLACE_SL
        return original;
    }

    const bool public_runtime = _wcsicmp(target_name, L"nvngx_dlss.dll") == 0;
    const bool core_name = _wcsicmp(target_name, L"_nvngx.dll") == 0 || _wcsicmp(target_name, L"nvngx.dll") == 0;
    const bool core_runtime = core_name && find_core_runtime() != nullptr &&
        find_core_runtime() == GetModuleHandleW(target_name);
    if (!public_runtime && !core_runtime) return original;

#define CHEEKY_REPLACE(export_name, storage, hook, api) \
    if (std::strcmp(function_name, export_name) == 0) { \
        remember_original(storage, original, reinterpret_cast<FARPROC>(&hook)); \
        diagnostic_note_hook(api); \
        return reinterpret_cast<FARPROC>(&hook); \
    }

    if (public_runtime) {
        CHEEKY_REPLACE("NVSDK_NGX_D3D11_Init", real_init_d3d11, hook_init_d3d11, DiagnosticApi::d3d11)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_Init", real_init_d3d12, hook_init_d3d12, DiagnosticApi::d3d12)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_Shutdown1", real_shutdown_d3d12_1, hook_shutdown_d3d12_1, DiagnosticApi::d3d12)
        CHEEKY_REPLACE("NVSDK_NGX_D3D11_CreateFeature", real_create_d3d11, hook_create_d3d11, DiagnosticApi::d3d11)
        CHEEKY_REPLACE("NVSDK_NGX_D3D11_EvaluateFeature", real_evaluate_d3d11, hook_evaluate_d3d11, DiagnosticApi::d3d11)
        CHEEKY_REPLACE("NVSDK_NGX_D3D11_EvaluateFeature_C", real_evaluate_d3d11_c, hook_evaluate_d3d11_c, DiagnosticApi::d3d11)
        CHEEKY_REPLACE("NVSDK_NGX_D3D11_ReleaseFeature", real_release_d3d11, hook_release_d3d11, DiagnosticApi::d3d11)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_CreateFeature", real_create_d3d12, hook_create_d3d12, DiagnosticApi::d3d12)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_EvaluateFeature", real_evaluate_d3d12, hook_evaluate_d3d12, DiagnosticApi::d3d12)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_EvaluateFeature_C", real_evaluate_d3d12_c, hook_evaluate_d3d12_c, DiagnosticApi::d3d12)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_ReleaseFeature", real_release_d3d12, hook_release_d3d12, DiagnosticApi::d3d12)
    } else {
        CHEEKY_REPLACE("NVSDK_NGX_D3D11_Init", real_core_init_d3d11, hook_core_init_d3d11, DiagnosticApi::d3d11)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_Init", real_core_init_d3d12, hook_core_init_d3d12, DiagnosticApi::d3d12)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_Shutdown1", real_core_shutdown_d3d12_1, hook_core_shutdown_d3d12_1, DiagnosticApi::d3d12)
        CHEEKY_REPLACE("NVSDK_NGX_D3D11_CreateFeature", real_core_create_d3d11, hook_core_create_d3d11, DiagnosticApi::d3d11)
        CHEEKY_REPLACE("NVSDK_NGX_D3D11_ReleaseFeature", real_core_release_d3d11, hook_core_release_d3d11, DiagnosticApi::d3d11)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_CreateFeature", real_core_create_d3d12, hook_core_create_d3d12, DiagnosticApi::d3d12)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_EvaluateFeature", real_core_evaluate_d3d12, hook_core_evaluate_d3d12, DiagnosticApi::d3d12)
        CHEEKY_REPLACE("NVSDK_NGX_D3D12_ReleaseFeature", real_core_release_d3d12, hook_core_release_d3d12, DiagnosticApi::d3d12)
    }
#undef CHEEKY_REPLACE
    return original;
}

[[nodiscard]] FARPROC replacement_for_module(
    const HMODULE target,
    const char* const function_name,
    const FARPROC original
) noexcept {
    std::array<wchar_t, MAX_PATH> name{};
    if(function_name && std::strncmp(function_name,"NVSDK_NGX_VULKAN_",17)==0)
        vulkan_install_ngx_hooks(target);
    return module_name(target, name.data(), name.size())
        ? replacement_for_name(name.data(), function_name, original)
        : original;
}

FARPROC WINAPI hook_get_proc_address(
    const HMODULE target,
    const LPCSTR name
) {
    static std::atomic<std::uint32_t> gpa_calls{};
    const auto call = gpa_calls.fetch_add(1U, std::memory_order_relaxed);
    const auto ordinal = reinterpret_cast<std::uintptr_t>(name) <= 0xFFFFU;
    if (call < 128U) {
        trace_event("HOOKDBG GetProcAddress[%u] ENTER module=%p name=%s ordinal=%s tid=%lu", call, target, ordinal ? "<ordinal>" : (name != nullptr ? name : "<null>"), ordinal ? "yes" : "no", static_cast<unsigned long>(GetCurrentThreadId()));
    }
    const auto original = real_get_proc_address.load(std::memory_order_acquire);
    if (original == nullptr) {
        if (call < 128U) trace_event("HOOKDBG GetProcAddress[%u] original=NULL", call);
        return nullptr;
    }
    const auto resolved = original(target, name);
    if (ordinal) {
        if (call < 128U) trace_event("HOOKDBG GetProcAddress[%u] EXIT ordinal resolved=%p", call, resolved);
        return resolved;
    }
    const auto replacement = replacement_for_module(target, name, resolved);
    if (call < 128U || replacement != resolved) {
        trace_event("HOOKDBG GetProcAddress[%u] EXIT name=%s resolved=%p returned=%p replaced=%s", call, name != nullptr ? name : "<null>", resolved, replacement, replacement != resolved ? "YES" : "no");
    }
    return replacement;
}

[[nodiscard]] bool patch_slot(void** const slot, void* const replacement) noexcept {
    if (slot == nullptr || replacement == nullptr || *slot == replacement) {
        return false;
    }
    AcquireSRWLockExclusive(&patch_lock);
    for (std::size_t index{}; index < patched_slot_count; ++index) {
        if (patched_slots[index].slot == slot) {
            ReleaseSRWLockExclusive(&patch_lock);
            return false;
        }
    }
    if (patched_slot_count >= patched_slots.size()) {
        ReleaseSRWLockExclusive(&patch_lock);
        return false;
    }
    DWORD old_protection{};
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old_protection)) {
        ReleaseSRWLockExclusive(&patch_lock);
        return false;
    }
    patched_slots[patched_slot_count++] = {slot, *slot};
    InterlockedExchangePointer(
        reinterpret_cast<PVOID volatile*>(slot),
        replacement
    );
    DWORD ignored{};
    VirtualProtect(slot, sizeof(*slot), old_protection, &ignored);
    ReleaseSRWLockExclusive(&patch_lock);
    return true;
}

[[nodiscard]] bool is_get_proc_candidate(const HMODULE module) noexcept {
    if (module == GetModuleHandleW(nullptr)) return true;
    std::array<wchar_t, MAX_PATH> name{};
    if (!module_name(module, name.data(), name.size())) return false;
    return _wcsnicmp(name.data(), L"sl.", 3U) == 0 ||
        _wcsnicmp(name.data(), L"sl_", 3U) == 0;
}

[[nodiscard]] bool is_interception_candidate(const HMODULE module) noexcept {
    if (module == GetModuleHandleW(nullptr)) return true;
    std::array<wchar_t, MAX_PATH> name{};
    if (!module_name(module, name.data(), name.size())) return false;
    return _wcsicmp(name.data(), L"sl.interposer.dll") == 0 ||
        _wcsicmp(name.data(), L"sl.common.dll") == 0 ||
        _wcsicmp(name.data(), L"sl.dlss.dll") == 0 ||
        _wcsicmp(name.data(), L"sl.dlss_d.dll") == 0 ||
        _wcsicmp(name.data(), L"sl.dlss_nr.dll") == 0;
}

[[nodiscard]] HMODULE imported_module_handle(const char* const name) noexcept {
    if (name == nullptr) return nullptr;
    std::array<wchar_t, MAX_PATH> wide{};
    const auto length = MultiByteToWideChar(
        CP_ACP,
        0,
        name,
        -1,
        wide.data(),
        static_cast<int>(wide.size())
    );
    return length <= 0 ? nullptr : GetModuleHandleW(wide.data());
}

[[nodiscard]] bool patch_module_imports(const HMODULE module) noexcept {
    if (module == nullptr) return false;
    std::array<wchar_t, MAX_PATH> owner_name{};
    static_cast<void>(module_name(
        module,
        owner_name.data(),
        owner_name.size()
    ));
    auto* const image = reinterpret_cast<std::byte*>(module);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
    const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        image + dos->e_lfanew
    );
    if (headers->Signature != IMAGE_NT_SIGNATURE ||
        headers->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }
    const auto& imports = headers->OptionalHeader.DataDirectory[
        IMAGE_DIRECTORY_ENTRY_IMPORT
    ];
    if (imports.VirtualAddress == 0U || imports.Size == 0U) return false;

    // Do not patch the host executable's GetProcAddress import. Routing the
    // process-wide resolver through an add-on wrapper is unnecessarily invasive
    // and can perturb startup even when every lookup is passed through unchanged.
    // Runtime polling plus direct NGX and Streamline interception cover discovery.
    const bool patch_get_proc = false;
    bool patched{};
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
        image + imports.VirtualAddress
    );
    for (; descriptor->Name != 0U; ++descriptor) {
        if (descriptor->OriginalFirstThunk == 0U ||
            descriptor->FirstThunk == 0U) continue;
        const auto* const imported_name = reinterpret_cast<const char*>(
            image + descriptor->Name
        );
        std::array<wchar_t, MAX_PATH> target_name{};
        MultiByteToWideChar(
            CP_ACP,
            0,
            imported_name,
            -1,
            target_name.data(),
            static_cast<int>(target_name.size())
        );
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            image + descriptor->OriginalFirstThunk
        );
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            image + descriptor->FirstThunk
        );
        const auto target_module = imported_module_handle(imported_name);
        for (; names->u1.AddressOfData != 0U; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const auto* const import = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                image + names->u1.AddressOfData
            );
            const auto* const function_name = reinterpret_cast<const char*>(
                import->Name
            );
            auto* const slot = reinterpret_cast<void**>(&slots->u1.Function);
            if (patch_get_proc && _stricmp(function_name, "GetProcAddress") == 0) {
                const auto current = reinterpret_cast<GetProcAddressFn>(*slot);
                if (current != &hook_get_proc_address) {
                    GetProcAddressFn expected{};
                    real_get_proc_address.compare_exchange_strong(
                        expected,
                        current,
                        std::memory_order_acq_rel
                    );
                    const auto changed = patch_slot(
                        slot,
                        reinterpret_cast<void*>(&hook_get_proc_address)
                    );
                    patched |= changed;
                    if (changed) {
                        trace_event(
                            "IAT patched owner=%ls import=%s!GetProcAddress slot=%p old=%p new=%p",
                            owner_name.data(),
                            imported_name,
                            slot,
                            reinterpret_cast<void*>(current),
                            reinterpret_cast<void*>(&hook_get_proc_address)
                        );
                    }
                }
                continue;
            }
            const auto replacement = target_module != nullptr
                ? replacement_for_module(
                    target_module,
                    function_name,
                    reinterpret_cast<FARPROC>(*slot)
                )
                : replacement_for_name(
                    target_name.data(),
                    function_name,
                    reinterpret_cast<FARPROC>(*slot)
                );
            if (replacement != reinterpret_cast<FARPROC>(*slot)) {
                const auto previous = reinterpret_cast<void*>(*slot);
                const auto changed = patch_slot(
                    slot,
                    reinterpret_cast<void*>(replacement)
                );
                patched |= changed;
                if (changed) {
                    trace_event(
                        "IAT patched owner=%ls import=%s!%s slot=%p old=%p new=%p",
                        owner_name.data(),
                        imported_name,
                        function_name,
                        slot,
                        previous,
                        reinterpret_cast<void*>(replacement)
                    );
                }
            }
        }
    }
    return patched;
}

[[nodiscard]] bool patch_loaded_modules() noexcept {
    std::array<HMODULE, 1024> modules{};
    DWORD required{};
    if (!K32EnumProcessModules(
            GetCurrentProcess(),
            modules.data(),
            static_cast<DWORD>(sizeof(modules)),
            &required
        )) return false;
    const auto count = (std::min)(
        modules.size(),
        static_cast<std::size_t>(required / sizeof(HMODULE))
    );
    // Import tables only change when modules load or unload. Rescan on a new
    // module list (or Streamline/core detection) plus a slow safety rescan; a full walk calls
    // GetModuleFileNameW per import under the loader lock.
    const bool streamline = streamline_loaded();
    std::uint64_t signature = 14695981039346656037ULL ^ count ^ (streamline ? 1ULL << 63U : 0ULL);
    for (std::size_t index{}; index < count; ++index)
        signature = (signature ^ reinterpret_cast<std::uintptr_t>(modules[index])) * 1099511628211ULL;
    signature = (signature ^ reinterpret_cast<std::uintptr_t>(find_core_runtime())) * 1099511628211ULL;
    static std::uint64_t scanned_signature{};
    static ULONGLONG next_full_scan{};
    const auto now = GetTickCount64();
    if (signature == scanned_signature && now < next_full_scan) return false;
    scanned_signature = signature;
    next_full_scan = now + 10000U;
    bool patched{};
    for (std::size_t index{}; index < count; ++index) {
        const bool candidate = streamline
            ? modules[index] == GetModuleHandleW(nullptr)
            : is_interception_candidate(modules[index]);
        if (candidate) {
            patched |= patch_module_imports(modules[index]);
        }
    }
    return patched;
}

void restore_patched_slots() noexcept;

DWORD WINAPI interception_worker(void*) noexcept {
    const auto event = stop_event.load(std::memory_order_acquire);
    bool announced{};
    bool streamline_announced{};
    std::uint32_t worker_tick{};
    while (event != nullptr &&
           WaitForSingleObject(event, 250U) == WAIT_TIMEOUT) {
        drain_hook_debug_loader_events();
        poll_openvr_hooks();
        poll_libovr_hooks();
        if(minhook_initialized.load(std::memory_order_acquire)&&
           !reflex_override::attempted.load(std::memory_order_acquire)&&GetModuleHandleW(L"nvapi64.dll")){
            const bool hooked=reflex_override::install();
            trace_event("NVIDIA Reflex override hooks %s (NvAPI D3D Sleep / SetSleepMode)",hooked?"armed":"unavailable");
        }
        if (minhook_initialized.load(std::memory_order_acquire) &&
            !nvapi_guard::installed.load(std::memory_order_acquire) &&
            GetModuleHandleW(L"nvapi64.dll") != nullptr) {
            const bool guarded = nvapi_guard::install();
            trace_event("NVAPI D3D11 recording calls %s (depth bounds, UAV overlap) under the D3D11 device lock",
                guarded ? "guarded" : "only partly guarded");
        }
        if (worker_tick < 20U) trace_event("HOOKDBG worker tick=%u begin tid=%lu", worker_tick, static_cast<unsigned long>(GetCurrentThreadId()));
        if (streamline_loaded()) {
            if (!streamline_inline_mode.load(std::memory_order_acquire) &&
                !streamline_inline_install_failed.load(
                    std::memory_order_acquire
                )) {
                // Streamline commonly loads after ReShade add-ons. Wait until
                // every mandatory export is present, then install exactly once.
                if (install_streamline_inline_hooks()) {
                    if (!streamline_announced) {
                        streamline_announced = true;
                        log_info("Late-loaded Streamline interception armed.");
                    }
                }
            }
        }

        if (worker_tick < 20U) trace_event("HOOKDBG worker tick=%u patch scan begin", worker_tick);
        const bool patched = patch_loaded_modules();
        if (worker_tick < 20U) trace_event("HOOKDBG worker tick=%u patch scan end patched=%s direct scan begin", worker_tick, patched ? "yes" : "no");
        const bool detoured = install_direct_export_hooks(true);
        if (worker_tick < 20U) trace_event("HOOKDBG worker tick=%u direct scan end detoured=%s", worker_tick, detoured ? "yes" : "no");
        if ((patched || detoured) && !announced) {
            announced = true;
            log_info("NGX D3D11/D3D12 interception armed.");
        }
        if (worker_tick < 20U) trace_event("HOOKDBG worker tick=%u end", worker_tick);
        ++worker_tick;
    }
    return 0U;
}

void restore_patched_slots() noexcept {
    AcquireSRWLockExclusive(&patch_lock);
    for (std::size_t index = patched_slot_count; index > 0U; --index) {
        const auto& patch = patched_slots[index - 1U];
        MEMORY_BASIC_INFORMATION memory{};
        if (patch.slot == nullptr ||
            VirtualQuery(patch.slot, &memory, sizeof(memory)) == 0U ||
            memory.State != MEM_COMMIT) continue;
        DWORD old_protection{};
        if (!VirtualProtect(
                patch.slot,
                sizeof(*patch.slot),
                PAGE_READWRITE,
                &old_protection
            )) continue;
        InterlockedExchangePointer(
            reinterpret_cast<PVOID volatile*>(patch.slot),
            patch.original
        );
        DWORD ignored{};
        VirtualProtect(
            patch.slot,
            sizeof(*patch.slot),
            old_protection,
            &ignored
        );
    }
    patched_slot_count = 0U;
    patched_slots.fill({});
    ReleaseSRWLockExclusive(&patch_lock);
}

}  // namespace

HMODULE find_loaded_ngx_core_runtime() noexcept { return find_core_runtime(); }

void eye_identity_sample_d3d12_passthrough(ID3D12GraphicsCommandList* const list, const NgxHandle* const handle,
    const NgxParameters* const parameters, const NgxResult result) noexcept {
    if (eye_identity_evaluation_sampled || !list || !handle || !parameters || !ngx_succeeded(result) ||
        inside_streamline_evaluation || calibration_evaluation_depth) return;
    try {
        const D3D12NgxEvaluationCall call{D3D12NgxRoute::public_runtime, list, handle, parameters, nullptr};
        if (!recognizable_d3d12_dlss_evaluation(call) || quad_view_snapshot().active) return;
        const auto view = static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(handle));
        DlssFrameContract contract{};
        const bool known = read_ngx_frame_contract(parameters, view, d3d12_game_feature(handle), contract);
        const auto render_width = known ? contract.render_width : get_ui(parameters, "Width");
        const auto render_height = known ? contract.render_height : get_ui(parameters, "Height");
        const auto output_width = known ? contract.output_width : get_ui(parameters, "OutWidth");
        const auto output_height = known ? contract.output_height : get_ui(parameters, "OutHeight");
        eye_identity_observe_passthrough(view,
            eye_identity_subrects(parameters, render_width, render_height, output_width, output_height),
            eye_identity_ngx_projection(parameters));
        // The GPU signals need the depth convention, from the create flags.
        if (known && eye_identity_gpu_enabled()) record_eye_identity_d3d12(list, contract, parameters, nullptr);
        eye_identity_evaluation_sampled = true;
    } catch (...) {}
}

namespace {
const bool eye_identity_passthrough12_registered = [] {
    eye_identity_passthrough12.store(&eye_identity_sample_d3d12_passthrough, std::memory_order_release);
    return true;
}();
} // namespace

void eye_identity_sample_d3d11_passthrough(ID3D11DeviceContext* const context, const NgxHandle* const handle,
    const NgxParameters* const parameters) noexcept {
    if (eye_identity_evaluation_sampled || !context || !handle || !parameters || quad_view_snapshot().active) return;
    try {
        const auto view = static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(handle));
        DlssFrameContract contract{};
        const bool known = read_ngx_frame_contract(parameters, view, 1U, contract);
        const auto render_width = known ? contract.render_width : get_ui(parameters, "Width");
        const auto render_height = known ? contract.render_height : get_ui(parameters, "Height");
        const auto output_width = known ? contract.output_width : get_ui(parameters, "OutWidth");
        const auto output_height = known ? contract.output_height : get_ui(parameters, "OutHeight");
        if (!render_width || !render_height) return;
        const auto projection = eye_identity_ngx_projection(parameters);
        eye_identity_observe_passthrough(view,
            eye_identity_subrects(parameters, render_width, render_height, output_width, output_height), projection);
        if (known && eye_identity_gpu_enabled()) {
            ID3D11Resource* depth{};
            if (ngx_succeeded(parameters->Get("Depth", &depth)) && depth) {
                std::uint32_t x{}, y{}, w{render_width}, h{render_height};
                eye_identity_forward_window(view, projection, render_width, render_height, x, y, w, h);
                eye_identity_gpu11_evaluation(context, view, depth, contract.depth_base_x + x, contract.depth_base_y + y,
                    w, h, contract.depth_inverted);
            }
        }
        eye_identity_evaluation_sampled = true;
    } catch (...) {}
}

void note_d3d12_command_list_submission(
    ID3D12CommandQueue* const queue,
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    note_d3d12_command_list_submission_impl(queue, command_list);
}

void note_d3d12_present(ID3D12CommandQueue* const queue) noexcept {
    note_d3d12_present_impl(queue);
}

void note_d3d12_command_list_reset(ID3D12GraphicsCommandList* const list) noexcept {
    if (!list) return;
    eye_identity_gpu12_list_reset(list);
    std::lock_guard lock(d3d12_nr_timing_mutex);
    const auto identity = timing_list_identity(list, false);
    for (auto& timer : d3d12_nr_timers) for (auto& slot : timer.slots) {
        // Reset discards only the unsubmitted recording. Submitted query data
        // remains owned by its fence until GPU completion, even after list reset.
        if (!slot.pending || slot.queue || slot.fence_value || !slot.command_list ||
            (slot.command_list != list && (!identity || identity != slot.list_identity))) continue;
        slot.command_list->Release(); slot.command_list = nullptr;
        slot.list_identity = 0; slot.pending = false; slot.publish = false;
        ++timing_status.discarded;
    }
}

GpuTimingStatus gpu_timing_status() noexcept {
    std::lock_guard lock(d3d12_nr_timing_mutex);
    auto result = timing_status;
    for (const auto& timer : d3d12_nr_timers) for (const auto& slot : timer.slots) {
        if (!slot.pending) continue;
        if (slot.queue || slot.fence_value) ++result.waiting_gpu;
        else ++result.waiting_submission;
    }
    return result;
}

bool install_early_loader_interception() noexcept {
    real_get_proc_address.store(&GetProcAddress, std::memory_order_release);
    if (early_loader_interception.load(std::memory_order_acquire)) {
        return true;
    }
    const auto patched = patch_module_imports(GetModuleHandleW(nullptr));
    early_loader_interception.store(patched, std::memory_order_release);
    return patched;
}

void uninstall_early_loader_interception() noexcept {
    restore_patched_slots();
    early_loader_interception.store(false, std::memory_order_release);
}

LateAttachStatus late_attach_status() noexcept {
    AcquireSRWLockShared(&streamline_lock);
    const bool seen = has_cached_sl_options;
    ReleaseSRWLockShared(&streamline_lock);
    return {streamline_options_target.load() != nullptr, seen,
        streamline_native_fallback_active.load(), streamline_native_fallback_calls.load()};
}

bool start_interception() noexcept {
    if (started.exchange(true, std::memory_order_acq_rel)) return true;
    reflex_override::running.store(true,std::memory_order_release);
    configure_d3d12_hook_path(configured_settings().d3d12_lower_hook);
    trace_event("D3D12 DLSS hook path: %s (changes require restart)",
        d3d12_lower_hook_enabled() ? "Lower feature runtime" : "Higher call");
    detect_afw_runtime();
    real_get_proc_address.store(&GetProcAddress, std::memory_order_release);
    trace_event("Interception startup begin");
    install_hook_debug_diagnostics();
    trace_event(
        "Early executable interception active=%s",
        early_loader_interception.load(std::memory_order_acquire)
            ? "yes"
            : "no"
    );
    const auto minhook_result = MH_Initialize();
    trace_event(
        "MinHook initialize result=%d",
        static_cast<int>(minhook_result)
    );
    minhook_initialized.store(
        minhook_result == MH_OK ||
            minhook_result == MH_ERROR_ALREADY_INITIALIZED,
        std::memory_order_release
    );

    if (streamline_loaded()) {
        trace_event(
            "Arming Streamline persistent hooks alongside direct NGX hooks"
        );
        if (!install_streamline_inline_hooks()) {
            trace_event(
                streamline_inline_install_failed.load(
                    std::memory_order_acquire
                )
                    ? "Streamline inline hook installation failed; no runtime retry"
                    : "Streamline exports incomplete; worker will retry installation"
            );
        }
    }
    trace_event(
        "HOOKDBG GetProcAddress IAT interception disabled; Streamline interception remains enabled"
    );
    const auto patched = install_early_loader_interception();
    trace_event(
        "Initial executable IAT patch complete patched=%s getProcAddress=disabled",
        patched ? "yes" : "no"
    );
    const auto detoured = install_direct_export_hooks();
    trace_event("Initial direct hook scan complete installed=%s", detoured ? "yes" : "no");
    const auto event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) {
        shutdown_direct_export_hooks();
        restore_patched_slots();
        started.store(false, std::memory_order_release);
        reflex_override::running.store(false,std::memory_order_release);
        uninstall_hook_debug_diagnostics();
        return false;
    }
    stop_event.store(event, std::memory_order_release);
    const auto thread = CreateThread(
        nullptr,
        0U,
        &interception_worker,
        nullptr,
        0U,
        nullptr
    );
    if (thread == nullptr) {
        stop_event.store(nullptr, std::memory_order_release);
        CloseHandle(event);
        shutdown_direct_export_hooks();
        restore_patched_slots();
        started.store(false, std::memory_order_release);
        reflex_override::running.store(false,std::memory_order_release);
        uninstall_hook_debug_diagnostics();
        return false;
    }
    worker_thread.store(thread, std::memory_order_release);
    return true;
}

void stop_interception() noexcept {
    if (!started.exchange(false, std::memory_order_acq_rel)) return;
    reflex_override::running.store(false,std::memory_order_release);
    const auto event = stop_event.exchange(nullptr, std::memory_order_acq_rel);
    const auto thread = worker_thread.exchange(nullptr, std::memory_order_acq_rel);
    if (event != nullptr) SetEvent(event);
    if (thread != nullptr) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
    if (event != nullptr) CloseHandle(event);
    stop_openvr_hooks();
    stop_libovr_hooks();
    restore_streamline_options();
    if (streamline_hook_lock_ready.load(std::memory_order_acquire)) {
        uninstall_streamline_inline_hooks();
    }
    shutdown_direct_export_hooks();
    release_d3d11_dlss_timers();
    release_d3d11_peripheral_dlaa_resources();
    release_d3d12_nr_timers();
    uninstall_early_loader_interception();
    uninstall_hook_debug_diagnostics();
}

}  // namespace cheeky::foveated_dlss
