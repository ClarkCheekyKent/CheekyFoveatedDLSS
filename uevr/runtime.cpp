#include "vulkan_backend.hpp"
#include "vulkan_observer.hpp"
#include "runtime_api.hpp"
#include "settings_io.hpp"
#include "dlss_files.hpp"
#include "companion_server.hpp"
#include "../src/nr_runtime_module.hpp"
#include "frame_cadence.hpp"
#include "gpu_memory.hpp"
#include "system_load.hpp"
#include "../shared/performance_overlay.hpp"
#include "support_bundle.hpp"
#include "eye_calibration_capture.hpp"
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")
#include "graphics_observer.hpp"
#include "processing_owner.hpp"
#include "runtime.hpp"
#include "diagnostics.hpp"
#include "d3d11_peripheral_dlaa.hpp"
#include "d3d11_d3d12_transport.hpp"
#include "eye_calibration.hpp"
#include "quad_view_bridge.hpp"
#include "gaze_foveation.hpp"
#include "openvr_gaze.hpp"
#include "libovr_gaze.hpp"
#include "dlss_nr.hpp"
#include "d3d12_ngx_dispatch.hpp"
#include "fg_capture.hpp"
#include "reflex_override.hpp"
#include "afw_compatibility.hpp"
#include "version.h"
#include <atomic>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <charconv>
#include <chrono>
#include <cmath>
#include <Psapi.h>
#include "ngx_runtime_discovery.hpp"
#include "../shared/startup_diagnostics.hpp"

namespace cheeky::foveated_dlss {
namespace {
// The game's DLSS output for each eye against the OpenXR layer's submitted eye rect.
struct GameResolution { bool known{}, match{true}; unsigned game_width{}, game_height{}, eye_width{}, eye_height{}; };
// Intentionally process-resident: workers and game detours never reference the
// unloadable host adapter, nor call into Lua or UEVR.
struct State {
    std::mutex mutex, log_mutex;
    std::filesystem::path directory, config;
    HANDLE log{INVALID_HANDLE_VALUE}, save_event{}, owner{};
    bool started{}, graphics_ready{}, failed{};
    bool overlay_hotkey_down{};
    std::uint32_t renderer{};
    std::uint32_t game_renderer{UINT32_MAX};
    CheekyRuntimeHost host{CheekyRuntimeHost::uevr};
    void* observed_device{};
    void* observed_queue{};
    std::uint64_t revision{}, saved_revision{}, request{}, applied_request{};
    std::uint64_t attachment_sequence{};
    FrameCadence cadence;
    // Game DLSS detection: API bits latch once a create or evaluation is seen,
    // and a DLSS module that loads after the hooks latches as intercepted.
    ULONGLONG first_frame_tick{};
    unsigned game_dlss_apis{};
    bool dlss_loaded_before_hooks{}, dlss_module_seen{}, not_used_seen{}, dlss_return_noted{};
    // Saved choices the game cannot feed are switched whenever they appear,
    // with one note per fallback. A session-only fallback keeps the ini.
    GameResolution resolution;
    ULONGLONG next_game_input_check{}, resolution_since{};
    bool resolution_mismatch{}, fg_fallback{}, nr_fallback{}, game_inputs_session_only{}, fg_noted{}, nr_noted{};
    std::vector<std::string> game_input_notes;
    GpuMemory memory;
    CheekyFgMemory fg_memory;
    std::uint64_t next_fg_memory_sample{};
    std::uint64_t logged_memory_sample{};
    ULONGLONG next_memory_log{};std::uint64_t logged_local_usage{}; // Memory lines: every 30 s or on a 64 MB change.
    ULONGLONG next_timing_log{},next_load_log{};
    std::string message{"Not initialized"};
    std::atomic<bool> save_requested{}, report_requested{}, donate_requested{};
    std::atomic<bool> report_busy{};
    std::atomic<unsigned> report_open{}, report_then{}; // 1: show the ZIP, 2: open an issue.
    std::filesystem::path report_zip;
    std::string report_summary;
};
State& state() { static auto* instance = new State; return *instance; }
// Never destroyed: its sampler thread may outlive DLL teardown until it exits.
SystemLoadSampler& system_load() { static auto* instance = new SystemLoadSampler; return *instance; }
void sample_fg_memory(State& s,std::uint64_t now) {
    if(now<s.next_fg_memory_sample)return;
    CheekyFgMemory value;fg_memory_diagnostics(value);s.fg_memory=value;s.next_fg_memory_sample=now+1000;
}
// Everything the OpenXR layer made for Frame Gen. With Frame Gen off it works
// for DLSS 5 on the headset image alone.
std::uint64_t fg_memory_bytes(const CheekyFgMemory& value) {
    std::uint64_t bytes{};
    for (const auto& bucket : value.categories) bytes += bucket.bytes;
    return bytes;
}
std::string fg_memory_json(const CheekyFgMemory& value) {
    std::ostringstream out;out << std::boolalpha;
    out << "{\"layer_supported\":" << bool(value.supported) << ",\"presenter_present\":" << bool(value.presenter_present)
        << ",\"guides_supported\":" << bool(value.guides_supported) << ",\"capture_tick\":" << value.capture_tick
        << ",\"worker_tick\":" << value.worker_tick << ",\"presenter_tick\":" << value.presenter_tick << ",\"guide_tick\":" << value.guide_tick
        << ",\"categories\":{";
    std::uint64_t app_bytes{},runtime_bytes{},unknown{};
    for(unsigned i=0;i<fg_memory::count;++i){const auto& b=value.categories[i];
        if(i)out << ',';
        out << '"' << fg_memory::names[i] << "\":{\"bytes\":" << b.bytes << ",\"resources\":" << b.resources
            << ",\"reusable_bytes\":" << b.reusable_bytes << ",\"reusable_resources\":" << b.reusable_resources
            << ",\"unknown_resources\":" << b.unknown_resources << '}';
        if(i<fg_memory::swapchain_native)app_bytes+=b.bytes;else runtime_bytes+=b.bytes;
        unknown+=b.unknown_resources;
    }
    out << "},\"app_resource_bytes\":" << app_bytes << ",\"swapchain_estimated_bytes\":" << runtime_bytes
        << ",\"known_resource_bytes\":" << app_bytes+runtime_bytes << ",\"unknown_resources\":" << unknown << '}';return out.str();
}
// DllMain detach uses only these atomics, never state() construction or a lock.
std::atomic<bool> adapter_attached{};
std::atomic<std::uint64_t> active_attachment{};

const char* host_id(CheekyRuntimeHost host) noexcept {
    switch (host) {
    case CheekyRuntimeHost::uevr: return "uevr";
    case CheekyRuntimeHost::standalone: return "standalone";
    case CheekyRuntimeHost::native_vr: return "native_vr";
    case CheekyRuntimeHost::openxr_layer: return "openxr_layer";
    }
    return "unknown";
}
const char* host_label(CheekyRuntimeHost host) noexcept {
    switch (host) {
    case CheekyRuntimeHost::uevr: return "UEVR plugin";
    case CheekyRuntimeHost::standalone: return "Standalone";
    case CheekyRuntimeHost::native_vr: return "Native VR";
    case CheekyRuntimeHost::openxr_layer: return "OpenXR layer";
    }
    return "Unknown host";
}

// The game DLSS modules the hooks target: named or OTA SR and RR snippets, and
// Streamline's DLSS plugins. _nvngx.dll is left out because DLSS-NR loads it too.
bool game_dlss_module_loaded() {
    for (const auto name : {L"nvngx_dlss.dll", L"nvngx_dlssd.dll", L"sl.dlss.dll", L"sl.dlss_d.dll"})
        if (GetModuleHandleW(name)) return true;
    std::array<HMODULE, 2048> modules{};
    DWORD required{};
    if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(), sizeof(modules), &required)) return false;
    for (std::size_t i = 0; i < (std::min<std::size_t>)(modules.size(), required / sizeof(HMODULE)); ++i) {
        std::array<wchar_t, 2048> path{};
        const auto length = GetModuleFileNameW(modules[i], path.data(), static_cast<DWORD>(path.size()));
        if (length && length < path.size() &&
            (is_dlss_sr_runtime_path({path.data(), length}) || is_dlss_rr_runtime_path({path.data(), length}))) return true;
    }
    return false;
}

// Shared by every menu. Active latches on any create or evaluation. A DLSS
// module that loaded after the hooks is intercepted and never falls back,
// however long the game goes without a call (menus, some views). Unknown means
// one was already loaded when the hooks went in; not_used means none loaded.
// The first 2 s of frames count as intercepted, so startup loads are seen.
const char* game_dlss_state(State& s) {
    for (unsigned index = 0; index < 2; ++index) {
        const auto d = diagnostic_snapshot(index ? DiagnosticApi::d3d12 : DiagnosticApi::d3d11);
        if (d.create_calls || d.evaluate_calls) s.game_dlss_apis |= 1U << index;
    }
    if (vulkan_backend_status().calls) s.game_dlss_apis |= 4U;
    if (s.game_dlss_apis) return "active";
    if (s.dlss_module_seen) return "intercepted";
    const bool settled = s.started && s.first_frame_tick && GetTickCount64() - s.first_frame_tick >= 2000;
    return !settled ? "intercepted" : s.dlss_loaded_before_hooks ? "unknown" : "not_used";
}

// Our NGX detours on a DLSS runtime, or Streamline's DLSS exports, are in place.
bool game_dlss_hooked() {
    for (const auto api : {DiagnosticApi::d3d11, DiagnosticApi::d3d12}) {
        const auto d = diagnostic_snapshot(api);
        if (d.hook_discovered || d.direct_detour_installed) return true;
    }
    return false;
}

// The layer pairs DLSS guides only with an eye image of the same size. A
// calibrated crop (one DLSS output feeding both eyes) is applied first, and
// 2 px absorbs its rounding. Unknown sizes count as a match.
GameResolution game_resolution() {
    GameResolution r;
    const auto gaze = gaze_diagnostics();
    if (!gaze.layer_present || !fg_status().layer_present || quad_view_snapshot().active) return r;
    const auto details = stereo_view_details();
    const auto within_2px = [](unsigned a, unsigned b) { return (a > b ? a - b : b - a) <= 2U; };
    bool all = true;
    for (unsigned eye = 0; eye < 2; ++eye) {
        const auto& xr = gaze.views[eye];
        if (!xr.xr_width || !xr.xr_height) continue;
        if (!r.eye_width) { r.eye_width = xr.xr_width; r.eye_height = xr.xr_height; }
        bool matched = false;
        for (const auto& v : details) {
            if (!v.recently_evaluated || v.quad_region || !v.evaluation_output_width || !v.evaluation_output_height) continue;
            auto w = v.evaluation_output_width, h = v.evaluation_output_height;
            const auto a = stereo_eye_assignment(v.view_id);
            if (a.calibrated && (a.shared_source || a.eye_index == eye) && a.source_crops[eye].valid) {
                w = static_cast<unsigned>(std::lround(w * a.source_crops[eye].width));
                h = static_cast<unsigned>(std::lround(h * a.source_crops[eye].height));
            }
            if (!r.game_width) { r.game_width = w; r.game_height = h; }
            if (within_2px(w, xr.xr_width) && within_2px(h, xr.xr_height)) matched = true;
        }
        all = all && matched;
    }
    r.known = r.eye_width && r.game_width;
    r.match = !r.known || all;
    return r;
}

std::string game_dlss_json(State& s) {
    const auto elapsed = s.first_frame_tick ? GetTickCount64() - s.first_frame_tick : 0;
    const auto effective = universal_nr_settings();
    std::ostringstream out; out << std::boolalpha;
    out << "{\"state\":\"" << game_dlss_state(s) << "\",\"d3d11\":" << bool(s.game_dlss_apis & 1U) << ",\"d3d12\":" << bool(s.game_dlss_apis & 2U)
        << ",\"vulkan\":" << bool(s.game_dlss_apis & 4U) << ",\"late_attach\":" << s.dlss_loaded_before_hooks
        << ",\"module_loaded\":" << (s.dlss_loaded_before_hooks || s.dlss_module_seen) << ",\"hooked\":" << game_dlss_hooked()
        << ",\"grace_ms\":2000,\"elapsed_ms\":" << elapsed
        << ",\"fg_fallback\":" << s.fg_fallback << ",\"nr_fallback\":" << s.nr_fallback
        << ",\"effective\":{\"fg_center_method\":" << effective.fg.center_method << ",\"fg_peripheral_method\":" << effective.fg.peripheral_method
        << ",\"nr_processing_order\":" << static_cast<unsigned>(effective.nr_processing_order) << "},\"notes\":[";
    for (std::size_t i = 0; i < s.game_input_notes.size(); ++i) out << (i ? "," : "") << "{\"text\":\"" << json_escape(s.game_input_notes[i]) << "\"}";
    out << "],\"files\":" << dlss_files_json() << '}';
    return out.str();
}

std::string snapshot_locked(State& s) {
    std::ostringstream out; out.imbue(std::locale::classic()); out << std::boolalpha << std::setprecision(6);
    const auto observer = native_observer_status();
    const auto gaze = gaze_diagnostics();
    const auto views = stereo_view_statistics();
    const auto details = stereo_view_details();
    const auto quad=quad_view_snapshot();const bool app_quad=quad.active&&quad_is_app_snapshot(quad);
    CheekyQuadFgStatsV1 quad_fg;const bool quad_guides=quad.active&&!app_quad&&quad_fg_stats(quad_fg);
    const auto receiving_views = std::count_if(details.begin(), details.end(),
        [](const auto& view) { return view.recently_evaluated; });
    const auto evaluated_views = std::count_if(details.begin(), details.end(),
        [](const auto& view) { return view.evaluation_calls != 0; });
    const auto nr = dlss_nr_snapshot();
    const auto attach = late_attach_status();
    const auto afw = afw_compatibility_status();
    const auto afw_projection = afw_stereo_projection();
    const auto afw_coverage = afw_coverage_status();
    const auto frame = diagnostic_snapshot(DiagnosticApi::d3d11);
    const auto gpu = gpu_timing_status();
    const auto fg = fg_status();
    s.memory.poll(GetTickCount64());
    sample_fg_memory(s,GetTickCount64());
    CheekyFgPerformance fg_time;const bool fg_time_supported=fg_performance(fg_time);
    CheekyFgBatchTimingsV2 fg_batch;fg_batch_timings(fg_batch);
    CheekyFgCadence fg_rates;fg_cadence(fg_rates);
    CheekyFgAutoStatus fg_auto;fg_auto_status(fg_auto);
    CheekyFgPacingTimeline fg_pacing;fg_pacing_timeline(fg_pacing);
    CheekyFgNativeSubmissionLatency fg_native_latency;fg_native_submission_latency(fg_native_latency);
    CheekyFgOverhead fg_extra;fg_overhead(fg_extra);
    CheekyFgPresentation fg_present;fg_presentation(fg_present);
    CheekyFgExperimentDiagnostics fg_exp;fg_experiment_diagnostics(fg_exp);
    CheekyFgDirectOutput fg_direct;fg_direct_output_diagnostics(fg_direct);
    CheekyFgDirectOutputDetails fg_direct_details;fg_direct_output_details(fg_direct_details);
    CheekyFgCaptureHealth fg_capture;
    if(auto self=GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll"))
        if(auto query=reinterpret_cast<CheekyFgCaptureHealthFn>(GetProcAddress(self,"CheekyFG_GetCaptureHealth")))query(&fg_capture);
    auto crop_preview = cheeky::fov_crop::PreviewStatus::waiting;
    unsigned submission_api{};
    if (const auto layer = GetModuleHandleW(L"CheekyOpenXRLayer.dll")) {
        const auto query = reinterpret_cast<cheeky::fov_crop::GetPreviewStatusV1>(GetProcAddress(layer, "CheekyFovCrop_GetPreviewStatusV1"));
        if (query) crop_preview = query();
        const auto submission = reinterpret_cast<unsigned (*)() noexcept>(GetProcAddress(layer, "CheekyOpenXR_GetSubmissionApiV1"));
        if (submission) submission_api = submission();
    }
    if (!submission_api) submission_api = openvr_submission_graphics_api();
    if (!submission_api) submission_api = libovr_submission_graphics_api();
    const auto game_dlss = game_dlss_json(s);
    auto game_renderer = s.game_renderer;
    if (game_renderer == UINT32_MAX) {
        // Some headset-only hosts never see a desktop Present. The game's
        // observed DLSS API can identify the renderer independently of XR.
        if (s.game_dlss_apis == 1U) game_renderer = 0;
        if (s.game_dlss_apis == 2U) game_renderer = 1;
        if (s.game_dlss_apis == 4U) game_renderer = 2;
    }
    const char* render_name = game_renderer == 0 ? "DX11" : game_renderer == 1 ? "DX12" : game_renderer == 2 ? "Vulkan" : "";
    const char* submission_name = submission_api == 11 ? "DX11" : submission_api == 12 ? "DX12" : submission_api == 100 ? "Vulkan" : "";
    out << "{\"protocol\":1,\"version\":\"" CHEEKY_VERSION "-" << host_id(s.host)
        << "\",\"host\":\"" << host_id(s.host)
        << "\",\"host_supports_afw_projection\":" << (s.host == CheekyRuntimeHost::uevr)
        << ",\"request\":" << s.request
        << ",\"revision\":" << s.revision << ",\"saved_revision\":" << s.saved_revision
        << ",\"applied_request\":" << s.applied_request
        << ",\"attached\":" << adapter_attached.load() << ",\"ready\":" << (s.started && s.graphics_ready)
        << ",\"processing\":" << current_settings().enabled
        << ",\"fov_crop_preview\":" << static_cast<unsigned>(crop_preview)
        << ",\"renderer\":" << s.renderer << ",\"render_api\":\"" << render_name
        << "\",\"submission_api\":\"" << submission_name << "\",\"message\":\"" << json_escape(s.message)
        << "\",\"settings\":" << settings_json(configured_settings())
        << ",\"setting_groups\":" << setting_groups_json();
    out << ",\"reflex_override\":{\"requested\":" << reflex_override::requested.load()
        << ",\"active\":" << reflex_override::active() << ",\"hooked\":" << reflex_override::installed.load()
        << ",\"sleep_calls_bypassed\":" << reflex_override::suppressed_calls.load()
        << ",\"last_status\":" << reflex_override::last_status.load() << "}";
    const auto& memory=s.memory;
    out << ",\"gpu_memory\":{\"supported\":" << bool(memory.adapter)
        << ",\"scope\":\"process\",\"adapter\":\"" << json_escape(memory.name) << "\",\"node\":" << memory.node
        << ",\"dedicated_capacity_bytes\":" << memory.dedicated_capacity << ",\"samples\":" << memory.samples
        << ",\"sampled_at_tick\":" << memory.sampled_at << ",\"sample_age_ms\":" << GetTickCount64()-memory.sampled_at
        << ",\"adapter_result\":" << static_cast<unsigned long>(memory.adapter_result);
    const auto memory_segment=[&](const char* name,const GpuMemory::Segment& m){
        out << ",\"" << name << "\":{\"valid\":" << m.valid << ",\"result\":" << static_cast<unsigned long>(m.result)
            << ",\"usage_bytes\":" << m.usage << ",\"budget_bytes\":" << m.budget << ",\"headroom_bytes\":" << m.headroom
            << ",\"over_budget_bytes\":" << m.over_budget << ",\"peak_bytes\":" << m.peak << ",\"over_budget_samples\":" << m.over_budget_samples << "}";
    };
    memory_segment("local",memory.local);memory_segment("nonlocal",memory.nonlocal);
    out << ",\"baseline\":{\"valid\":" << memory.baseline_valid << ",\"nonlocal_valid\":" << memory.baseline_nonlocal_valid
        << ",\"fg_enabled\":" << memory.baseline_fg_enabled << ",\"tick\":" << memory.baseline_at
        << ",\"local_bytes\":" << memory.baseline_local << ",\"nonlocal_bytes\":" << memory.baseline_nonlocal
        << ",\"local_delta_bytes\":" << (memory.baseline_valid&&memory.local.valid?std::int64_t(memory.local.usage)-std::int64_t(memory.baseline_local):0)
        << ",\"nonlocal_delta_bytes\":" << (memory.baseline_nonlocal_valid&&memory.nonlocal.valid?std::int64_t(memory.nonlocal.usage)-std::int64_t(memory.baseline_nonlocal):0) << "}"
        << ",\"fg_resources\":" << fg_memory_json(s.fg_memory) << "}";
    const auto load=system_load().latest();
    out << ",\"system_load\":{\"valid\":" << load.valid << ",\"gpu_valid\":" << load.gpu_valid
        << ",\"sample_age_ms\":" << (load.tick?GetTickCount64()-load.tick:0)
        << ",\"cpu_total_percent\":" << load.cpu_total << ",\"cpu_busiest_core_percent\":" << load.cpu_busiest_core
        << ",\"cpu_game_percent\":" << load.cpu_process << ",\"gpu_busy_percent\":" << load.gpu_busy
        << ",\"gpu_game_percent\":" << load.gpu_game << ",\"gpu_encode_percent\":" << load.gpu_encode << ",\"gpu_engine\":\"" << json_escape(load.gpu_engine) << "\""
        << ",\"gpu_3d_percent\":" << load.gpu_3d << ",\"gpu_graphics_percent\":" << load.gpu_graphics << ",\"gpu_compute_percent\":" << load.gpu_compute
        << ",\"gpu_flow_percent\":" << load.gpu_flow << ",\"gpu_copy_percent\":" << load.gpu_copy << ",\"vram_used_bytes\":" << load.vram_used << "}"
        << ",\"fg\":{\"layer_present\":" << bool(fg.layer_present)
        << ",\"game_resolution_match\":{\"known\":" << s.resolution.known << ",\"match\":" << !s.resolution_mismatch
        << ",\"game_width\":" << s.resolution.game_width << ",\"game_height\":" << s.resolution.game_height
        << ",\"eye_width\":" << s.resolution.eye_width << ",\"eye_height\":" << s.resolution.eye_height << '}'
        << ",\"controls_supported\":" << bool(fg.controls_supported)
        << ",\"compatible_session\":" << bool(fg.compatible_session)
        << ",\"active\":" << bool(fg.active)
        << ",\"state\":\"" << fg_state_name(fg.state) << "\""
        << ",\"diagnostic\":\"" << json_escape(fg_diagnostic().message) << "\""
        << ",\"native_frames\":" << fg.native_frames
        << ",\"generated_frames\":" << fg.generated_frames
        << ",\"fallback_frames\":" << fg.fallback_frames
        << ",\"captured_guides\":" << (quad_guides?quad_fg.snapshots:fg_capture.captured_guides)
        << ",\"eligible_guides\":" << fg_capture.eligible
        << ",\"pending_guides\":" << fg_capture.pending
        << ",\"foreign_guides\":" << fg_capture.foreign
        << ",\"match_reason\":\"" << json_escape(quad_guides?(quad_fg.assembly_stage==4?"Quad guide assembly ready":"Waiting for four current view guides"):fg_capture.match_reason) << "\""
        << ",\"automatic\":{\"supported\":" << bool(fg_auto.supported) << ",\"enabled\":" << bool(fg_auto.enabled)
        << ",\"valid\":" << bool(fg_auto.valid) << ",\"selected\":" << fg_auto.selected << ",\"presented\":" << fg_auto.presented
        << ",\"maximum\":" << fg_auto.maximum << ",\"reason\":" << fg_auto.reason << ",\"samples\":" << fg_auto.samples
        << ",\"switches\":" << fg_auto.switches << ",\"cpu_ms\":" << fg_auto.cpu_ms << ",\"gpu_ms\":" << fg_auto.gpu_ms << ",\"fg_ms\":" << fg_auto.fg_ms << "}"
        << ",\"performance\":{\"supported\":" << fg_time_supported
        << ",\"gpu_supported\":" << bool(fg_time.gpu_supported)
        << ",\"gpu_valid\":" << bool(fg_time.gpu_valid)
        << ",\"foveated_eyes\":" << fg_time.foveated_eyes
        << ",\"window_samples\":" << fg_time.window_samples
        << ",\"gpu_samples\":" << fg_time.gpu_samples
        << ",\"center_ms\":" << fg_time.center_ms << ",\"center_last_ms\":" << fg_time.center_last_ms
        << ",\"periphery_ms\":" << fg_time.periphery_ms << ",\"periphery_last_ms\":" << fg_time.periphery_last_ms
        << ",\"preparation_ms\":" << fg_time.preparation_ms << ",\"preparation_last_ms\":" << fg_time.preparation_last_ms
        << ",\"total_ms\":" << fg_time.total_ms << ",\"total_last_ms\":" << fg_time.total_last_ms
        << ",\"completion_wait_ms\":" << fg_time.completion_wait_ms
        << ",\"copy_wait_ms\":" << fg_time.copy_wait_ms
        << ",\"xr_wait_ms\":" << fg_time.xr_wait_ms
        << ",\"xr_period_ms\":" << fg_time.xr_period_ms
        << ",\"asynchronous_presenter\":" << bool(fg_time.asynchronous_presenter)
        << ",\"queued_native\":" << fg_time.queued_native << ",\"skipped_native\":" << fg_time.skipped_native
        << ",\"producer_cpu_ms\":" << fg_time.producer_cpu_ms << ",\"pacing_wait_ms\":" << fg_time.pacing_wait_ms
        << ",\"color_token\":" << fg_time.color_token << ",\"guide_token\":" << fg_time.guide_token
        << ",\"mismatched_guides\":" << fg_time.mismatched_guides
        << ",\"color_render_frame\":" << fg_time.color_render_frame << ",\"guide_render_frame\":" << fg_time.guide_render_frame
        << ",\"inference_color_format\":" << fg_time.inference_color_format << ",\"shared_gpu_queue\":" << fg_time.shared_gpu_queue
        << ",\"center_width\":" << fg_time.center_width << ",\"center_height\":" << fg_time.center_height
        << ",\"peripheral_width\":" << fg_time.peripheral_width << ",\"peripheral_height\":" << fg_time.peripheral_height
        << ",\"output_width\":" << fg_time.output_width << ",\"output_height\":" << fg_time.output_height
        << ",\"peripheral_method\":" << fg_time.peripheral_method
        << ",\"source_depth_format\":" << fg_time.source_depth_format
        << ",\"source_motion_format\":" << fg_time.source_motion_format << "}"
        << ",\"batch_timing\":{\"supported\":" << bool(fg_batch.supported) << ",\"valid\":" << bool(fg_batch.valid)
        << ",\"samples\":" << fg_batch.samples << ",\"generated_count\":" << fg_batch.generated_count
        << ",\"optical_separated\":" << bool(fg_batch.optical_separated)
        << ",\"optical_ms\":" << fg_batch.optical_ms << ",\"optical_last_ms\":" << fg_batch.optical_last_ms
        << ",\"optical_regions\":" << fg_batch.optical_regions << ",\"batch_ms\":" << fg_batch.batch_ms
        << ",\"batch_last_ms\":" << fg_batch.batch_last_ms << ",\"phases\":[";
    for(unsigned i=0;i<fg_batch.generated_count&&i<3;++i){if(i)out << ',';
        out << "{\"index\":" << i+1 << ",\"ms\":" << fg_batch.phase_ms[i] << ",\"last_ms\":" << fg_batch.phase_last_ms[i] << '}';}
    out << "]}"
        << ",\"pacing_timeline\":{\"supported\":" << bool(fg_pacing.supported)
        << ",\"recent_generated\":" << bool(fg_pacing.recent_generated)
        << ",\"generated_last_tick\":" << fg_pacing.generated_last_tick
        << ",\"deferred_events\":" << fg_pacing.deferred_events << ",\"deferred_releases\":" << fg_pacing.deferred_releases
        << ",\"clock_late_ms\":" << fg_pacing.clock_late_ms << ",\"clock_late_last_ms\":" << fg_pacing.clock_late_last_ms
        << ",\"credit_deferred_ms\":" << fg_pacing.credit_deferred_ms << ",\"credit_deferred_last_ms\":" << fg_pacing.credit_deferred_last_ms
        << ",\"game_wait_credit_ms\":" << fg_pacing.game_wait_credit_ms << ",\"game_wait_credit_last_ms\":" << fg_pacing.game_wait_credit_last_ms
        << ",\"game_begin_gate_ms\":" << fg_pacing.game_begin_gate_ms << ",\"game_begin_gate_last_ms\":" << fg_pacing.game_begin_gate_last_ms
        << ",\"presenter_content_ms\":" << fg_pacing.presenter_content_ms << ",\"presenter_content_last_ms\":" << fg_pacing.presenter_content_last_ms
        << ",\"native_xr_end_ms\":" << fg_pacing.native_xr_end_ms << ",\"native_xr_end_last_ms\":" << fg_pacing.native_xr_end_last_ms
        << ",\"generated_xr_end_ms\":" << fg_pacing.generated_xr_end_ms << ",\"generated_xr_end_last_ms\":" << fg_pacing.generated_xr_end_last_ms
        << ",\"fg_submit_to_complete_ms\":" << fg_pacing.fg_submit_to_complete_ms << ",\"fg_submit_to_complete_last_ms\":" << fg_pacing.fg_submit_to_complete_last_ms << "}"
        << ",\"native_submission_latency\":{\"supported\":" << bool(fg_native_latency.supported)
        << ",\"enabled\":" << bool(fg_native_latency.enabled)
        << ",\"gpu_samples\":" << fg_native_latency.gpu_samples
        << ",\"missing_stamps\":" << fg_native_latency.missing_stamps
        << ",\"pending\":" << fg_native_latency.pending
        << ",\"held_samples\":" << fg_native_latency.held_samples
        << ",\"early_samples\":" << fg_native_latency.early_samples
        << ",\"gpu_ready_to_submit_ms\":" << fg_native_latency.gpu_ready_to_submit_ms
        << ",\"gpu_ready_to_submit_last_ms\":" << fg_native_latency.gpu_ready_to_submit_last_ms
        << ",\"native_hold_ms\":" << fg_native_latency.native_hold_ms
        << ",\"native_hold_last_ms\":" << fg_native_latency.native_hold_last_ms
        << ",\"submit_ahead_ms\":" << fg_native_latency.submit_ahead_ms
        << ",\"submit_ahead_last_ms\":" << fg_native_latency.submit_ahead_last_ms
        << ",\"capture_to_submit_ms\":" << fg_native_latency.capture_to_submit_ms
        << ",\"capture_to_submit_last_ms\":" << fg_native_latency.capture_to_submit_last_ms << "}"
        << ",\"cadence\":{\"supported\":" << bool(fg_rates.supported) << ",\"valid\":" << bool(fg_rates.valid)
        << ",\"game_fps\":" << fg_rates.game_fps << ",\"native_fps\":" << fg_rates.native_fps
        << ",\"generated_fps\":" << fg_rates.generated_fps << ",\"unique_fps\":" << fg_rates.unique_fps
        << ",\"submission_fps\":" << fg_rates.submission_fps
        << ",\"refresh_hz\":" << fg_rates.refresh_hz << ",\"native_target_fps\":" << fg_rates.native_target_fps
        << ",\"application_period_ms\":" << fg_rates.application_period_ms
        << ",\"app_image_wait_ms\":" << fg_rates.app_image_wait_ms << ",\"present_image_wait_ms\":" << fg_rates.present_image_wait_ms
        << ",\"begin_ms\":" << fg_rates.begin_ms << ",\"end_ms\":" << fg_rates.end_ms
        << ",\"present_cpu_ms\":" << fg_rates.present_cpu_ms
        << ",\"app_begin_ms\":" << fg_rates.app_begin_ms << ",\"app_end_ms\":" << fg_rates.app_end_ms
        << ",\"app_release_ms\":" << fg_rates.app_release_ms << "}"
        << ",\"overhead\":{\"supported\":" << bool(fg_extra.supported)
        << ",\"guide_samples\":" << fg_extra.guide_samples << ",\"capture_samples\":" << fg_extra.capture_samples
        << ",\"publication_samples\":" << fg_extra.publication_samples << ",\"upload_samples\":" << fg_extra.upload_samples
        << ",\"guide_ms\":" << fg_extra.guide_ms << ",\"guide_last_ms\":" << fg_extra.guide_last_ms
        << ",\"capture_ms\":" << fg_extra.capture_ms << ",\"capture_last_ms\":" << fg_extra.capture_last_ms
        << ",\"publication_ms\":" << fg_extra.publication_ms << ",\"publication_last_ms\":" << fg_extra.publication_last_ms
        << ",\"upload_ms\":" << fg_extra.upload_ms << ",\"upload_last_ms\":" << fg_extra.upload_last_ms << "}"
        << ",\"direct_output\":{\"supported\":" << bool(fg_direct.supported) << ",\"requested\":" << bool(fg_direct.requested)
        << ",\"last_path\":" << fg_direct.last_path << ",\"attempts\":" << fg_direct.attempts << ",\"frames\":" << fg_direct.frames
        << ",\"ngx_direct_eyes\":" << fg_direct.ngx_direct_eyes << ",\"ngx_scratch_eyes\":" << fg_direct.ngx_scratch_eyes
        << ",\"fallbacks\":" << fg_direct.fallbacks << ",\"unsupported\":" << fg_direct.unsupported << ",\"not_ready\":" << fg_direct.not_ready
        << ",\"wait_ms\":" << fg_direct.wait_ms << ",\"last_wait_ms\":" << fg_direct.last_wait_ms
        << ",\"details_supported\":" << bool(fg_direct_details.supported) << ",\"reason\":" << unsigned(fg_direct_details.reason)
        << ",\"reason_text\":\"" << cheeky_fg_direct_reason_name(fg_direct_details.reason) << "\",\"eye\":" << fg_direct_details.eye
        << ",\"expected_format\":" << fg_direct_details.expected_format << ",\"chain_format\":" << fg_direct_details.chain_format
        << ",\"image_format\":" << fg_direct_details.image_format << ",\"image_flags\":" << fg_direct_details.image_flags
        << ",\"expected_width\":" << fg_direct_details.expected_width << ",\"expected_height\":" << fg_direct_details.expected_height
        << ",\"chain_width\":" << fg_direct_details.chain_width << ",\"chain_height\":" << fg_direct_details.chain_height
        << ",\"image_width\":" << fg_direct_details.image_width << ",\"image_height\":" << fg_direct_details.image_height
        << ",\"api_result\":" << fg_direct_details.xr_result << "}"
        << ",\"experiments\":{\"supported\":" << bool(fg_exp.supported)
        << ",\"latency_enabled\":" << bool(fg_exp.latency_enabled) << ",\"latency_valid\":" << bool(fg_exp.latency_valid)
        << ",\"full_color_copies\":" << fg_exp.full_color_copies << ",\"direct_eye_copies\":" << fg_exp.direct_eye_copies
        << ",\"eye_crop_copies\":" << fg_exp.eye_crop_copies << ",\"capture_fallbacks\":" << fg_exp.capture_fallbacks
        << ",\"upload_copies\":" << fg_exp.upload_copies << ",\"upload_batches\":" << fg_exp.upload_batches
        << ",\"latency_samples\":" << fg_exp.latency_samples << ",\"latency_rejected\":" << fg_exp.latency_rejected
        << ",\"display_time_supported\":" << bool(fg_exp.display_time_supported)
        << ",\"gpu_ready_samples\":" << fg_exp.gpu_ready_samples << ",\"predicted_samples\":" << fg_exp.predicted_samples
        << ",\"prediction_late\":" << fg_exp.prediction_late << ",\"generated_gate_releases\":" << fg_exp.generated_gate_releases
        << ",\"generated_gate_skips\":" << fg_exp.generated_gate_skips;
    const auto timing=[&](const char* name,const CheekyFgTimingValue& value){out << ",\"" << name << "\":{\"mean\":" << value.mean << ",\"last\":" << value.last << "}";};
    timing("queue_entry",fg_exp.queue_entry);timing("capture_dependency",fg_exp.capture_dependency);
    timing("ready_to_fg",fg_exp.ready_to_fg);timing("gpu_work",fg_exp.gpu_work);
    timing("gpu_to_observed",fg_exp.gpu_to_observed);timing("enqueue_to_observed",fg_exp.enqueue_to_observed);
    timing("submit_to_observed",fg_exp.submit_to_observed);
    timing("native_gpu_tail",fg_exp.native_gpu_tail);timing("gpu_ready_to_submit",fg_exp.gpu_ready_to_submit);
    timing("gpu_ready_to_display",fg_exp.gpu_ready_to_display);
    out << "}"
        << ",\"presentation\":{\"supported\":" << bool(fg_present.supported)
        << ",\"native_samples\":" << fg_present.native_samples << ",\"generated_samples\":" << fg_present.generated_samples
        << ",\"native_age_ms\":" << fg_present.native_age_ms << ",\"native_age_last_ms\":" << fg_present.native_age_last_ms
        << ",\"generated_age_ms\":" << fg_present.generated_age_ms << ",\"generated_age_last_ms\":" << fg_present.generated_age_last_ms
        << ",\"newest_input_age_ms\":" << fg_present.newest_input_age_ms << ",\"newest_input_age_last_ms\":" << fg_present.newest_input_age_last_ms
        << "}}"
        << ",\"d3d12_lower_hook_active\":" << d3d12_lower_hook_enabled()
        << ",\"d3d12_hook_restart_required\":" << d3d12_hook_restart_required(configured_settings().d3d12_lower_hook)
        << ",\"afw_experiment\":{\"enabled\":" << afw.enabled
        << ",\"core_calls\":" << afw.core_calls << ",\"lower_calls\":" << afw.lower_calls
        << ",\"missing_lower_calls\":" << afw.missing_lower_calls
        << ",\"standalone_lower_calls\":" << afw.standalone_lower_calls
        << ",\"rejected_core_reentry\":" << afw.rejected_core_reentry
        << ",\"runtime_candidates\":" << afw.runtime_candidates << ",\"runtime_selected\":" << afw.runtime_selected
        << ",\"warp_observer_ready\":" << afw.warp_observer_ready << ",\"warp_calls\":" << afw.warp_calls
        << ",\"last_warp_age_ms\":" << (afw.last_warp_age_ms == UINT64_MAX ? -1LL : static_cast<long long>(afw.last_warp_age_ms))
        << ",\"warp_metadata_supported\":" << afw.warp_metadata_supported
        << ",\"last_warp_source_eye\":" << (afw.last_warp_source_eye < 2 ? static_cast<int>(afw.last_warp_source_eye) : -1)
        << ",\"last_warp_mode\":" << (afw.last_warp_mode <= 3 ? static_cast<int>(afw.last_warp_mode) : -1)
        << ",\"source_left_calls\":" << afw.source_left_calls << ",\"source_right_calls\":" << afw.source_right_calls
        << ",\"coverage_enabled\":" << afw.coverage_enabled << ",\"rendering_mode_known\":" << afw.rendering_mode_known
        << ",\"rendering_mode\":" << (afw.rendering_mode_known ? static_cast<int>(afw.rendering_mode) : -1)
        << ",\"last_evaluation_eye\":" << (afw.last_evaluation_eye < 2 ? static_cast<int>(afw.last_evaluation_eye) : -1)
        << ",\"early_left_calls\":" << afw.early_left_calls << ",\"early_right_calls\":" << afw.early_right_calls
        << ",\"early_unknown_calls\":" << afw.early_unknown_calls
        << ",\"projection_valid\":" << afw_projection.valid
        << ",\"projection_width\":" << afw_projection.output_width << ",\"projection_height\":" << afw_projection.output_height
        << ",\"coverage_observed\":" << afw_coverage.observed << ",\"coverage_mode\":" << afw_coverage.mode
        << ",\"effective_width\":" << afw_coverage.width << ",\"effective_height\":" << afw_coverage.height
        << ",\"effective_x_offset\":" << afw_coverage.x_offset << ",\"effective_height_offset\":" << afw_coverage.height_offset
        << ",\"effective_center_scale\":" << afw_coverage.center_scale << '}'
        << ",\"eye_calibration\":" << eye_calibration_json()
        << ",\"eye_identity_shadow\":\"" << json_escape(eye_identity_shadow_summary()) << '"'
        << ",\"libovr\":" << libovr_gaze_json()
        << ",\"support\":{\"busy\":" << s.report_busy.load() << ",\"zip\":\"" << json_escape(path_utf8(s.report_zip)) << "\"}"
        << ",\"gpu_timing\":{\"recorded\":" << gpu.recorded << ",\"submitted\":" << gpu.submitted
        << ",\"completed\":" << gpu.completed << ",\"published\":" << gpu.published
        << ",\"discarded\":" << gpu.discarded << ",\"failures\":" << gpu.failures
        << ",\"waiting_submission\":" << gpu.waiting_submission << ",\"waiting_gpu\":" << gpu.waiting_gpu
        << ",\"last_error\":" << gpu.last_error << '}'
        << ",\"frame\":{\"present_ms\":" << s.cadence.average_ms
        << ",\"sr_enabled_ms\":" << frame.foveated_frame_ms << ",\"sr_disabled_ms\":" << frame.native_frame_ms << '}'
        << ",\"late_attach\":{\"options_hooked\":" << attach.streamline_options_hooked
        << ",\"options_seen\":" << attach.streamline_options_seen
        << ",\"native_fallback\":" << attach.streamline_native_fallback
        << ",\"fallback_calls\":" << attach.streamline_fallback_calls << '}'
        << ",\"game_dlss\":" << game_dlss
        << ",\"observer\":{\"ready\":" << observer.ready << ",\"submissions\":" << observer.submissions
        << ",\"copies\":" << observer.copies << ",\"resets\":" << observer.resets << ",\"destroyed\":" << observer.destroyed << '}'
        << ",\"gaze\":{\"layer\":" << gaze.layer_present << ",\"abi\":" << gaze.abi_compatible
        << ",\"input\":" << gaze_input_diagnostics_json(gaze.input)
        << ",\"live\":" << gaze.live << ",\"using_gaze\":" << gaze.using_gaze << ",\"alignment\":" << gaze.alignment_source
        << ",\"afw_bilateral\":" << gaze.afw_bilateral << ",\"afw_fresh_sample\":" << gaze.afw_fresh_sample
        << ",\"ambiguous\":" << gaze.mapping_ambiguous << ",\"views\":" << views.active
        << ",\"registered_views\":" << details.size()
        << ",\"receiving_views\":" << receiving_views
        << ",\"evaluated_views\":" << evaluated_views
        << ",\"never_evaluated_views\":" << details.size() - evaluated_views
        << ",\"activity_window_ms\":2000"
        << ",\"submitted_copies\":" << gaze.submitted_copies
        << ",\"left_mapped\":" << gaze.views[0].resource_mapped << ",\"right_mapped\":" << gaze.views[1].resource_mapped
        << ",\"runtime\":\"" << json_escape(gaze.runtime_name) << "\",\"age_ms\":" << gaze.sample_age_ms
        << ",\"status_flags\":" << gaze.status_flags << ",\"reset_reason\":" << static_cast<unsigned>(gaze.last_reset_reason)
        << ",\"peak_views\":" << views.peak << ",\"seen_views\":" << views.seen << ",\"eyes\":[";
    for (unsigned i = 0; i < 2; ++i) {
        if (i) out << ',';
        const auto& v = gaze.views[i];
        out << "{\"center_u\":" << v.center_u << ",\"center_v\":" << v.center_v
            << ",\"view_id\":\"" << v.dlss_view_id << "\",\"stable_matches\":" << v.stable_matches
            << ",\"delta_x\":" << v.crop_delta_x << ",\"delta_y\":" << v.crop_delta_y
            << ",\"mapped\":" << v.resource_mapped << ",\"packed\":" << v.packed_stereo_mapping
            << ",\"layout\":" << v.layout_mapping
            << ",\"copy\":" << v.copy_mapping << ",\"projection\":" << v.projection_mapping
            << ",\"marker\":" << v.marker_mapping
            << ",\"alignment\":" << v.alignment_source
            << ",\"aligned_u\":" << v.aligned_u << ",\"aligned_v\":" << v.aligned_v
            << ",\"submitted_projection\":" << v.submitted_projection
            << ",\"fov_tangents\":[" << v.fov_tangents[0] << ',' << v.fov_tangents[1]
            << ',' << v.fov_tangents[2] << ',' << v.fov_tangents[3] << "]}";
    }
    out << "]},\"nr\":\"" << json_escape(dlss_nr_state_name(nr.state)) << "\",\"nr_details\":{"
        << "\"route\":\"" << json_escape(dlss_nr_route_name(nr.route)) << "\",\"candidates\":" << nr.candidate_calls
        << ",\"evaluations\":" << nr.evaluation_calls << ",\"failures\":" << nr.failed_calls << ",\"result\":" << nr.last_result
        << ",\"output_width\":" << nr.output_width << ",\"output_height\":" << nr.output_height
        << ",\"processing_order\":" << static_cast<unsigned>(nr.processing_order)
        << ",\"processing_width\":" << nr.processing_width << ",\"processing_height\":" << nr.processing_height
        << ",\"hdr_input\":" << (nr.hdr_input ? "true" : "false")
        << ",\"run_state\":" << static_cast<unsigned>(dlss_nr_run_state(nr))
        << ",\"skip_reason\":\"" << json_escape(nr.skip_reason ? nr.skip_reason : "") << "\""
        << ",\"region_width\":" << nr.region_width << ",\"region_height\":" << nr.region_height
        << ",\"region_x\":" << nr.region_base_x << ",\"region_y\":" << nr.region_base_y
        << ",\"working_width\":" << nr.working_width << ",\"working_height\":" << nr.working_height
        << ",\"codec_creations\":" << nr.codec_creations
        << ",\"border_creations\":" << nr.border_creations
        << ",\"resource_rebinds\":" << nr.resource_rebinds
        << ",\"vram_bytes\":" << nr.intermediate_vram_bytes + nr.model_vram_bytes + (configured_settings().fg.enabled ? 0U : fg_memory_bytes(s.fg_memory))
        << ",\"model_vram_bytes\":" << nr.model_vram_bytes
        << ",\"universal\":{\"requested\":" << (nr.universal.requested ? "true" : "false")
        << ",\"layer_reporting\":" << (nr.universal.layer_reporting ? "true" : "false")
        << ",\"evaluated_left\":" << (nr.universal.evaluated[0] ? "true" : "false")
        << ",\"evaluated_right\":" << (nr.universal.evaluated[1] ? "true" : "false")
        << ",\"game_motion\":" << (nr.universal.game_motion ? "true" : "false")
        << ",\"no_motion\":" << (nr.universal.no_motion ? "true" : "false")
        << ",\"game_depth\":" << (nr.universal.game_depth ? "true" : "false")
        << ",\"shared_flow\":" << (nr.universal.shared_flow ? "true" : "false")
        << ",\"projection_alignment\":" << (nr.universal.projection_alignment ? "true" : "false")
        << ",\"evaluations\":" << nr.universal.evaluations << ",\"fallbacks\":" << nr.universal.fallbacks
        << ",\"resets\":" << nr.universal.resets << ",\"flow_ms\":" << nr.universal.flow_ms
        << ",\"vectors_ms\":" << nr.universal.vectors_ms
        << ",\"reason\":\"" << json_escape(nr.universal.reason ? nr.universal.reason : "") << "\"}}"
        << ",\"nvidia_override_status\":\"" << diagnostic_dlss_override_status() << "\",\"apis\":[";
    for (unsigned index = 0; index < 2; ++index) {
        const auto d = diagnostic_snapshot(index ? DiagnosticApi::d3d12 : DiagnosticApi::d3d11);
        if (index) out << ',';
        out << "{\"state\":\"" << json_escape(diagnostic_state_name(d.state)) << "\",\"hook\":" << d.hook_discovered
            << ",\"creates\":" << d.create_calls << ",\"evaluations\":" << d.evaluate_calls << ",\"active\":" << d.active_calls
            << ",\"reconstruction_feature\":" << d.reconstruction_feature
            << ",\"input_width\":" << d.received_input_width << ",\"input_height\":" << d.received_input_height
            << ",\"output_width\":" << d.received_output_width << ",\"output_height\":" << d.received_output_height
            << ",\"foveated_ms\":" << d.foveated_dlss_gpu_ms << ",\"native_ms\":" << d.native_dlss_gpu_ms
            << ",\"native_peripheral_ms\":" << d.native_peripheral_dlss_gpu_ms
            << ",\"peripheral_ms\":" << d.peripheral_dlaa_gpu_ms << ",\"result\":" << d.last_result
            << ",\"transport_ms\":" << d.transport_gpu_ms
            << ",\"peripheral_preparation_ms\":" << (index ? 0.0F : d3d11_peripheral_dlaa_preparation_gpu_ms())
            << ",\"peripheral_total_ms\":" << (index ? 0.0F : d3d11_peripheral_dlaa_total_gpu_ms())
            << ",\"runtime_loaded\":" << d.runtime_loaded << ",\"streamline\":" << d.streamline_detected
            << ",\"direct_detour\":" << d.direct_detour_installed << ",\"has_private_result\":" << d.has_private_result
            << ",\"private_result\":" << d.last_private_result << ",\"nr_full_ms\":" << d.full_dlss_nr_gpu_ms
            << ",\"nr_foveated_ms\":" << d.foveated_dlss_nr_gpu_ms
            << ",\"before_nr_full_ms\":" << d.before_full_nr_gpu_ms
            << ",\"before_nr_foveated_ms\":" << d.before_foveated_nr_gpu_ms
            << ",\"before_pipeline_ms\":" << d.before_pipeline_gpu_ms
            << ",\"after_pipeline_ms\":" << d.after_pipeline_gpu_ms
            << ",\"motion_width\":" << d.motion_vector_width << ",\"motion_height\":" << d.motion_vector_height
            << ",\"motion_space\":\"" << motion_vector_space_name(d.motion_vector_space)
            << "\",\"execution_path\":\"" << json_escape(d3d11_execution_path_name(d.d3d11_execution_path))
            << "\",\"transport_status\":\"" << json_escape(d3d11_transport_status_name(d.d3d11_transport_status))
            << "\",\"ngx_route\":" << static_cast<unsigned>(d.d3d12_ngx_route)
            << ",\"crop\":{\"input_width\":" << d.passed_crop.input_width << ",\"input_height\":" << d.passed_crop.input_height
            << ",\"input_x\":" << d.passed_crop.input_base_x << ",\"input_y\":" << d.passed_crop.input_base_y
            << ",\"output_width\":" << d.passed_crop.output_width << ",\"output_height\":" << d.passed_crop.output_height
            << ",\"output_x\":" << d.passed_crop.output_base_x << ",\"output_y\":" << d.passed_crop.output_base_y << "}}";
    }
    const auto vk = vulkan_backend_status();
    const auto vk_timing = vulkan_gpu_timings();
    const auto& game_sr = vk_timing[static_cast<std::size_t>(VulkanGpuPass::game_sr)];
    const auto& foveated_sr = vk_timing[static_cast<std::size_t>(VulkanGpuPass::foveated_sr)];
    const auto& nr_before = vk_timing[static_cast<std::size_t>(VulkanGpuPass::nr_before)];
    const auto& nr_after = vk_timing[static_cast<std::size_t>(VulkanGpuPass::nr_after)];
    const auto vulkan_time = [&](const VulkanGpuSample& sample, double value) {
        return sample.workload.feature_id == vk.reconstruction_feature ? value : 0.0;
    };
    const double game_ms = vulkan_time(game_sr, game_sr.ms), foveated_ms = vulkan_time(foveated_sr, foveated_sr.ms);
    out << "],\"vulkan\":{\"state\":\"" << json_escape(vk.reason)
        << "\",\"last_bypass_reason\":\"" << json_escape(vk.last_bypass_reason)
        << "\",\"reconstruction_feature\":" << vk.reconstruction_feature
        << ",\"game_sr_ms\":" << game_ms << ",\"foveated_sr_ms\":" << foveated_ms
        << ",\"sr_focus_ms\":" << vulkan_time(foveated_sr, foveated_sr.focus_ms)
        << ",\"sr_periphery_ms\":" << vulkan_time(foveated_sr, foveated_sr.periphery_ms)
        << ",\"sr_comparable\":" << (game_ms > 0 && foveated_ms > 0 && game_sr.workload == foveated_sr.workload)
        << ",\"nr_running\":" << vk.nr_running << ",\"nr_order\":" << static_cast<unsigned>(vk.nr_order)
        << ",\"nr_before_ms\":" << nr_before.ms << ",\"nr_after_ms\":" << nr_after.ms
        << ",\"nr_before_width\":" << nr_before.workload.input_width << ",\"nr_before_height\":" << nr_before.workload.input_height
        << ",\"nr_after_width\":" << nr_after.workload.output_width << ",\"nr_after_height\":" << nr_after.workload.output_height
        << ",\"evaluations\":" << vk.calls << ",\"active\":" << vk.active
        << ",\"passthrough\":" << vk.passthrough << ",\"failed\":" << vk.failed
        << ",\"result\":" << vk.last_result << ",\"input_width\":" << vk.input_width
        << ",\"input_height\":" << vk.input_height << ",\"output_width\":" << vk.output_width
        << ",\"output_height\":" << vk.output_height << "},\"view_details\":[";
    // Bound the event size even in games that churn many view identities.
    for (std::size_t i = 0; i < (std::min)(details.size(), std::size_t{16}); ++i) {
        const auto& v = details[i];
        if (i) out << ',';
        out << "{\"id\":\"" << v.view_id << "\",\"eye\":\""
            << (v.has_eye_assignment ? (v.second_eye ? "Right" : "Left") : afw.coverage_enabled ? "Unknown (AFW source eye)" : "Unassigned")
            << "\",\"evaluations\":" << v.evaluations
            << ",\"generation\":" << v.generation
            << ",\"evaluation_calls\":" << v.evaluation_calls
            << ",\"activity\":\"" << (v.evaluation_calls ? (v.recently_evaluated ? "Receiving calls" : "Idle") : "Never evaluated") << '"'
            << ",\"last_evaluation_age_ms\":" << (v.evaluation_calls ? std::to_string(v.last_evaluation_age_ms) : "null")
            << ",\"api\":\"" << (v.graphics_api == 11 ? "DX11" : v.graphics_api == 12 ? "DX12" : v.graphics_api == 1 ? "Vulkan" : "Unknown") << '"'
            << ",\"mapping\":\"" << (v.quad_region ? (v.quad_manual ? "Manual quad assignment" : app_quad?"Default quad order":"Verified quad submission") : v.calibrated ? "Calibrated" : v.has_eye_assignment ? "Unverified eye assignment" : "Unassigned") << '"'
            << ",\"region\":\"" << (v.quad_region==1?"Periphery":v.quad_region==2?"Center":"Unknown") << "\",\"has_geometry\":" << v.has_geometry
            << ",\"input_width\":" << v.evaluation_input_width << ",\"input_height\":" << v.evaluation_input_height
            << ",\"output_width\":" << v.evaluation_output_width << ",\"output_height\":" << v.evaluation_output_height
            << ",\"crop_width\":" << v.crop.output_width << ",\"crop_height\":" << v.crop.output_height
            << ",\"crop_x\":" << v.crop.output_base_x << ",\"crop_y\":" << v.crop.output_base_y << '}';
    }
    out << "],\"view_details_total\":" << details.size() << ",\"quad_views\":"<<quad_view_diagnostics_json()<<'}'; return out.str();
}
DWORD WINAPI persistence_worker(void*) {
    auto& s = state();
    for (;;) {
        WaitForSingleObject(s.save_event, INFINITE);
        try {
            if (s.donate_requested.exchange(false)) {
                // Preserve the original donation destination in forks and integrations.
                if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", L"https://linktr.ee/clarkcheekykent", nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
                    std::lock_guard lock(s.mutex);
                    s.message = "Could not open the donation page in your browser.";
                }
            }
            if (s.save_requested.exchange(false)) {
                Settings settings; std::uint64_t revision;
                { std::lock_guard lock(s.mutex); settings = configured_settings(); revision = s.revision; }
                std::string error;
                const auto success = write_settings_file(s.config, settings, error);
                std::lock_guard lock(s.mutex);
                if (success) s.saved_revision = revision;
                else { s.message = error; log_error(error.c_str()); }
            }
            if (s.report_requested.exchange(false)) {
                const auto calibration = eye_calibration_stats();
                const auto capture = request_calibration_images(calibration.enabled && calibration.runtime_active,
                    std::chrono::seconds(5), calibration.enabled ? "vr_not_active" : "calibration_disabled");
                auto images = collect_calibration_images(capture);
                std::string text, settings, summary;
                { std::lock_guard lock(s.mutex);
                    text = snapshot_locked(s); settings = serialize_settings(configured_settings());
                    const auto d = diagnostic_snapshot(s.renderer == 1 ? DiagnosticApi::d3d12 : DiagnosticApi::d3d11);
                    std::ostringstream details;
                    std::array<wchar_t, 32768> executable{};
                    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
                    const auto game = length && length < executable.size() ? path_utf8(std::filesystem::path(executable.data()).filename()) : "Unknown";
                    details << "Cheeky " CHEEKY_VERSION " " << host_label(s.host) << "\nGame: " << game << "\nRenderer: " << (s.renderer == 1 ? "DX12" : "DX11")
                        << "\nDLSS-SR: " << diagnostic_state_name(d.state) << "\nDLSS-NR: " << dlss_nr_state_name(dlss_nr_snapshot().state)
                        << "\nGPU ms (native / center / peripheral): " << d.native_dlss_gpu_ms << " / " << d.foveated_dlss_gpu_ms << " / " << d.peripheral_dlaa_gpu_ms
                        << "\n\nSettings:\n" << settings << "\nFull diagnostic snapshot and logs are in the attached ZIP.";
                    summary = details.str();
                }
                text.pop_back();
                text += ",\"stereo_capture\":" + images.diagnostics + '}';
                std::ofstream report(s.directory / L"CheekyFoveatedDLSS-diagnostics.json", std::ios::binary);
                report << text; report.close();
                if (!report) throw std::runtime_error("Could not write diagnostics JSON");
                const auto zip = create_runtime_support_bundle(s.directory, text, settings, summary, s.host, std::move(images.files));
                { std::lock_guard lock(s.mutex);
                    s.report_zip = zip; s.report_summary = summary;
                    s.message = "Support ZIP ready. Review the files, describe the problem on GitHub and attach the ZIP.";
                }
                s.report_open.fetch_or(s.report_then.exchange(0U));
                s.report_busy = false;
            }
            if (const auto action = s.report_open.exchange(0U)) {
                std::filesystem::path zip; std::string summary;
                { std::lock_guard lock(s.mutex); zip = s.report_zip; summary = s.report_summary; }
                if (!zip.empty()) {
                    bool ok = true;
                    if (action & 2U) {
                        const auto url = support_issue_url(zip, summary, s.host);
                        ok = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
                    }
                    if (action & 1U) {
                        const auto args = L"/select,\"" + zip.wstring() + L"\"";
                        ok = (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL)) > 32) && ok;
                    }
                    if (!ok) { std::lock_guard lock(s.mutex); s.message = "ZIP created, but browser or Explorer could not open. Use the displayed ZIP path."; }
                }
            }
        } catch (const std::exception& error) {
            s.report_busy = false; s.report_then = 0U;
            std::lock_guard lock(s.mutex); s.message = std::string("Save/report failed: ") + error.what(); log_error(s.message.c_str());
        } catch (...) { s.report_busy = false; s.report_then = 0U; log_error("Runtime persistence/report worker failed"); }
    }
}
void request_save(State& s) { s.save_requested = true; SetEvent(s.save_event); }

const char* fg_type_name(unsigned method) {
    return method == cheeky_fg_dlss ? "DLSS-G" : cheeky_fg_dlss_vectors(method) ? "DLSS Vectors" : "Optiflow + Depth";
}

// Sets the effective fallback every check and rewrites the saved choices like
// a menu edit whenever they hold a game-only value: at the transition, and
// again after a reset or an edited ini brings one back (commands map their
// transaction too). The note goes out once per fallback. A late attach
// (unknown) likely missed a DLSS game's calls, so it keeps the ini. A DLSS
// module loading after not_used restores the options, not the saved values.
void update_game_inputs(State& s) {
    const auto now = GetTickCount64();
    if (now < s.next_game_input_check) return;
    s.next_game_input_check = now + 250;
    if (s.started && !s.dlss_loaded_before_hooks && !s.dlss_module_seen && !s.game_dlss_apis)
        s.dlss_module_seen = game_dlss_module_loaded();
    if (s.host == CheekyRuntimeHost::native_vr) return;
    const std::string_view state = game_dlss_state(s);
    const bool absent = state == "not_used" || state == "unknown";
    if (state == "not_used") s.not_used_seen = true;
    else if (!absent && s.not_used_seen && !s.dlss_return_noted) {
        s.dlss_return_noted = true;
        s.game_input_notes.push_back("Game DLSS loaded: DLSS-G options available again");
        trace_event("%s", s.game_input_notes.back().c_str());
    }
    s.resolution = state == "active" ? game_resolution() : GameResolution{};
    // Either direction must hold for 5 s, so a loading screen cannot flip FG.
    const bool mismatch = s.resolution.known && !s.resolution.match;
    if (mismatch == s.resolution_mismatch) s.resolution_since = 0;
    else if (!s.resolution_since) s.resolution_since = now;
    else if (now - s.resolution_since >= 5000) { s.resolution_mismatch = mismatch; s.resolution_since = 0; }
    const bool fg = absent || s.resolution_mismatch, nr = absent;
    set_game_input_fallback(fg, nr);
    if (!fg) s.fg_noted = false;
    if (!nr) s.nr_noted = false;
    s.fg_fallback = fg; s.nr_fallback = nr;
    s.game_inputs_session_only = state == "unknown";
    const auto saved = configured_settings();
    const auto switched = without_game_inputs(saved, fg, nr);
    std::string needs;
    unsigned count{};
    for (const auto method : {saved.fg.center_method, saved.fg.peripheral_method}) {
        if (!fg || !cheeky_fg_needs_game(method) || needs.find(fg_type_name(method)) != std::string::npos) continue;
        needs += (needs.empty() ? "" : " and ") + std::string(fg_type_name(method)); ++count;
    }
    const bool nr_switch = switched.nr_processing_order != saved.nr_processing_order;
    if (needs.empty() && !nr_switch) return;
    const bool note_fg = !needs.empty() && !s.fg_noted, note_nr = nr_switch && !s.nr_noted;
    s.fg_noted = s.fg_noted || !needs.empty(); s.nr_noted = s.nr_noted || nr_switch;
    if (s.game_inputs_session_only) {
        const char* reason = ": game DLSS was loaded before Cheeky attached";
        if (note_fg) s.game_input_notes.push_back(std::string("Using Optiflow this session") + reason);
        if (note_nr) s.game_input_notes.push_back(std::string("Applying DLSS-NR at Headset output this session") + reason);
        if (note_fg || note_nr) trace_event("%s", s.game_input_notes.back().c_str());
        return;
    }
    if (note_fg) {
        const auto& r = s.resolution;
        s.game_input_notes.push_back(absent ? "Switched Frame Gen to Optiflow: " + needs + (count > 1 ? " need" : " needs") + " game DLSS" :
            "Switched Frame Gen to Optiflow: game render resolution " + std::to_string(r.game_width) + 'x' + std::to_string(r.game_height) +
            " differs from OpenXR eye resolution " + std::to_string(r.eye_width) + 'x' + std::to_string(r.eye_height));
        trace_event("%s", s.game_input_notes.back().c_str());
    }
    if (note_nr) {
        s.game_input_notes.push_back("Switched DLSS-NR to Headset output: game DLSS not detected");
        trace_event("%s", s.game_input_notes.back().c_str());
    }
    if (!note_fg && !note_nr) trace_event("Game input fallback: switched a restored game-only choice again");
    update_settings(switched); ++s.revision; request_save(s);
}
bool configure_graphics(State& s, std::uint32_t renderer, void* device, void* queue) {
    const auto previous_renderer = s.renderer;
    s.renderer = renderer;
    if (renderer > 2) {
        s.graphics_ready = false;
        s.memory.attach(renderer,nullptr,nullptr);
        s.message = "Unsupported renderer; processing paused";
        return false;
    }
    if (!device) {
        s.graphics_ready = false;
        s.memory.attach(renderer,nullptr,nullptr);
        s.observed_device = nullptr; s.observed_queue = nullptr;
        s.message = "Waiting for a graphics device";
        reset_gaze_foveation();
        return false;
    }
    if (previous_renderer == renderer && s.observed_device == device && s.observed_queue == queue && s.graphics_ready) return true;
    if (renderer == 1 && !initialize_native_observer(static_cast<ID3D12Device*>(device), static_cast<ID3D12CommandQueue*>(queue))) {
        s.graphics_ready = false;
        s.memory.attach(renderer,nullptr,nullptr);
        s.message = "D3D12 submission observer unavailable; processing paused";
        return false;
    }
    s.observed_device = device; s.observed_queue = queue; s.graphics_ready = true;
    s.memory.attach(renderer,device,queue);
    s.logged_memory_sample=0;s.next_memory_log=0;
    s.fg_memory={};s.next_fg_memory_sample=0;
    s.message = "Ready. Enable DLSS in the game; complete future evaluations can be adopted after injection. Check diagnostics if processing is waiting.";
    return true;
}
}
void trace_event(const char* format, ...) noexcept {
    if (!format) return;
    cheeky::startup::PreserveError error;
    auto& s = state(); std::lock_guard lock(s.log_mutex);
    if (s.log == INVALID_HANDLE_VALUE) return;
    char message[3072]{};
    va_list args; va_start(args, format); vsnprintf_s(message, sizeof(message), _TRUNCATE, format, args); va_end(args);
    SYSTEMTIME now; GetLocalTime(&now); char line[3328]{};
    const auto n = snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u [P%lu T%lu] %s\r\n", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, GetCurrentProcessId(), GetCurrentThreadId(), message);
    if (n > 0) { DWORD written; WriteFile(s.log, line, static_cast<DWORD>((std::min)(static_cast<std::size_t>(n), sizeof(line)-1)), &written, nullptr); }
}
void close_trace_log() noexcept {} // The runtime and log stay resident until process exit.
void log_message(int level, const char* message) noexcept { trace_event("[%d] %s", level, message ? message : ""); }
void log_info(const char* message) noexcept { log_message(3, message); }
void log_warning(const char* message) noexcept { log_message(2, message); }
void log_error(const char* message) noexcept { log_message(1, message); }
}

using namespace cheeky::foveated_dlss;
namespace {
void log_runtime_startup(const char* message) noexcept {
    trace_event("%s", message);
    // The first lock wait precedes opening the runtime log. The standalone
    // host already has a log, so keep that wait visible there as well.
    cheeky::startup::host_log(message);
}
}
static std::string companion_request(const std::string& request);
extern "C" __declspec(dllexport) bool CheekyRuntime_Start(const CheekyRuntimeStart* input) {
    try {
        if (!input || input->size != sizeof(*input) || input->abi != cheeky_runtime_abi ||
            !input->config_directory || !*input->config_directory || !input->attachment) return false;
        *input->attachment = 0;
        if (input->renderer > 2) return false;
        switch (input->host) {
        case CheekyRuntimeHost::uevr:
        case CheekyRuntimeHost::standalone:
        case CheekyRuntimeHost::native_vr:
        case CheekyRuntimeHost::openxr_layer:
            break;
        default:
            return false;
        }
        auto& s = state();
        cheeky::startup::Step waiting(log_runtime_startup,"runtime_start_lock");
        std::lock_guard lock(s.mutex);
        waiting.end();
        if (adapter_attached) { log_warning("Duplicate Cheeky host attachment rejected"); return false; }
        if (s.failed) return false;
        if (s.started && (s.host != input->host || s.directory != std::filesystem::path(input->config_directory))) {
            log_warning("Resident runtime cannot change host or configuration directory; restart the game");
            return false;
        }
        s.game_renderer = input->device ? input->renderer : UINT32_MAX;
        if (!s.started) {
            set_processing_allowed(false);
            s.host = input->host;
            set_native_vr_mode(s.host == CheekyRuntimeHost::native_vr);
            s.directory = input->config_directory;
            std::filesystem::create_directories(s.directory);
            s.config = s.directory / L"CheekyFoveatedDLSS.ini";
            // Companion hosts keep NGX data with the per-user game settings.
            if (s.host != CheekyRuntimeHost::standalone) set_nr_data_directory(s.directory.c_str());
            { std::lock_guard log_lock(s.log_mutex);
              s.log = CreateFileW((s.directory / runtime_log_filename(s.host)).c_str(), FILE_APPEND_DATA,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr); }
            HMODULE resident{};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(&CheekyRuntime_Start), &resident)) return false;
            trace_event("Cheeky " CHEEKY_VERSION " %s initializing; runtime remains resident until game exit", host_label(s.host));
            cheeky::startup::identity(log_runtime_startup,"runtime",resident);
            if (GetModuleHandleW(L"CheekyFoveatedDLSS.addon64") || !(s.owner = claim_processing_owner())) {
                s.message = "Another Cheeky integration is loaded. Keep one Cheeky integration and restart the game.";
                s.failed = true; log_error(s.message.c_str()); return false;
            }
            Settings settings;
            if (std::filesystem::exists(s.config)) {
                std::string error;
                if (!read_settings_file(s.config, settings, error)) {
                    s.message = error + "; fix or rename CheekyFoveatedDLSS.ini and restart";
                    s.failed = true; log_error(s.message.c_str()); return false;
                }
                if (s.host != CheekyRuntimeHost::uevr) drop_hidden_settings(settings);
            }
            update_settings(settings); s.revision = 1;
            set_eye_calibration_learning(settings.eye_calibration_learned_method,
                settings.eye_calibration_learned_signature, settings.eye_calibration_learned_sessions);
            s.save_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!s.save_event) { s.failed = true; s.message = "Could not create persistence event"; return false; }
            HANDLE worker = CreateThread(nullptr, 0, persistence_worker, nullptr, 0, nullptr);
            if (!worker) { s.failed = true; s.message = "Could not create persistence worker"; return false; }
            CloseHandle(worker);
            enable_openvr_late_recovery(s.host != CheekyRuntimeHost::uevr);
            // A DLSS feature may already exist when hooks arrive; its create call is then missed.
            s.dlss_loaded_before_hooks = game_dlss_module_loaded();
            if (!cheeky::startup::status(log_runtime_startup,"runtime_interception","success",[] { return start_interception(); })) {
                s.failed = true; s.message = "NGX interception initialization failed"; return false; }
            s.started = true;
        }
        cheeky::startup::status(log_runtime_startup,"runtime_configure_graphics","ready",[&] {
            return configure_graphics(s, input->renderer, input->device, input->queue); });
        active_attachment = ++s.attachment_sequence;
        *input->attachment = s.attachment_sequence;
        adapter_attached = true;
        if(s.host == CheekyRuntimeHost::uevr)fg_uevr_mode_attached();
        allow_afw_stereo_projection(s.host == CheekyRuntimeHost::uevr);
        { cheeky::startup::Step calibration(log_runtime_startup,"runtime_eye_calibration_enable");
          eye_calibration_enable(marker_calibration_wanted(configured_settings()), true); calibration.end(); }
        s.cadence.reset();
        set_processing_allowed(s.graphics_ready);
        request_save(s);
        static bool companion_started{};
        if (s.host != CheekyRuntimeHost::standalone && !companion_started) {
            std::array<wchar_t, 32768> executable{};
            GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size() - 1));
            companion_started = cheeky::companion::start_server({companion_request, trace_event, executable.data(), s.directory, s.host == CheekyRuntimeHost::uevr});
        }
        log_runtime_startup("STARTUP milestone=runtime_start_complete");
        return true;
    } catch (...) { set_processing_allowed(false); return false; }
}
extern "C" __declspec(dllexport) bool CheekyUEVR_Start(const CheekyUEVRStart* input) {
    if (!input || input->size != sizeof(*input) || input->abi != cheeky_uevr_abi) return false;
    CheekyRuntimeStart generic;
    generic.config_directory = input->config_directory; generic.renderer = input->renderer;
    generic.device = input->device; generic.queue = input->queue; generic.attachment = input->attachment;
    generic.host = CheekyRuntimeHost::uevr;
    return CheekyRuntime_Start(&generic);
}
extern "C" __declspec(dllexport) void CheekyRuntime_Detach(std::uint64_t attachment) {
    if (!attachment || active_attachment.load(std::memory_order_acquire) != attachment) return;
    adapter_attached.store(false, std::memory_order_release);
    if(state().host == CheekyRuntimeHost::uevr)fg_uevr_mode_detached();
    allow_afw_stereo_projection(false);
    eye_calibration_suspend();
    system_load().stop();
    set_processing_allowed(false);
}
extern "C" __declspec(dllexport) void CheekyUEVR_Detach(std::uint64_t attachment) { CheekyRuntime_Detach(attachment); }
extern "C" __declspec(dllexport) bool CheekyUEVR_AttachOpenVR(std::uint64_t attachment, void* compositor) {
    try {
        if (!attachment || !adapter_attached.load() || attachment != active_attachment.load()) return false;
        auto& s = state(); std::lock_guard lock(s.mutex);
        if (s.host != CheekyRuntimeHost::uevr || !adapter_attached.load() || attachment != active_attachment.load()) return false;
        return attach_openvr_compositor(compositor);
    } catch (...) { return false; }
}
extern "C" __declspec(dllexport) bool CheekyUEVR_PublishStereo(std::uint64_t attachment, const CheekyUEVRStereoProjection* input) {
    try {
        if (!input || input->size != sizeof(*input) || input->abi != 1) return false;
        auto& s = state(); std::lock_guard lock(s.mutex);
        if (!attachment || !adapter_attached.load() || attachment != active_attachment.load() || s.host != CheekyRuntimeHost::uevr) return false;
        publish_afw_stereo_projection(input->matrices, input->output_width, input->output_height,
            input->active == 1 && s.graphics_ready && s.renderer == 1);
        return true;
    } catch (...) { return false; }
}
extern "C" __declspec(dllexport) bool CheekyUEVR_PublishRenderingMode(std::uint64_t attachment, std::uint32_t mode) {
    try {
        auto& s = state(); std::lock_guard lock(s.mutex);
        if (!attachment || !adapter_attached.load() || attachment != active_attachment.load() || s.host != CheekyRuntimeHost::uevr) return false;
        const auto effective_mode=s.graphics_ready && s.renderer == 1 ? mode : UINT32_MAX;
        publish_afw_rendering_mode(effective_mode);
        fg_uevr_mode_published(effective_mode);
        return true;
    } catch (...) { return false; }
}
// The GPU time of the game's DLSS-SR calls, and of DLSS 5 inside them.
static void overlay_passes(CheekyPerformanceOverlayLoadV1& out) {
    const auto settings = configured_settings();
    const auto d11 = diagnostic_snapshot(DiagnosticApi::d3d11), d12 = diagnostic_snapshot(DiagnosticApi::d3d12);
    const bool on12 = d12.evaluate_calls > d11.evaluate_calls;
    const auto& d = on12 ? d12 : d11;
    out.sr_calls = d11.evaluate_calls + d12.evaluate_calls;
    out.sr_foveated = settings.enabled ? 1U : 0U;
    out.sr_focus_ms = settings.enabled ? d.foveated_dlss_gpu_ms : d.native_dlss_gpu_ms;
    if (settings.enabled && settings.peripheral_dlaa_enabled)
        out.sr_periphery_ms = !on12 && d.d3d11_execution_path == D3D11ExecutionPath::dx11_direct && d3d11_peripheral_dlaa_total_gpu_ms() > 0
            ? d3d11_peripheral_dlaa_total_gpu_ms() : d.peripheral_dlaa_gpu_ms;
    out.sr_periphery_view_ms = d.native_peripheral_dlss_gpu_ms;
    if (!settings.nr_enabled || settings.nr_processing_order == NrProcessingOrder::universal) return;
    out.nr_foveated = settings.nr_foveated ? 1U : 0U;
    out.nr_ms = settings.nr_processing_order == NrProcessingOrder::before_upscaling
        ? (settings.nr_foveated ? d.before_foveated_nr_gpu_ms : d.before_full_nr_gpu_ms)
        : (settings.nr_foveated ? d.foveated_dlss_nr_gpu_ms : d.full_dlss_nr_gpu_ms);
}
// A companion shows the overlay's numbers on the desktop as long as it keeps asking for them.
static std::atomic<std::uint64_t> performance_watched_at{};
static struct { std::mutex mutex; std::string json; std::uint64_t at{}; } performance_numbers;
extern "C" __declspec(dllexport) void __cdecl CheekyPerformance_PublishV1(const char* json, std::size_t length) noexcept {
    try {
        if (!json || length < 2 || length > 65536) return;
        std::lock_guard lock(performance_numbers.mutex);
        performance_numbers.json.assign(json, length); performance_numbers.at = GetTickCount64();
    } catch (...) {}
}
extern "C" __declspec(dllexport) bool __cdecl CheekyFovCrop_GetPreviewV1(cheeky::fov_crop::PreviewV1* out) noexcept {
    if (!out || out->size != sizeof(*out)) return false;
    out->settings = configured_settings().fov_crop;
    return true;
}

extern "C" __declspec(dllexport) bool __cdecl CheekyPerformanceOverlay_GetOptionsV1(CheekyPerformanceOverlayOptionsV1* out) noexcept {
    if (!out || out->abi != 1 || out->size < performance_overlay_first_options_size) return false;
    const auto settings = configured_settings();
    if (const auto at = performance_watched_at.load(); out->size >= sizeof(*out)) out->watched = at && GetTickCount64() - at < 4000;
    out->mode = settings.performance_overlay;
    out->degrees = settings.performance_overlay_size; out->height = settings.performance_overlay_height; out->side = settings.performance_overlay_side;
    return true;
}
extern "C" __declspec(dllexport) bool __cdecl CheekyPerformanceOverlay_GetLoadV1(CheekyPerformanceOverlayLoadV1* out) noexcept {
    if (!out || out->abi != 1 || out->size < performance_overlay_first_load_size) return false;
    try {
        auto& s = state();
        const auto load = system_load().latest();
        CheekyPerformanceOverlayLoadV1 now; now.size = out->size;
        now.cpu_valid = load.valid; now.gpu_valid = load.valid && load.gpu_valid;
        now.cpu_total = load.cpu_total; now.cpu_busiest_core = load.cpu_busiest_core; now.gpu_busy = load.gpu_busy;
        now.gpu_3d = load.gpu_3d; now.gpu_graphics = load.gpu_graphics; now.gpu_compute = load.gpu_compute;
        now.gpu_flow = load.gpu_flow; now.gpu_encode = load.gpu_encode; now.gpu_copy = load.gpu_copy;
        now.gpu_game_3d = load.gpu_game_3d; now.gpu_game_graphics = load.gpu_game_graphics;
        now.vram_total_used = load.vram_used;
        std::lock_guard lock(s.mutex);
        if (s.memory.local.valid) { now.vram_used = s.memory.local.usage; now.vram_budget = s.memory.local.budget; }
        now.vram_capacity = s.memory.dedicated_capacity;
        overlay_passes(now);
        std::memcpy(out, &now, (std::min<std::size_t>)(out->size, sizeof(now)));
        return true;
    } catch (...) { return false; }
}
static void runtime_tick(std::uint64_t attachment, std::uint32_t renderer, void* device, void* queue, bool openxr) {
    try {
        if (!adapter_attached.load() || attachment != active_attachment.load()) return;
        auto& s = state(); std::lock_guard lock(s.mutex);
        if (!attachment || !adapter_attached.load() || attachment != active_attachment.load()) return;
        configure_graphics(s, renderer, device, queue);
        if (!openxr && device && renderer <= 2) s.game_renderer = renderer;
        fg_set_uevr_queue(renderer == 1 ? static_cast<ID3D12CommandQueue*>(queue) : nullptr);
        if(!fg_requires_d3d12(current_settings()))retire_d3d11_fg_transport();
        if (!s.graphics_ready || renderer != 1) {
            const float empty[2][16]{};
            publish_afw_stereo_projection(empty, 0, 0, false);
        }
        eye_calibration_tick();
        static std::uint64_t saved_learning_revision{};
        const auto learning_revision = eye_calibration_learning_revision();
        if (learning_revision != saved_learning_revision) {
            saved_learning_revision = learning_revision; ++s.revision; request_save(s);
        }
        set_processing_allowed(s.started && s.graphics_ready);
        if (s.graphics_ready && !s.first_frame_tick) s.first_frame_tick = GetTickCount64();
        update_game_inputs(s);
        if (s.graphics_ready) {
            const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            const auto enabled = current_settings().enabled;
            const auto ms = s.cadence.sample(seconds, enabled);
            if (ms > 0) diagnostic_note_frame_rate(static_cast<float>(1000.0 / ms), enabled);
        } else s.cadence.reset();
        if (s.graphics_ready && renderer == 1) note_d3d12_present(nullptr);
        if(s.graphics_ready)s.memory.poll(GetTickCount64());
        if(s.graphics_ready&&s.memory.samples!=s.logged_memory_sample){
            s.logged_memory_sample=s.memory.samples;
            sample_fg_memory(s,GetTickCount64());
        }
        if(s.graphics_ready){system_load().set_adapter(s.memory.luid);system_load().ensure_started();}
        if(s.graphics_ready&&GetTickCount64()>=s.next_load_log){
            // Periodic load line so a support bundle shows whether slow stretches are CPU- or GPU-bound.
            s.next_load_log=GetTickCount64()+5000;
            const auto load=system_load().latest();
            if(load.valid){
                CheekyFgCadence fg_rates;fg_cadence(fg_rates);
                trace_event("SYSTEM load cpu_total=%.0f%% cpu_busiest_core=%.0f%% cpu_game=%.0f%% gpu=%.0f%% (%s) gpu_game=%.0f%% gpu_encode=%.0f%% gpu_valid=%u gpu_3d=%.0f%% gpu_graphics=%.0f%% gpu_compute=%.0f%% gpu_flow=%.0f%% vram_total_used_mb=%llu vram_used_mb=%llu vram_budget_mb=%llu game_fps=%.1f native_fps=%.1f generated_fps=%.1f cadence_valid=%u pdh_collect_ms=%.2f pdh_collect_max_ms=%.2f pi_server_vram_bytes=%llu pi_server_vram_valid=%u",
                    load.cpu_total,load.cpu_busiest_core,load.cpu_process,load.gpu_busy,load.gpu_engine,load.gpu_game,load.gpu_encode,unsigned(load.gpu_valid),
                    load.gpu_3d,load.gpu_graphics,load.gpu_compute,load.gpu_flow,load.vram_used>>20,
                    s.memory.local.usage>>20,s.memory.local.budget>>20,fg_rates.game_fps,fg_rates.native_fps,fg_rates.generated_fps,fg_rates.valid,
                    load.collect_ms,load.collect_max_ms,load.pi_server_vram,unsigned(load.pi_server_vram_valid));
            }
        }
        constexpr std::uint64_t memory_log_change=64ull<<20;
        const auto local_change=s.memory.local.usage>s.logged_local_usage?s.memory.local.usage-s.logged_local_usage:s.logged_local_usage-s.memory.local.usage;
        if(s.graphics_ready&&s.memory.samples&&(GetTickCount64()>=s.next_memory_log||local_change>=memory_log_change)){
            s.next_memory_log=GetTickCount64()+30000;s.logged_local_usage=s.memory.local.usage;
            const auto& m=s.memory;CheekyFgCadence fg_rates;fg_cadence(fg_rates);
            trace_event("GPU memory process tick=%llu node=%u fg_enabled=%u fg_active=%u queue_request=%u local_valid=%u local_usage=%llu local_budget=%llu local_headroom=%llu local_over=%llu local_peak=%llu local_over_samples=%llu nonlocal_valid=%u nonlocal_usage=%llu nonlocal_budget=%llu baseline_valid=%u baseline_fg=%u baseline_tick=%llu baseline_local=%llu game_fps=%.3f unique_fps=%.3f cadence_valid=%u present_fps=%.3f hr=0x%08lX/0x%08lX (bytes)",
                m.sampled_at,m.node,configured_settings().fg.enabled?1u:0u,fg_status().active,configured_settings().fg.queue_priority,
                m.local.valid?1u:0u,m.local.usage,m.local.budget,m.local.headroom,m.local.over_budget,m.local.peak,m.local.over_budget_samples,
                m.nonlocal.valid?1u:0u,m.nonlocal.usage,m.nonlocal.budget,m.baseline_valid?1u:0u,m.baseline_fg_enabled?1u:0u,
                m.baseline_at,m.baseline_local,fg_rates.game_fps,fg_rates.unique_fps,fg_rates.valid,s.cadence.average_ms>0?1000./s.cadence.average_ms:0.,
                static_cast<unsigned long>(m.local.result),static_cast<unsigned long>(m.nonlocal.result));
            trace_event("FG resource memory tick=%llu %s (allocation requirements; not residency)",
                m.sampled_at,fg_memory_json(s.fg_memory).c_str());
            const auto nr = dlss_nr_snapshot();
            trace_event("DLSS-NR memory textures=%llu model=%llu layer=%llu", nr.intermediate_vram_bytes, nr.model_vram_bytes,
                configured_settings().fg.enabled ? 0ull : fg_memory_bytes(s.fg_memory));
        }
        if (s.graphics_ready && renderer == 1 && GetTickCount64() >= s.next_timing_log) {
            s.next_timing_log = GetTickCount64() + 5000;
            const auto gpu = gpu_timing_status();
            trace_event("GPU timing recorded=%llu submitted=%llu completed=%llu valid=%llu discarded=%llu waiting_submit=%u waiting_gpu=%u failures=%llu hr=0x%08X queue_submissions=%llu",
                gpu.recorded, gpu.submitted, gpu.completed, gpu.published, gpu.discarded,
                gpu.waiting_submission, gpu.waiting_gpu, gpu.failures, gpu.last_error, native_observer_status().submissions);
        }
        static bool was_down{};
        const bool down = (GetAsyncKeyState(VK_MENU) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState(VK_OEM_2) & 0x8000);
        if (down && !was_down) {
            auto settings = configured_settings(); settings.enabled = !settings.enabled; update_settings(settings); ++s.revision; request_save(s);
        }
        was_down = down;
        static bool nr_was_down{};
        const bool nr_down = (GetAsyncKeyState(VK_MENU) & 0x8000) &&
            (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState(VK_OEM_PERIOD) & 0x8000);
        if (nr_down && !nr_was_down) {
            auto settings = configured_settings();
            settings.nr_enabled = !settings.nr_enabled;
            update_settings(settings);
            ++s.revision;
            request_save(s);
            trace_event("DLSS-NR hotkey Alt+Shift+> toggled enabled=%s",
                settings.nr_enabled ? "yes" : "no");
        }
        nr_was_down = nr_down;
        const bool overlay_down = renderer <= 1 && (GetAsyncKeyState('P') & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
            !(GetAsyncKeyState(VK_CONTROL) & 0x8000) && !(GetAsyncKeyState(VK_SHIFT) & 0x8000);
        if (overlay_down && !s.overlay_hotkey_down) {
            DWORD foreground_process{};
            GetWindowThreadProcessId(GetForegroundWindow(), &foreground_process);
            if (foreground_process == GetCurrentProcessId()) {
                auto settings = configured_settings();
                settings.performance_overlay = settings.performance_overlay < static_cast<std::uint32_t>(PerformanceOverlayMode::full)
                    ? settings.performance_overlay + 1 : 0;
                update_settings(settings);
                ++s.revision;
                request_save(s);
            }
        }
        s.overlay_hotkey_down = overlay_down;
    } catch (...) { set_processing_allowed(false); }
}
extern "C" __declspec(dllexport) void CheekyRuntime_Tick(std::uint64_t attachment, std::uint32_t renderer, void* device, void* queue) {
    runtime_tick(attachment, renderer, device, queue, false);
}
extern "C" __declspec(dllexport) void CheekyRuntime_OpenXRTick(std::uint64_t attachment, std::uint32_t renderer, void* device, void* queue) {
    runtime_tick(attachment, renderer, device, queue, true);
}
extern "C" __declspec(dllexport) void CheekyUEVR_Tick(std::uint64_t attachment, std::uint32_t renderer, void* device, void* queue) {
    CheekyRuntime_Tick(attachment, renderer, device, queue);
}
// Copies the snapshot's FG object, matching the standalone menu's Copy FG diagnostic JSON.
static bool copy_fg_diagnostics(const std::string& snapshot) {
    const auto start = snapshot.find(",\"fg\":{\"layer_present\"");
    if (start == std::string::npos) return false;
    const auto begin = start + 6;
    std::size_t end = begin; int depth{}; bool quoted{}, escaped{};
    for (; end < snapshot.size(); ++end) {
        const char c = snapshot[end];
        if (quoted) { if (escaped) escaped = false; else if (c == '\\') escaped = true; else if (c == '"') quoted = false; }
        else if (c == '"') quoted = true;
        else if (c == '{') ++depth;
        else if (c == '}' && --depth == 0) break;
    }
    if (end == snapshot.size() || !OpenClipboard(nullptr)) return false;
    bool copied{};
    EmptyClipboard();
    if (auto memory = GlobalAlloc(GMEM_MOVEABLE, end - begin + 2)) {
        if (auto* text = static_cast<char*>(GlobalLock(memory))) {
            memcpy(text, snapshot.data() + begin, end - begin + 1); text[end - begin + 1] = 0;
            GlobalUnlock(memory);
            copied = SetClipboardData(CF_TEXT, memory) != nullptr;
        }
        if (!copied) GlobalFree(memory);
    }
    CloseClipboard();
    return copied;
}
extern "C" __declspec(dllexport) bool CheekyRuntime_Command(std::uint64_t attachment, const char* command) {
    try {
        if (!command || strnlen_s(command, 8193) > 8192 || !adapter_attached.load() || attachment != active_attachment.load()) return false;
        auto& s = state(); std::lock_guard lock(s.mutex);
        if (!attachment || !adapter_attached.load() || attachment != active_attachment.load()) return false;
        std::istringstream in(command); std::string protocol, request, action;
        if (!std::getline(in, protocol) || protocol != "1" || !std::getline(in, request) || !std::getline(in, action)) return false;
        std::uint64_t id{};
        const auto parsed = std::from_chars(request.data(), request.data()+request.size(), id);
        if (parsed.ec != std::errc{} || parsed.ptr != request.data()+request.size()) return false;
        s.request = id;
        if (action == "get") return true;
        if (action == "donate") {
            s.donate_requested = true; SetEvent(s.save_event); return true;
        }
        if(action=="quad_assign"){
            uint64_t session{},source_id{},generation{};unsigned number{},role{};
            if(!(in>>session>>number>>role>>source_id>>generation)||!number||number>8||role>4)return false;
            in>>std::ws;if(!in.eof())return false;
            const bool ok=quad_view_assign(session,number,role,source_id,generation);
            s.message=ok?"Quad view assignment updated":"Role already assigned or view changed; refresh and retry";
            if(ok){auto settings=configured_settings();const auto quad=quad_view_snapshot();
                settings.quad_saved_roles={};settings.quad_saved_source_count=0;
                for(const auto& source:quad.sources)if(source.dlss_view&&source.number&&source.number<=8){
                    settings.quad_saved_roles[source.number-1]=source.manual_role;++settings.quad_saved_source_count;}
                update_settings(settings);++s.revision;request_save(s);}
            return ok;
        }
        if(action=="quad_recalibrate"){auto settings=configured_settings();settings.quad_saved_roles={};settings.quad_saved_source_count=0;
            update_settings(settings);quad_view_recalibrate();++s.revision;request_save(s);return true;}
        if (action == "mark_vram_baseline") {
            const bool marked=s.memory.mark_baseline(GetTickCount64(),configured_settings().fg.enabled);
            s.message=marked?"Process GPU memory baseline marked":"GPU memory query unavailable; baseline not marked";
            trace_event("GPU memory baseline marked=%u tick=%llu fg_enabled=%u local=%llu nonlocal=%llu (process bytes)",
                marked?1u:0u,s.memory.baseline_at,s.memory.baseline_fg_enabled?1u:0u,s.memory.baseline_local,s.memory.baseline_nonlocal);
            return marked;
        }
        if (action == "copy_fg_diagnostics") {
            const bool copied = copy_fg_diagnostics(snapshot_locked(s));
            s.message = copied ? "FG diagnostic JSON copied" : "Could not copy FG diagnostic JSON";
            return copied;
        }
        if (action == "calibration_enable" || action == "calibration_disable") {
            const bool on = action == "calibration_enable";
            eye_calibration_enable(on && marker_calibration_wanted(configured_settings()), on); return true;
        }
        if (action == "calibration_reset") { eye_calibration_reset_stats(); return true; }
        if (action == "calibration_forget") {
            set_eye_calibration_learning(0, 0, 0); eye_calibration_recalibrate();
            ++s.revision; request_save(s); return true;
        }
        if (action == "calibration_recalibrate") { eye_calibration_recalibrate(); return true; }
        if (action == "report" || action == "report_folder" || action == "report_issue") {
            if (s.report_busy.exchange(true)) return true;
            s.report_then = action == "report_issue" ? 3U : action == "report_folder" ? 1U : 0U; s.report_requested = true;
            SetEvent(s.save_event); s.message = "Capturing stereo diagnostics and preparing support ZIP (up to 5 seconds)"; return true;
        }
        if (action == "show_report" || action == "open_issue") {
            if (s.report_zip.empty()) { s.message = "Create a support ZIP first"; return false; }
            s.report_open.fetch_or(action == "show_report" ? 1U : 2U); SetEvent(s.save_event); return true;
        }
        if (action == "save") { request_save(s); return true; }
        if (action == "reset_nr") { reset_dlss_nr(); return true; }
        if (action == "retry_nr") { retry_dlss_nr(); return true; }
        auto settings = configured_settings();
        const bool nr_was_enabled = settings.nr_enabled;
        const bool was_markers = marker_calibration_wanted(settings);
        const bool was_manual = settings.manual_stereo_mapping;
        if (action == "defaults") {
            settings = Settings{};
        }
        else if (action.starts_with("defaults_")) {
            if (!reset_settings_group(settings, std::string_view(action).substr(9))) {
                s.message = "Unknown settings group"; return false;
            }
        }
        else if (action == "set") {
            std::string line; unsigned count{};
            while (std::getline(in, line)) {
                if (line.empty()) continue;
                const auto eq = line.find('=');
                if (line.starts_with("EyeCalibrationLearned")) {
                    s.message = "Learned calibration is read-only; use Reset learned calibration method"; return false;
                }
                if (eq == std::string::npos || !set_named_setting(settings, std::string_view(line).substr(0,eq), std::string_view(line).substr(eq+1))) {
                    s.message = "Rejected invalid settings transaction"; return false;
                }
                if (++count > 64) { s.message = "Too many settings"; return false; }
            }
            if (!count) return false;
        } else { s.message = "Unknown command"; return false; }
        // A reset or a stale menu value cannot bring back a choice the game cannot feed.
        if (!s.game_inputs_session_only) settings = without_game_inputs(settings, s.fg_fallback, s.nr_fallback);
        update_settings(settings);
        if (settings.nr_enabled && !nr_was_enabled) retry_dlss_nr();
        if (was_markers != marker_calibration_wanted(settings) || was_manual != settings.manual_stereo_mapping)
            eye_calibration_enable(marker_calibration_wanted(settings), true);
        ++s.revision; s.applied_request = id;
        s.message = "Settings applied"; request_save(s); return true;
    } catch (...) { return false; }
}
extern "C" __declspec(dllexport) bool CheekyUEVR_Command(std::uint64_t attachment, const char* command) {
    return CheekyRuntime_Command(attachment, command);
}
extern "C" __declspec(dllexport) bool CheekyRuntime_Snapshot(char* output, std::uint32_t capacity) {
    try {
        if (!output || !capacity) return false;
        output[0] = 0; auto& s = state(); std::lock_guard lock(s.mutex);
        const auto text = snapshot_locked(s);
        if (text.size() >= capacity) return false;
        memcpy(output, text.c_str(), text.size()+1); return true;
    } catch (...) { return false; }
}
static std::string watched_snapshot(State& s) { // With the performance overlay's numbers.
    performance_watched_at = GetTickCount64();
    std::string text, numbers;
    { std::lock_guard lock(s.mutex); text = snapshot_locked(s); }
    { std::lock_guard lock(performance_numbers.mutex); if (GetTickCount64() - performance_numbers.at < 3000) numbers = performance_numbers.json; }
    if (const auto end = text.rfind('}'); end != text.npos && !numbers.empty()) text.insert(end, ",\"performance_overlay\":" + numbers);
    return text;
}
extern "C" __declspec(dllexport) bool CheekyRuntime_Watch(char* output, std::uint32_t capacity) {
    try {
        if (!output || !capacity) return false;
        const auto text = watched_snapshot(state());
        if (text.size() >= capacity) { output[0] = 0; return false; }
        memcpy(output, text.c_str(), text.size() + 1);
        return true;
    } catch (...) { return false; }
}
// The companion pipe offers what the in-process hosts already have, nothing more.
static std::string companion_request(const std::string& request) {
    auto& s = state();
    try {
        if (request == "snapshot") { std::lock_guard lock(s.mutex); return "ok\n" + snapshot_locked(s); }
        if (request == "watch") return "ok\n" + watched_snapshot(s);
        const bool ok = CheekyRuntime_Command(active_attachment.load(), request.c_str());
        std::string shown = request.substr(0, 200);
        std::replace_if(shown.begin(), shown.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
        trace_event("COMPANION command ok=%u: %s", ok ? 1U : 0U, shown.c_str());
        std::lock_guard lock(s.mutex); return (ok ? "ok\n" : "failed\n") + s.message;
    } catch (...) { return "failed\nInternal error"; }
}
extern "C" __declspec(dllexport) bool CheekyUEVR_Snapshot(char* output, std::uint32_t capacity) {
    return CheekyRuntime_Snapshot(output, capacity);
}

static std::atomic<std::uint64_t> last_vulkan_game_frame{};

extern "C" __declspec(dllexport) void CheekyRuntime_VulkanFrame(void* device, void* queue) {
    if (device) last_vulkan_game_frame.store(GetTickCount64(), std::memory_order_relaxed);
    CheekyRuntime_Tick(active_attachment.load(), 2, device, queue);
}
extern "C" __declspec(dllexport) void CheekyRuntime_VulkanXRFrame(void* device,void* queue) {
    const auto last=last_vulkan_game_frame.load(std::memory_order_relaxed);
    if (!last || GetTickCount64()-last >= 1000)
        CheekyRuntime_OpenXRTick(active_attachment.load(),2,device,queue);
}
