#include "overlay.hpp"
#include "overlay_ui.hpp"
#include "settings_io.hpp"
#include "../shared/openxr_menu_shared11.hpp"
#include <imgui.h>
#include <imgui_internal.h>
#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <unordered_map>

using Microsoft::WRL::ComPtr;
using namespace cheeky::standalone;
using namespace cheeky::foveated_dlss;
extern "C" void __cdecl CheekyOpenXRMenuSetPointer(float, float, bool, bool) noexcept;
// GPU test runners can use a non-interactive window station with no global
// foreground HWND. Production retains GetForegroundWindow; only this binary
// supplies an explicit foreground state for reproducible input tests.
HWND test_foreground{};
bool test_f8_down{};
int test_extra_key{};
bool test_extra_down{};
bool test_mouse_down[5]{};
bool cheeky_overlay_test_mouse_down(unsigned button) { return test_mouse_down[button]; }
bool cheeky_overlay_test_key_down(int key) { return key == VK_F8 ? test_f8_down : key == test_extra_key && test_extra_down; }
bool cheeky_overlay_test_foreground(HWND window) { return window && window == test_foreground; }
std::unordered_map<std::string, ImVec2> control_positions;
namespace cheeky::standalone {
void overlay_test_control(const char* label) {
    const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    control_positions[label] = ImVec2((a.x+b.x)*.5F, (a.y+b.y)*.5F);
}
}
namespace {
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
void check(HRESULT value, const char* message) { require(SUCCEEDED(value), message); }

void test_shared_menu11() {
    ComPtr<ID3D11Device> producer, consumer;
    ComPtr<ID3D11DeviceContext> write, read;
    check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &producer, nullptr, &write), "Producer device");
    check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &consumer, nullptr, &read), "Consumer device");
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 16;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> source, staging;
    ComPtr<ID3D11RenderTargetView> rtv;
    check(producer->CreateTexture2D(&desc, nullptr, &source), "Source texture");
    check(producer->CreateRenderTargetView(source.Get(), nullptr, &rtv), "Source RTV");
    desc.BindFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check(consumer->CreateTexture2D(&desc, nullptr, &staging), "Consumer readback");
    cheeky::xr_menu::SharedTexture11 shared;
    check(shared.initialize(producer.Get(), consumer.Get(), source.Get()), "Cross-device sharing setup");
    for (unsigned pass = 0; pass < 2; ++pass) {
        const float color[]{float(pass), float(1 - pass), 0, 1};
        write->ClearRenderTargetView(rtv.Get(), color);
        HRESULT hr = S_FALSE;
        for (unsigned retry = 0; retry < 100 && hr == S_FALSE; ++retry) {
            hr = shared.publish(write.Get(), source.Get());
            if (hr == S_FALSE) Sleep(1);
        }
        require(hr == S_OK, "Shared frame publication");
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<IDXGIKeyedMutex> mutex;
        hr = S_FALSE;
        for (unsigned retry = 0; retry < 100 && hr == S_FALSE; ++retry) {
            hr = shared.acquire(&texture, &mutex);
            if (hr == S_FALSE) Sleep(1);
        }
        require(hr == S_OK, "Shared frame acquisition");
        require(shared.publish(write.Get(), source.Get()) == S_FALSE, "Producer must wait for consumer ownership");
        read->CopyResource(staging.Get(), texture.Get());
        check(mutex->ReleaseSync(0), "Return shared frame ownership");
        read->Flush();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        check(read->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Read shared pixels");
        const auto pixel = *static_cast<const unsigned*>(mapped.pData);
        read->Unmap(staging.Get(), 0);
        require(pixel == (pass ? 0xFF0000FFU : 0xFF00FF00U), "Cross-device menu pixel mismatch");
    }
    std::puts("PASS: D3D11 menu sharing between two devices, pixels and ownership");
}

// Exercise the real tab renderer with snapshots, including nested API/eye
// objects. This catches incorrect JSON-member selection and misleading status
// warnings without depending on a headset or a particular GPU timing sample.
void test_ui_diagnostics() {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    auto* context = ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(800, 900);
    unsigned char* pixels{}; int width{}, height{};
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    OverlayUiState state;
    InputState input;
    state.draft.center_mode = FoveationCenterMode::openxr_gaze;
    const OverlayRuntime runtime{};
    const OverlayRuntime* ui_runtime=&runtime;
    const char* render_api="D3D12";
    auto render = [&](const char* tab, bool expand_details = true) {
        if (context->TabBars.GetAliveCount()) {
            auto* bar = context->TabBars.GetByIndex(0);
            for (auto& item : bar->Tabs)
                if (std::strcmp(ImGui::TabBarGetTabName(bar, &item), tab) == 0) ImGui::TabBarQueueFocus(bar, &item);
        }
        bool open = true;
        ImGui::NewFrame();
        ImGui::Begin("Diagnostic capture");
        ImGui::LogToBuffer(expand_details ? 8 : 0);
        draw_overlay_ui(state, *ui_runtime, input, render_api, "Ready", open);
        const std::string text = context->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
        return text;
    };
    state.snapshot = R"({"gaze":{"layer":false,"views":2,"alignment":0}})";
    render("Stereo / Gaze"); render("Stereo / Gaze");
    auto text = render("Stereo / Gaze");
    auto* bar = context->TabBars.GetByIndex(0);
    require(std::strcmp(ImGui::TabBarGetTabName(bar, &bar->Tabs[0]), "General") == 0, "General should be the first tab");
    require(bar->Tabs.Size == 6, "Standalone tabs include Frame Gen");
    require(text.find("no active OpenXR layer") != text.npos, "Missing gaze adapter warning");
    text = render("Stereo / Gaze", false);
    require(text.find("Quad view assignment") == text.npos && text.find("Quad assignment mode") == text.npos &&
        text.find("Quad-view games") != text.npos, "Stereo sessions keep quad preferences collapsed below gaze controls");
    state.snapshot = R"({"gaze":{"layer":true,"abi":true,"views":4,"alignment":0},"quad_views":{"active":true,"status":"Verified","sources":[]}})";
    render("Stereo / Gaze"); text = render("Stereo / Gaze");
    require(text.find("Quad view assignment") != text.npos && text.find("Quad assignment mode") != text.npos &&
        text.find("Quad-view games") == text.npos && text.find("Reset gaze defaults") == text.npos,
        "Active quad views replace the stereo gaze page");
    state.snapshot = R"({"gaze":{"layer":false,"views":2,"alignment":0}})";
    text = render("Stereo / Gaze");
    require(text.find("manual fallback placement") != text.npos, "Missing stereo fallback warning");
    state.draft.fg.enabled = true;
    state.snapshot = R"({"fg":{"layer_present":false}})";
    render("Frame Gen (Experimental)"); text = render("Frame Gen (Experimental)");
    require(text.find("Enable Frame Generation") != text.npos &&
        text.find("Automatic FG multiplier") != text.npos &&
        text.find("DLSS-G preset") != text.npos &&
        text.find("Preset C") != text.npos &&
        text.find("OpenXR layer not loaded") != text.npos, "FG enable and missing presenter diagnostics");
    state.snapshot = R"({"fg":{"layer_present":true,"controls_supported":true,"compatible_session":false}})";
    require(render("Frame Gen (Experimental)").find("Waiting for a running D3D11 or D3D12 OpenXR stereo session") != text.npos,
        "FG does not report an incompatible session as generating");
    state.snapshot = R"({"fg":{"layer_present":true,"controls_supported":true,"compatible_session":true,
        "state":"Generating frames","generated_frames":17,"cadence":{"valid":true,"unique_fps":90,"submission_fps":120},
        "performance":{"supported":true,"gpu_valid":true,"total_ms":2.5,"total_last_ms":2.25},
        "overhead":{"supported":true,"guide_samples":4,"guide_ms":0.25,"guide_last_ms":0.25,"capture_samples":4,"capture_ms":0.125,
            "capture_last_ms":0.125,"publication_samples":0,"upload_samples":4,"upload_ms":0.5,"upload_last_ms":0.375}}})";
    text = render("Frame Gen (Experimental)");
    require(text.find("Generating frames") != text.npos && text.find("Total frames (native / generated / fallback): 0 / 17 / 0") != text.npos &&
        text.find("Unique FPS output: 90.0 FPS") != text.npos && text.find("Generation subtotal") != text.npos &&
        text.find("Repeated / total OpenXR submissions") == text.npos &&
        text.find("Capture subtotal") != text.npos && text.find("Presentation subtotal") != text.npos &&
        text.find("2.500 / 2.250") != text.npos && text.find("OpenXR uploads (per presentation)") != text.npos &&
        text.find("Waiting for GPU samples") != text.npos && text.find("Measured GPU stage sum") != text.npos &&
        text.find("3.375 / 3.000") == text.npos,
        "FG reports actual presented frames, unique cadence and every GPU stage with a total");
    require(text.find("CPU waits and pacing") != text.npos && text.find("Content age at OpenXR submission") != text.npos &&
        text.find("Reference values for comparing modes; not a measurement of added FG delay.") != text.npos &&
        text.find("No content-age samples yet.") != text.npos &&
        text.find("Frame matching") == text.npos && text.find("GPU workload and transport") == text.npos &&
        text.find("Copy FG diagnostic JSON") != text.npos && text.find("{\"layer_present\"") == text.npos,
        "FG diagnostics must use readable groups without dumping raw JSON");
    render_api="D3D11";
    text=render("Frame Gen (Experimental)");
    require(text.find("FG output destination")==text.npos,"DX11 FG omits the unavailable direct-XR experiment");
    state.draft.fg.center_method=1;state.draft.fg.peripheral_method=1;
    text=render("Frame Gen (Experimental)",false);
    require(text.find("Shader generation (center + periphery)")!=text.npos&&text.find("Color / guide preparation")==text.npos&&
        text.find("Show blue FG region border")!=text.npos,"Native D3D11 labels fused shader timings and leaves the border outside Advanced settings");
    state.draft.fg.center_method=7;state.draft.fg.peripheral_method=11;
    text=render("Frame Gen (Experimental)",false);
    require(text.find("RGB optical flow input")==text.npos&&text.find("Full-eye optical flow estimation")==text.npos&&
        text.find("Cache optical vector/confidence data")==text.npos&&
        text.find("Center optical flow validation")==text.npos&&text.find("Periphery optical flow validation")==text.npos&&
        text.find("Center optical flow preset")!=text.npos&&text.find("Periphery optical flow preset")!=text.npos,
        "Optical tuning remains visible with fixed RGB/cache/validation policy and no full-eye option");
    state.draft.fg.center_method=0;state.draft.fg.peripheral_method=1;
    text=render("Frame Gen (Experimental)",false);
    require(text.find("RGB optical flow input")==text.npos&&text.find("Center optical flow validation")==text.npos,
        "Optical input/validation controls are hidden for other vector sources");
    render_api="D3D12";
    state.draft.fg.enabled = false;
    state.draft.center_mode = FoveationCenterMode::fixed;
    state.snapshot = R"({"gaze":{"layer":false,"views":1,"alignment":0}})";
    require(render("Stereo / Gaze").find("manual fallback placement") == std::string::npos, "Flat games do not require stereo alignment");
    state.draft.center_mode = FoveationCenterMode::openxr_gaze;
    state.snapshot = R"({"gaze":{"layer":false,"views":2,"alignment":1}})";
    text = render("Stereo / Gaze");
    require(text.find("manual fallback placement") == text.npos, "Streamline alignment does not need eye tracking");
    state.snapshot = R"({"gaze":{"layer":true,"abi":false,"views":2,"alignment":0}})";
    require(render("Stereo / Gaze").find("update the OpenXR layer") != std::string::npos, "ABI mismatch warning");
    state.snapshot = R"({"gaze":{"layer":true,"abi":true,"views":2,"alignment":2,"status_flags":12}})";
    require(render("Stereo / Gaze").find("No valid eye-tracking signal") != std::string::npos, "Invalid gaze signal warning");
    state.snapshot = R"({"gaze":{"layer":true,"abi":true,"views":2,"alignment":2,"status_flags":108,"using_gaze":false,"ambiguous":true}})";
    require(render("Stereo / Gaze").find("Eye mapping is ambiguous") != std::string::npos, "Ambiguous eye mapping warning");
    state.snapshot = R"({"ready":true,"d3d12_lower_hook_active":true,"d3d12_hook_restart_required":true,
        "gaze":{"layer":true,"abi":true,"views":2,"alignment":3,"status_flags":108,"using_gaze":true},
        "frame":{"present_ms":10,"sr_enabled_ms":10,"sr_disabled_ms":12},
        "apis":[{"evaluations":0},{"evaluations":10,"state":"Active","native_ms":2,"foveated_ms":1.25,"nr_full_ms":3,
            "motion_width":2000,"motion_height":1600,"motion_space":"Output-resolution",
            "crop":{"input_width":500,"input_height":400},"input_width":1000,"input_height":800}],
        "nr_details":{"result":1,"output_width":2000,"output_height":1600,"processing_width":2000,"processing_height":1600,
            "region_width":1000,"region_height":800,"region_x":100,"region_y":200},
        "eye_calibration":{"enabled":true,"backend":"OpenVR","graphics_api":12,"status":"Ready, {mapped}","active_method":"Full crop search",
            "corrections":7,"applied":9,"gpu_samples":2,"gpu_us":12.5,"left_view":"18446744073709551614","right_view":"42"}})";
    text = render("Stereo / Gaze");
    require(text.find("fixed fallback") == text.npos && text.find("manual fallback placement") == text.npos, "Healthy tracking reported as fallback");
    require(text.find("Eye Tracking Ready: Yes") != text.npos, "Visible eye tracking readiness missing");
    require(text.find("Automatic eye calibration (this session)") == text.npos &&
        text.find("Mapping method") != text.npos &&
        text.find("Recalibrate now") != text.npos && text.find("Recalibration") != text.npos,
        "Calibration controls belong in Stereo / Gaze");
    require(text.find("Eye tracking details") == text.npos && text.find("Corrections applied") == text.npos, "Tracking details belong in Diagnostics");
    render("General"); text = render("General");
    require(text.find("FPS: 100.0 game present")!=text.npos,"Header keeps game-present FPS available while FG is off");
    require(text.find("Change menu key") != text.npos && text.find("DX11 -> DX12 transport") != text.npos &&
        text.find("Use lower DLSS hook (DX12)") != text.npos && text.find("Runtime ready") != text.npos &&
        text.find("DLSS hook change saved") != text.npos, "General controls and statuses missing");
    const auto general_snapshot = state.snapshot;
    for (const auto* status : {"Waiting for DLSS", "Not detected (game DLL)",
            "Cached runtime loaded; use not observed", "Active (NVIDIA cached runtime)"}) {
        state.snapshot = std::string("{\"nvidia_override_status\":\"") + status + "\"}";
        render("General"); text = render("General");
        require(text.find("NVIDIA DLSS override") != text.npos && text.find(status) != text.npos,
            "General must show observed NVIDIA override status");
    }
    state.snapshot = general_snapshot;

    render("DLSS-SR"); text = render("DLSS-SR");
    require(text.find("Use lower DLSS hook (DX12)") == text.npos, "Hook selector should live in General");
    require(text.find("Cosmetic only; no performance impact.") != text.npos, "SR roundness note missing");
    require(text.find("Full DLSS: 2.000 ms") != text.npos, "GPU timing from the second API object");
    require(text.find("Foveated FPS gain: +16.7 FPS (+20.0%)") != text.npos, "FPS gain must use the non-foveated FPS baseline");
    require(text.find("Frame-time change: -2.00 ms (-16.7%)") != text.npos, "Frame-time change must use the non-foveated frame time baseline");
    require(text.find("Foveated savings: 0.750 ms (37.5%)") != text.npos, "GPU savings must remain separate from FPS gain");
    require(text.find("DLSS input: 1000 x 800") != text.npos, "Nested crop dimensions leaked into input dimensions");
    require(text.find("Center input: 500 x 400 (25.0% of original) at 0,0") != text.npos, "Crop pixel percentage and origin missing");
    require(text.find("Peripheral DLSS: Enabled (auto MV conversion)") != text.npos, "Motion-vector compatibility status missing");
    require(text.find("Original peripheral DLSS") == text.npos,"Stereo must retain three DLSS timing rows");
    state.snapshot=R"({"quad_views":{"active":true},"apis":[{"evaluations":0},{"evaluations":10,"native_ms":2,"native_peripheral_ms":0.8,"foveated_ms":1.25,"peripheral_ms":0.5}]})";
    render("DLSS-SR");text=render("DLSS-SR");
    require(text.find("Original DLSS: 2.000 ms")!=text.npos&&text.find("Original peripheral DLSS: 0.800 ms")!=text.npos&&
        text.find("Foveated DLSS: 1.250 ms")!=text.npos&&text.find("Peripheral DLSS: 0.500 ms")!=text.npos,"Quad timing rows must use separate original/peripheral measurements");
    state.snapshot=general_snapshot;
    require(text.find("Full DLSS-NR call") == text.npos, "NR timings should not appear in SR");
    render("DLSS-NR"); text = render("DLSS-NR");
    require(text.find("Cosmetic only; no performance impact.") != text.npos, "NR roundness note missing");
    require(text.find("Full DLSS-NR call: 3.000 ms") != text.npos, "NR timings belong in NR");
    require(text.find("DLSS-NR region: 1000 x 800 (25.0% of original) at 100,200") != text.npos, "NR region comparison missing");
    require(text.find("Last NGX result: 0x00000001") != text.npos, "NR result missing");
    render("Diagnostics", false); text = render("Diagnostics", false);
    require(text.find("Eye tracking details") != text.npos && text.find("Eye calibration diagnostics") != text.npos, "Diagnostic groups missing");
    require(text.find("Corrections applied") == text.npos && text.find("Sample age") == text.npos, "Detailed diagnostics should start collapsed");
    require(text.find("10.00 ms (100.0 FPS)") != text.npos && text.find("D3D12: Active") != text.npos &&
        text.find("Ready, {mapped}") != text.npos && text.find("Frame generation") != text.npos,
        "Diagnostics summary reports frame time, SR, eye mapping and FG without opening groups");
    require(text.find("Performance overlay") < text.find("Summary") && text.find("Alt+P") != text.npos &&
        text.find("Summary") < text.find("Report an issue...") && text.find("Report an issue...") < text.find("Eye tracking details") &&
        text.find("Copy diagnostic snapshot") != text.npos, "Diagnostics leads with the overlay controls, then summary, support actions and detail groups");
    render("Diagnostics"); text = render("Diagnostics");
    require(text.find("Corrections applied: 7") != text.npos, "Calibration counters missing");
    require(text.find("Automatic eye calibration (this session)") == text.npos &&
        text.find("Recalibrate now") == text.npos, "Diagnostics must not contain calibration controls");
    require(text.find("Ready, {mapped}") != text.npos, "Quoted diagnostic braces parsed as structure");
    require(text.find("18446744073709551614") != text.npos, "Calibration view identity lost integer precision");
    const auto activity_snapshot = state.snapshot;
    state.snapshot = R"({"gaze":{"views":4,"registered_views":4,"receiving_views":2,"evaluated_views":2,"never_evaluated_views":2},
        "view_details_total":2,"view_details":[
            {"id":"18446744073709551614","generation":1,"activity":"Never evaluated","evaluation_calls":0,"last_evaluation_age_ms":null,"api":"Unknown","eye":"Unassigned","mapping":"Unassigned","region":"Unknown"},
            {"id":"42","generation":2,"activity":"Receiving calls","evaluation_calls":14922,"last_evaluation_age_ms":8,"api":"DX11","eye":"Left","mapping":"Calibrated","region":"Unknown","input_width":1756,"input_height":1648,"output_width":3024,"output_height":2836}]})";
    render("Diagnostics"); text = render("Diagnostics");
    require(text.find("Registered handles: 4") != text.npos && text.find("Receiving calls (last 2 seconds): 2") != text.npos &&
        text.find("Never evaluated: 2") != text.npos && text.find("Active stereo views") == text.npos,
        "Registered handles must be distinguished from evaluated views");
    require(text.find("18446744073709551614") != text.npos && text.find("Evaluation calls: 14922") != text.npos &&
        text.find("Input: 1756 x 1648 | Output: 3024 x 2836") != text.npos && text.find("Focus/periphery: Unknown") != text.npos,
        "Per-view activity must retain IDs, actual work, dimensions and unknown regions");
    state.snapshot = activity_snapshot;
    // Cover slower/equal modes and incomplete baselines without inventing a
    // percentage or confusing percentage FPS gain with frame-time savings.
    for (const auto& sample : {std::pair{
            R"({"frame":{"sr_disabled_ms":10,"sr_enabled_ms":12}})",
            "Foveated FPS gain: -16.7 FPS (-16.7%)"},
            {R"({"frame":{"sr_disabled_ms":10,"sr_enabled_ms":10}})", "Foveated FPS gain: +0.0 FPS (+0.0%)"},
            {R"({"frame":{"sr_disabled_ms":0,"sr_enabled_ms":10}})", "Foveated FPS gain: Not sampled yet"},
            {R"({"frame":{"sr_disabled_ms":10,"sr_enabled_ms":0}})", "Foveated FPS gain: Not sampled yet"},
            {R"({"frame":{}})", "Foveated FPS gain: Not sampled yet"}}) {
        state.snapshot = sample.first;
        render("DLSS-SR"); text = render("DLSS-SR");
        require(text.find(sample.second) != text.npos, "Incorrect SR on/off comparison for slower, equal or unsampled frames");
    }
    state.snapshot = R"({"apis":[{}, {"reconstruction_feature":13}]})";
    state.draft.rr_center_preset = 6; state.draft.rr_peripheral_preset = 4;
    state.draft.peripheral_dlaa_enabled = true;
    render("DLSS-SR"); text = render("DLSS-SR");
    require(text.find("Center RR preset") != text.npos && text.find("Peripheral RR preset") != text.npos,
        "Standalone preset menus did not switch to RR");
    require(text.find("Fix motion-vector blur") == text.npos, "RR exposed SR-only compatibility copies");
    state.snapshot = R"({"apis":[{}, {"reconstruction_feature":1}]})";
    render("DLSS-SR"); text = render("DLSS-SR");
    require(text.find("Center RR preset") == text.npos && text.find("Center preset") != text.npos,
        "Standalone preset menus did not return to SR");
    require(text.find("Fix motion-vector blur") != text.npos &&
        text.find("(Use if preset causes blurriness)") != text.npos, "Motion blur checkbox or usage note missing");
    state.draft.enabled = false;
    state.draft.nr_enabled = false;
    state.snapshot = R"({"gaze":{"layer":false,"views":2,"alignment":0}})";
    require(render("Stereo / Gaze").find("no active OpenXR layer") == std::string::npos, "Inactive features should not report tracking failure");
    state.draft.nr_enabled = true;
    require(render("Stereo / Gaze").find("no active OpenXR layer") != std::string::npos, "NR-only foveation still requires tracking warnings");
    state.draft.center_mode=FoveationCenterMode::fixed;state.draft.auto_stereo_alignment=true;
    state.draft.nr_processing_order=NrProcessingOrder::universal;
    state.snapshot=R"({"gaze":{"layer":true,"views":2,"alignment":0},"nr_details":{"universal":{"layer_reporting":true,"projection_alignment":true}}})";
    require(render("Stereo / Gaze").find("no usable projection or eye mapping")==std::string::npos,
        "Direct Universal alignment must not warn that missing DLSS eye mapping caused manual fallback");
    state.snapshot=R"({"gaze":{"layer":true,"views":2,"alignment":0},"nr_details":{"universal":{"layer_reporting":false,"projection_alignment":true}}})";
    require(render("Stereo / Gaze").find("no usable projection or eye mapping")!=std::string::npos,
        "Stale Universal alignment diagnostics cannot suppress the manual fallback warning");
    // Menus follow the runtime's shared game DLSS state; hidden settings keep their values.
    {
        const auto saved_draft=state.draft;const auto saved_snapshot=state.snapshot;
        state.draft.enabled=true;state.draft.fg.enabled=true;state.draft.fg.foveated=true;state.draft.fg.match_sr_region=true;
        state.draft.fg.center_method=0;state.draft.fg.peripheral_method=1;state.draft.nr_enabled=true;state.draft.nr_foveated=true;
        state.draft.nr_processing_order=NrProcessingOrder::before_upscaling;state.draft.auto_stereo_alignment=true;
        state.snapshot=R"({"game_dlss":{"state":"intercepted"},"gaze":{"layer":true,"views":2,"alignment":0}})";
        render("General");text=render("General");
        require(text.find("Game DLSS: hooked, waiting for a DLSS call")!=text.npos,"Header shows the intercepted game DLSS state");
        require(context->TabBars.GetByIndex(0)->Tabs.Size==6,"Intercepted game DLSS keeps the DLSS-SR tab");
        state.snapshot=R"({"game_dlss":{"state":"not_used"},"gaze":{"layer":true,"views":2,"alignment":0}})";
        render("General");render("General");text=render("General");
        require(text.find("Game DLSS: not detected - DLSS-SR, DLSS-G and game-input options are hidden")!=text.npos,"Header names the hidden options");
        require(context->TabBars.GetByIndex(0)->Tabs.Size==5,"DLSS-SR tab is hidden without game DLSS");
        // Until the runtime's one-time switch arrives, the menu says what runs instead.
        render("Frame Gen (Experimental)",false);text=render("Frame Gen (Experimental)",false);
        require(text.find("Using Optiflow: DLSS-G needs game DLSS")!=text.npos&&
            text.find("Using Optiflow: DLSS Vectors needs game DLSS")!=text.npos&&
            text.find("Frame Generation inactive")==text.npos&&text.find("Choose Optiflow")==text.npos&&
            text.find("DLSS-G preset")==text.npos&&text.find("Match DLSS-SR foveation region")!=text.npos&&
            text.find("Shared region width")!=text.npos&&text.find("Shared transition width")!=text.npos,
            "FG says a saved game-only method runs as Optiflow and keeps the shared region editable");
        require(text.find("FG center method")!=text.npos&&text.find("Center optical flow preset")!=text.npos&&
            text.find("Center optical flow vector grid")==text.npos&&text.find("FG periphery method")!=text.npos&&
            text.find("Periphery optical flow preset")!=text.npos&&text.find("Periphery optical flow vector grid")==text.npos&&
            state.draft.fg.center_method==cheeky_fg_dlss&&state.draft.fg.peripheral_method==cheeky_fg_dlss_vectors_simple,
            "FG draws the Optiflow controls it runs before the switch lands and leaves the saved methods alone");
        // Sharing needs FG on, Universal DLSS 5 (here the NR fallback) and NR motion estimation.
        require(text.find("Center optical flow is shared with DLSS-NR")!=text.npos,"Shared center flow is noted while it applies");
        render("DLSS-NR");text=render("DLSS-NR");
        require(text.find("Using FG optical flow")!=text.npos&&text.find("NR optical flow preset")==text.npos,
            "NR uses FG's flow while FG runs a fallback Optiflow center");
        state.draft.fg.enabled=false;
        render("Frame Gen (Experimental)",false);text=render("Frame Gen (Experimental)",false);
        require(text.find("Center optical flow is shared with DLSS-NR")==text.npos&&text.find("Center optical flow preset")!=text.npos,
            "With FG off the center flow is not shared, and FG keeps its flow settings");
        render("DLSS-NR");text=render("DLSS-NR");
        require(text.find("Frame Generation is off; DLSS-NR uses its own optical flow.")!=text.npos&&
            text.find("NR optical flow preset")!=text.npos&&text.find("NR optical flow vector grid")==text.npos,
            "With FG off NR shows its flow preset and hides the grid");
        state.draft.fg.enabled=true;state.draft.nr_universal.motion=2;
        render("Frame Gen (Experimental)",false);text=render("Frame Gen (Experimental)",false);
        require(text.find("Center optical flow is shared with DLSS-NR")==text.npos,"Zero NR vectors share no flow");
        state.draft.nr_universal.motion=0;state.draft.nr_enabled=false;
        render("Frame Gen (Experimental)",false);text=render("Frame Gen (Experimental)",false);
        require(text.find("Center optical flow is shared with DLSS-NR")==text.npos,"NR off shares no flow");
        state.draft.nr_enabled=true;
        render("DLSS-NR");text=render("DLSS-NR");
        require(text.find("Applied at: Headset output (Universal DLSS 5) - Game, before upscaling needs game DLSS")!=text.npos&&
            text.find("DLSS-NR inactive")==text.npos&&text.find("Apply at headset output")==text.npos&&
            text.find("Depth convention")==text.npos&&
            text.find("Motion scale X multiplier")==text.npos&&text.find("Use DLSS-SR size and shape")==text.npos,
            "NR hides game inputs and says it runs at the headset output");
        state.draft.fg.center_method=cheeky_fg_optical_flow;state.draft.fg.peripheral_method=cheeky_fg_optical_simple;
        render("Frame Gen (Experimental)",false);text=render("Frame Gen (Experimental)",false);
        require(text.find("Using Optiflow")==text.npos,"Switched FG methods need no note");
        state.draft.nr_processing_order=NrProcessingOrder::universal;state.draft.nr_universal.motion=1;
        render("DLSS-NR");text=render("DLSS-NR");
        require(text.find("Applied at: Headset output (Universal DLSS 5)")!=text.npos&&
            text.find("Inputs: optical flow motion vectors, flat depth.")!=text.npos&&text.find("Game DLSS depth")==text.npos,
            "Universal DLSS 5 describes its fallback inputs without game DLSS");
        render("Stereo / Gaze");text=render("Stereo / Gaze");
        require(text.find("Mapping method")==text.npos&&text.find("Automatic stereo alignment")!=text.npos&&
            text.find("Foveation center")!=text.npos,"Stereo / Gaze keeps gaze controls and hides DLSS eye mapping");
        render("Diagnostics");text=render("Diagnostics");
        require(text.find("Eye calibration diagnostics")==text.npos,"Calibration diagnostics are hidden without game DLSS");
        state.snapshot=R"({"game_dlss":{"state":"unknown","fg_fallback":true,"nr_fallback":true,"notes":[{"text":"Using Optiflow this session: game DLSS was loaded before Cheeky attached"},{"text":"Applying DLSS-NR at Headset output this session: game DLSS was loaded before Cheeky attached"}]}})";
        render("General");text=render("General");
        require(text.find("Game DLSS: not detected (attached late) - DLSS-SR, DLSS-G and game-input options are hidden")!=text.npos,
            "Late attachment is reported separately");
        require(text.find("Using Optiflow this session: game DLSS was loaded before Cheeky attached")!=text.npos&&
            text.find("Applying DLSS-NR at Headset output this session: game DLSS was loaded before Cheeky attached")!=text.npos,
            "A late attach reports its session-only fallback");
        // A game resolution the layer cannot pair hides only the game-data FG types.
        state.draft.fg.center_method=cheeky_fg_dlss;state.draft.nr_processing_order=NrProcessingOrder::after_upscaling;
        state.snapshot=R"({"game_dlss":{"state":"active","d3d12":true,"fg_fallback":true,"nr_fallback":false,"notes":[{"text":"Switched Frame Gen to Optiflow: game render resolution 1920x1080 differs from OpenXR eye resolution 2448x2448"}]},"apis":[{},{"creates":1}]})";
        render("General");render("General");text=render("General");
        require(text.find("game render resolution 1920x1080 differs from OpenXR eye resolution 2448x2448")!=text.npos&&
            context->TabBars.GetByIndex(0)->Tabs.Size==6,"A resolution mismatch keeps DLSS-SR and shows its note");
        render("Frame Gen (Experimental)",false);text=render("Frame Gen (Experimental)",false);
        require(text.find("Using Optiflow: DLSS-G needs game DLSS")!=text.npos&&text.find("DLSS-G preset")==text.npos&&
            text.find("Shared region width")==text.npos,"A resolution mismatch hides DLSS-G only");
        render("DLSS-NR");text=render("DLSS-NR");
        require(text.find("Applied at: Headset output")==text.npos,"A resolution mismatch does not move NR");
        state.snapshot=R"({"game_dlss":{"state":"active","d3d11":false,"d3d12":true}})";
        render("General");render("General");text=render("General");
        require(text.find("Game DLSS: active (D3D12)")!=text.npos&&context->TabBars.GetByIndex(0)->Tabs.Size==6,
            "Active game DLSS restores the DLSS-SR tab");
        // The runtime's switch reaches the menu as an ordinary settings revision:
        // the draft reloads it, and the menu never sends a method back.
        static Settings live;static unsigned sets;static std::string game;
        const OverlayRuntime fixture{1,
            [](std::uint64_t,const char* command){if(std::string_view(command).find("\nset\n")!=std::string_view::npos)++sets;return true;},
            [](char* output,std::uint32_t capacity){
                const auto text="{\"game_dlss\":"+game+",\"settings\":"+settings_json(live)+"}";
                return strcpy_s(output,capacity,text.c_str())==0;},"Test"};
        live=state.draft;live.fg.enabled=true;live.fg.foveated=true;live.fg.match_sr_region=true;
        live.fg.center_method=cheeky_fg_dlss;live.fg.peripheral_method=cheeky_fg_dlss_vectors_simple;
        live.nr_enabled=true;live.nr_processing_order=NrProcessingOrder::before_upscaling;
        game=R"({"state":"not_used","fg_fallback":true,"nr_fallback":true})";
        ui_runtime=&fixture;sets=0;
        state.next_snapshot=0;render("Frame Gen (Experimental)",false);
        state.next_snapshot=0;text=render("Frame Gen (Experimental)",false);
        require(state.draft.fg.center_method==cheeky_fg_dlss&&text.find("Center optical flow preset")!=text.npos&&
            text.find("Periphery optical flow preset")!=text.npos&&text.find("Using Optiflow: DLSS-G needs game DLSS")!=text.npos&&sets==0,
            "Before the switch lands the menu draws Optiflow from the reloaded draft and sends nothing");
        live.fg.center_method=cheeky_fg_optical_flow;live.fg.peripheral_method=cheeky_fg_optical_simple;
        live.nr_processing_order=NrProcessingOrder::universal;
        game=R"({"state":"not_used","fg_fallback":true,"nr_fallback":true,"notes":[{"text":"Switched Frame Gen to Optiflow: DLSS-G and DLSS Vectors need game DLSS"}]})";
        state.next_snapshot=0;render("Frame Gen (Experimental)",false);
        state.next_snapshot=0;text=render("Frame Gen (Experimental)",false);
        require(state.draft.fg.center_method==cheeky_fg_optical_flow&&state.draft.fg.peripheral_method==cheeky_fg_optical_simple&&
            state.draft.nr_processing_order==NrProcessingOrder::universal&&text.find("Using Optiflow")==text.npos&&
            text.find("Switched Frame Gen to Optiflow: DLSS-G and DLSS Vectors need game DLSS")!=text.npos&&
            text.find("Center optical flow preset")!=text.npos&&sets==0,
            "The draft reloads the runtime's switch, keeps only its note and echoes nothing");
        ui_runtime=&runtime;
        state.draft=saved_draft;state.snapshot=saved_snapshot;
        render("General");render("General");
    }
    // Physical polling must not release a VR trigger between controller events.
    input.window = reinterpret_cast<HWND>(1);
    input.enabled = true; input.open = true;
    test_foreground = input.window;
    io.AddMouseButtonEvent(0, true);
    ImGui::NewFrame(); ImGui::EndFrame();
    require(io.MouseDown[0], "Controller press was not applied");
    input.messages.push_back({WM_LBUTTONUP, 0, 0});
    process_overlay_input(input, 1U);
    ImGui::NewFrame(); ImGui::EndFrame();
    require(io.MouseDown[0], "Desktop input interrupted the controller drag");
    // A pending VR motion must survive, while a new Win32 fallback cursor and
    // mouse-up must not move/release the drag. Keyboard input still gets through.
    io.AddMousePosEvent(120, 100);
    const int desktop_begin = context->InputEventsQueue.Size;
    io.AddMousePosEvent(700, 700);
    io.AddMouseButtonEvent(0, false);
    io.AddKeyEvent(ImGuiKey_F2, true);
    discard_desktop_pointer_events(desktop_begin);
    ImGui::NewFrame(); ImGui::EndFrame();
    require(io.MouseDown[0] && io.MousePos.x == 120 && io.MousePos.y == 100,
        "Desktop fallback cursor displaced the controller drag");
    require(ImGui::IsKeyDown(ImGuiKey_F2), "Controller pointer arbitration swallowed keyboard input");
    io.AddMouseButtonEvent(0, false);
    ImGui::NewFrame(); ImGui::EndFrame();
    require(!io.MouseDown[0], "Controller release was not applied");
    test_foreground = nullptr;
    ImGui::DestroyContext(context);
    std::puts("PASS: overlay snapshot parsing, GPU diagnostics, calibration and gaze/alignment warnings");
}
unsigned snapshots{}, game_keys{}, game_button_down{}, game_button_up{};
unsigned game_pointer_messages{};
bool pointer_checkbox{};
ImVec2 pointer_checkbox_position{};
void pointer_checkbox_hook(ImGuiContext*, ImGuiContextHook*) {
    ImGui::SetNextWindowPos(ImVec2(650, 40));
    ImGui::SetNextWindowSize(ImVec2(140, 90));
    ImGui::Begin("Pointer fixture", nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove);
    ImGui::Checkbox("Toggle", &pointer_checkbox);
    const auto p = ImGui::GetItemRectMin();
    pointer_checkbox_position = ImVec2(p.x + 6, p.y + 6);
    ImGui::End();
}
Settings settings;
bool snapshot(char* output, std::uint32_t capacity) {
    ++snapshots;
    const auto text = "{\"message\":\"Overlay regression fixture\",\"settings\":" + settings_json(settings) + "}";
    return strcpy_s(output, capacity, text.c_str()) == 0;
}
unsigned setting_commands{};
bool command(std::uint64_t attachment, const char* text) {
    if (attachment != 1) return false;
    std::string_view request(text);
    const auto start = request.find("\nset\n");
    if (start == request.npos) return true;
    request.remove_prefix(start + 5);
    while (!request.empty()) {
        const auto end = request.find('\n');
        const auto line = request.substr(0, end);
        const auto equals = line.find('=');
        if (equals != line.npos) require(set_named_setting(settings, line.substr(0, equals), line.substr(equals+1)), "Runtime fixture rejected setting");
        if (end == request.npos) break;
        request.remove_prefix(end+1);
    }
    ++setting_commands;
    return true;
}
LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_POINTERDOWN || message == WM_POINTERUP || message == WM_POINTERUPDATE) ++game_pointer_messages;
    if (message == WM_KEYDOWN || message == WM_KEYUP) ++game_keys;
    if (message == WM_LBUTTONDOWN) ++game_button_down;
    if (message == WM_LBUTTONUP) ++game_button_up;
    return DefWindowProcW(window, message, wparam, lparam);
}
struct Window {
    HWND value{};
    RECT original_clip{};
    bool have_clip{};
    Window() {
        WNDCLASSW type{}; type.lpfnWndProc = window_proc; type.hInstance = GetModuleHandleW(nullptr); type.lpszClassName = L"CheekyOverlayTest";
        RegisterClassW(&type);
        value = CreateWindowExW(0, type.lpszClassName, L"Cheeky overlay GPU regression", WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, 820, 760, nullptr, nullptr, type.hInstance, nullptr);
        require(value != nullptr, "CreateWindow failed");
        ShowWindow(value, SW_SHOW);
        // The runner may supply STARTF_USESHOWWINDOW/SW_HIDE; the first
        // ShowWindow follows that startup request. The second honors ours.
        ShowWindow(value, SW_SHOWNORMAL);
        SetForegroundWindow(value); SetFocus(value);
        MSG message; while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
        test_foreground = value;
        have_clip = GetClipCursor(&original_clip) != FALSE;
    }
    ~Window() { overlay_shutdown(); if (have_clip) ClipCursor(&original_clip); if (value) DestroyWindow(value); }
};
struct Gpu {
    bool dx11{};
    DXGI_FORMAT format{};
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<IDXGISwapChain3> swapchain;
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11DeviceContext> context11;
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12InfoQueue> errors;
    std::uint64_t sequence{};
    Gpu(HWND window, bool use11, DXGI_FORMAT color) : dx11(use11), format(color) {
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory failed");
        check(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "WARP adapter unavailable");
        if (dx11) check(D3D11CreateDevice(warp.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device11, nullptr, &context11), "D3D11 WARP device failed");
        else {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
            check(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12)), "D3D12 WARP device failed");
            device12.As(&errors);
            D3D12_COMMAND_QUEUE_DESC desc{}; desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            check(device12->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "CreateCommandQueue failed");
            check(device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator failed");
            check(device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList failed");
            check(list->Close(), "Close failed");
            check(device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence failed");
        }
        create_chain(window);
    }
    void create_chain(HWND window) {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = 800; desc.Height = 720; desc.Format = format;
        desc.SampleDesc.Count = 1; desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
        desc.BufferCount = 2; desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> chain;
        check(factory->CreateSwapChainForHwnd(dx11 ? static_cast<IUnknown*>(device11.Get()) : static_cast<IUnknown*>(queue.Get()), window, &desc, nullptr, nullptr, &chain), "CreateSwapChain failed");
        check(chain.As(&swapchain), "SwapChain3 unavailable");
    }
    void begin() {
        check(allocator->Reset(), "Allocator reset failed");
        check(list->Reset(allocator.Get(), nullptr), "Command list reset failed");
    }
    void end() {
        check(list->Close(), "Command list close failed");
        ID3D12CommandList* commands = list.Get(); queue->ExecuteCommandLists(1, &commands);
        idle();
    }
    void idle() {
        if (dx11) { context11->Flush(); return; }
        check(queue->Signal(fence.Get(), ++sequence), "Fence signal failed");
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(event != nullptr, "Fence event failed");
        check(fence->SetEventOnCompletion(sequence, event), "SetEventOnCompletion failed");
        const auto result = WaitForSingleObject(event, 10000); CloseHandle(event);
        require(result == WAIT_OBJECT_0, "GPU fence timed out");
    }
    static D3D12_RESOURCE_BARRIER barrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER value{}; value.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        value.Transition.pResource = resource; value.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        value.Transition.StateBefore = before; value.Transition.StateAfter = after; return value;
    }
    void clear() {
        const float black[]{0, 0, 0, 1};
        if (dx11) {
            ComPtr<ID3D11Texture2D> buffer; ComPtr<ID3D11RenderTargetView> target;
            check(swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer)), "DX11 buffer failed");
            check(device11->CreateRenderTargetView(buffer.Get(), nullptr, &target), "DX11 RTV failed");
            context11->ClearRenderTargetView(target.Get(), black);
        } else {
            ComPtr<ID3D12Resource> buffer; ComPtr<ID3D12DescriptorHeap> heap;
            check(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer)), "DX12 buffer failed");
            D3D12_DESCRIPTOR_HEAP_DESC desc{}; desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; desc.NumDescriptors = 1;
            check(device12->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "DX12 RTV heap failed");
            const auto target = heap->GetCPUDescriptorHandleForHeapStart(); device12->CreateRenderTargetView(buffer.Get(), nullptr, target);
            begin(); auto transition = barrier(buffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
            list->ResourceBarrier(1, &transition); list->ClearRenderTargetView(target, black, 0, nullptr);
            std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter); list->ResourceBarrier(1, &transition); end();
        }
    }
    std::vector<unsigned char> pixels() {
        const auto stride = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8U : 4U;
        std::vector<unsigned char> result(800U * 720U * stride);
        if (dx11) {
            ComPtr<ID3D11Texture2D> buffer, staging;
            check(swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer)), "Readback buffer failed");
            D3D11_TEXTURE2D_DESC desc{}; buffer->GetDesc(&desc); desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ; desc.MiscFlags = 0;
            check(device11->CreateTexture2D(&desc, nullptr, &staging), "Readback texture failed");
            context11->CopyResource(staging.Get(), buffer.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{}; check(context11->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Readback map failed");
            for (UINT y = 0; y < 720; ++y) memcpy(result.data() + SIZE_T(y) * 800 * stride, static_cast<unsigned char*>(mapped.pData) + SIZE_T(y) * mapped.RowPitch, 800 * stride);
            context11->Unmap(staging.Get(), 0);
        } else {
            ComPtr<ID3D12Resource> buffer, staging;
            check(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer)), "Readback buffer failed");
            const auto texture_desc = buffer->GetDesc(); D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{}; UINT64 total{};
            device12->GetCopyableFootprints(&texture_desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
            D3D12_RESOURCE_DESC desc{}; desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = total; desc.Height = 1;
            desc.DepthOrArraySize = 1; desc.MipLevels = 1; desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_READBACK;
            check(device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&staging)), "Readback resource failed");
            begin(); auto transition = barrier(buffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE); list->ResourceBarrier(1, &transition);
            D3D12_TEXTURE_COPY_LOCATION source{}, target{}; source.pResource = buffer.Get(); source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            target.pResource = staging.Get(); target.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; target.PlacedFootprint = footprint;
            list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
            std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter); list->ResourceBarrier(1, &transition); end();
            unsigned char* mapped{}; check(staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Readback map failed");
            for (UINT y = 0; y < 720; ++y) memcpy(result.data() + SIZE_T(y) * 800 * stride, mapped + footprint.Offset + SIZE_T(y) * footprint.Footprint.RowPitch, 800 * stride);
            staging->Unmap(0, nullptr);
        }
        return result;
    }
    void verify_errors() {
        if (!errors) return;
        for (UINT64 i = 0; i < errors->GetNumStoredMessages(); ++i) {
            SIZE_T size{}; errors->GetMessage(i, nullptr, &size); std::vector<unsigned char> bytes(size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data()); errors->GetMessage(i, message, &size);
            if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR || message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                std::fprintf(stderr, "%s\n", message->pDescription); require(false, "D3D12 debug layer reported an error");
            }
        }
    }
};
struct PipelineProbe11 {
    ComPtr<ID3D11ShaderResourceView> backbuffer_srv;
    ComPtr<ID3D11RenderTargetView> other_target;
    ComPtr<ID3D11UnorderedAccessView> other_uav;
    ComPtr<ID3D11ComputeShader> compute;
    void bind(Gpu& gpu) {
        if (!gpu.dx11) return;
        ComPtr<ID3D11Texture2D> buffer, target, unordered;
        check(gpu.swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer)), "Pipeline probe backbuffer unavailable");
        check(gpu.device11->CreateShaderResourceView(buffer.Get(), nullptr, &backbuffer_srv), "Pipeline probe backbuffer SRV unavailable");
        D3D11_TEXTURE2D_DESC desc{}; desc.Width = desc.Height = 16; desc.MipLevels = desc.ArraySize = 1;
        desc.SampleDesc.Count = 1; desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        check(gpu.device11->CreateTexture2D(&desc, nullptr, &target), "Pipeline probe target failed");
        check(gpu.device11->CreateRenderTargetView(target.Get(), nullptr, &other_target), "Pipeline probe RTV failed");
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        check(gpu.device11->CreateTexture2D(&desc, nullptr, &unordered), "Pipeline probe unordered resource failed");
        check(gpu.device11->CreateUnorderedAccessView(unordered.Get(), nullptr, &other_uav), "Pipeline probe UAV failed");
        constexpr char shader[] = "[numthreads(1,1,1)] void main() {}";
        ComPtr<ID3DBlob> code;
        check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr), "Pipeline probe shader compilation failed");
        check(gpu.device11->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &compute), "Pipeline probe shader creation failed");
        auto* rtv = other_target.Get(); auto* uav = other_uav.Get(); const UINT keep_count = UINT(-1);
        gpu.context11->OMSetRenderTargetsAndUnorderedAccessViews(1, &rtv, nullptr, 1, 1, &uav, &keep_count);
        auto* srv = backbuffer_srv.Get(); gpu.context11->PSSetShaderResources(7, 1, &srv);
        gpu.context11->CSSetShader(compute.Get(), nullptr, 0);
    }
    void verify_and_clear(Gpu& gpu) {
        if (!gpu.dx11) return;
        ComPtr<ID3D11ShaderResourceView> srv; ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11UnorderedAccessView> uav; ComPtr<ID3D11ComputeShader> shader;
        gpu.context11->PSGetShaderResources(7, 1, &srv);
        gpu.context11->OMGetRenderTargets(1, &rtv, nullptr);
        gpu.context11->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 1, 1, &uav);
        gpu.context11->CSGetShader(&shader, nullptr, nullptr);
        require(srv.Get() == backbuffer_srv.Get(), "Overlay lost a conflicting game SRV outside slot zero");
        require(rtv.Get() == other_target.Get() && uav.Get() == other_uav.Get(), "Overlay lost game output-merger state");
        require(shader.Get() == compute.Get(), "Overlay did not restore the game compute shader");
        gpu.context11->ClearState();
        backbuffer_srv.Reset(); // A held view would correctly prevent resize.
    }
};
float red(const unsigned char* pixel, DXGI_FORMAT format) {
    if (format == DXGI_FORMAT_R10G10B10A2_UNORM) { std::uint32_t packed; memcpy(&packed, pixel, 4); return float(packed & 1023U) / 1023.0F; }
    if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        std::uint16_t half; memcpy(&half, pixel, 2); const auto exponent = (half >> 10) & 31; const auto mantissa = half & 1023;
        return exponent ? std::ldexp(1.0F + float(mantissa) / 1024.0F, int(exponent) - 15) : std::ldexp(float(mantissa), -24);
    }
    return float(pixel[0]) / 255.0F;
}
void toggle(HWND window, bool repeat = false) {
    SendMessageW(window, WM_KEYDOWN, VK_F8, repeat ? (LPARAM{1} << 30) | 1 : 1);
    if (!repeat) SendMessageW(window, WM_KEYUP, VK_F8, (LPARAM{1} << 31) | (LPARAM{1} << 30) | 1);
}
void capture(const std::string& path, const std::vector<unsigned char>& image) {
    if (path.empty()) return;
    BITMAPFILEHEADER file{}; file.bfType = 0x4d42; file.bfOffBits = sizeof(file) + sizeof(BITMAPINFOHEADER); file.bfSize = file.bfOffBits + static_cast<DWORD>(image.size());
    BITMAPINFOHEADER info{}; info.biSize = sizeof(info); info.biWidth = 800; info.biHeight = -720;
    info.biPlanes = 1; info.biBitCount = 32; info.biCompression = BI_RGB;
    auto bgra = image; for (std::size_t i = 0; i < bgra.size(); i += 4) std::swap(bgra[i], bgra[i+2]);
    std::ofstream out(path, std::ios::binary); out.write(reinterpret_cast<const char*>(&file), sizeof(file)); out.write(reinterpret_cast<const char*>(&info), sizeof(info)); out.write(reinterpret_cast<const char*>(bgra.data()), bgra.size());
    require(bool(out), "Screenshot write failed");
}
}

int run_vulkan_overlay_tests(bool layer=false);
int run_menu_tests(const char* pictures);
int main(int argc, char** argv) {
    if(argc>=2 && std::strcmp(argv[1],"--menu")==0)return run_menu_tests(argc>2?argv[2]:nullptr);
    if(argc==2 && std::strcmp(argv[1],"--vulkan-layer")==0)return run_vulkan_overlay_tests(true);
    if(argc==2 && std::strcmp(argv[1],"--vulkan")==0)return run_vulkan_overlay_tests();
    try {
        if (argc == 2 && std::strcmp(argv[1], "--ui") == 0) { test_ui_diagnostics(); return 0; }
        if (argc == 2 && std::strcmp(argv[1], "--shared11") == 0) { test_shared_menu11(); return 0; }
        bool dx11{}, hdr10{}, scrgb{}; std::string capture_path;
        for (int i = 1; i < argc; ++i) {
            const std::string arg(argv[i]); dx11 |= arg == "--dx11"; hdr10 |= arg == "--hdr10"; scrgb |= arg == "--scrgb";
            if (arg.starts_with("--capture=")) capture_path = arg.substr(10);
        }
        const auto format = hdr10 ? DXGI_FORMAT_R10G10B10A2_UNORM : scrgb ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
        Window window; Gpu gpu(window.value, dx11, format);
        const OverlayRuntime runtime{1, command, snapshot, "Test"};
        const auto space = hdr10 ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : scrgb ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        overlay_set_color_space(gpu.swapchain.Get(), space);
        gpu.clear(); const auto baseline = gpu.pixels();
        test_foreground = nullptr;
        overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime);
        require(std::string(overlay_status()).find("focus the game's") != std::string::npos,
            "Unfocused startup did not explain why the menu is unavailable");
        require(gpu.pixels() == baseline, "Unfocused startup modified the swap chain");
        test_foreground = window.value;
        ShowWindow(window.value, SW_HIDE);
        overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime);
        require(std::string(overlay_status()).find("window is hidden") != std::string::npos,
            "Hidden startup did not explain why the menu is unavailable");
        ShowWindow(window.value, SW_SHOW);
        if (!dx11) {
            overlay_present(gpu.swapchain.Get(), nullptr, runtime);
            require(std::string(overlay_status()).find("waiting") != std::string::npos, "Unknown queue was not refused");
            require(gpu.pixels() == baseline, "Unknown-queue path modified the swap chain");
        }
        overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime);
        require(std::string(overlay_status()).find("Menu ready") != std::string::npos,
            "Menu did not recover after restoring window visibility and focus");
        require(snapshots == 0, "Closed overlay should not poll diagnostic snapshots");
        require(gpu.pixels() == baseline, "Closed overlay modified the swap chain");
        RECT requested_clip{100, 100, 600, 500}, actual_clip{};
        const bool test_clip = ClipCursor(&requested_clip) && GetClipCursor(&actual_clip);
        SendMessageW(window.value, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(1, 1));
        toggle(window.value);
        require(game_button_down == 1 && game_button_up == 1, "Opening overlay left a held mouse button active in the game");
        SendMessageW(window.value, WM_LBUTTONUP, 0, MAKELPARAM(1, 1));
        require(game_button_up == 1, "Open overlay did not capture mouse button input");
        SendMessageW(window.value, WM_KEYDOWN, 'W', 1); SendMessageW(window.value, WM_KEYUP, 'W', LPARAM{1} << 31);
        require(game_keys == 0, "Open overlay did not suppress keyboard input");
        for (int i = 0; i < 4; ++i) {
            gpu.clear();
            PipelineProbe11 pipeline; if (i == 3) pipeline.bind(gpu);
            overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle();
            if (i == 3) pipeline.verify_and_clear(gpu);
        }
        require(snapshots > 0, "F8 did not open the overlay");
        const auto image = gpu.pixels(); require(image != baseline, "Overlay produced no pixels");
        if (!hdr10 && !scrgb) capture(capture_path, image);
        const auto stride = scrgb ? 8U : 4U; float peak{}; unsigned visible{};
        for (std::size_t offset = 0; offset < image.size(); offset += stride) { const float value = red(image.data() + offset, format); peak = (std::max)(peak, value); visible += value > .01F; }
        require(visible > 10000, "Overlay draw coverage is unexpectedly small");
        require(red(image.data() + image.size() - stride, format) == 0.0F, "Overlay changed pixels outside its window");
        require(hdr10 ? peak > .5F && peak < .65F : scrgb ? peak > 2.0F && peak < 3.0F : peak > .9F, "Overlay white does not match its target transfer function");
        // Pointer-capable games can deliver no legacy mouse-button messages.
        // Exercise an actual checkbox, and verify that the game sees no click.
        auto* imgui = ImGui::GetCurrentContext();
        require(imgui != nullptr, "Overlay ImGui context");
        ImGuiContextHook hook{};
        hook.Type = ImGuiContextHookType_EndFramePre;
        hook.Callback = pointer_checkbox_hook;
        const auto hook_id = ImGui::AddContextHook(imgui, &hook);
        const auto draw = [&] { gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle(); };
        draw(); draw();
        POINT pointer{static_cast<LONG>(pointer_checkbox_position.x), static_cast<LONG>(pointer_checkbox_position.y)};
        ClientToScreen(window.value, &pointer);
        const auto position = MAKELPARAM(pointer.x, pointer.y);
        const auto game_pointer_before = game_pointer_messages;
        const auto pointer_proc = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window.value, GWLP_WNDPROC));
        CallWindowProcW(pointer_proc, window.value, WM_POINTERUPDATE, MAKEWPARAM(1, POINTER_MESSAGE_FLAG_PRIMARY), position);
        draw();
        CallWindowProcW(pointer_proc, window.value, WM_POINTERDOWN, MAKEWPARAM(1, POINTER_MESSAGE_FLAG_PRIMARY | POINTER_MESSAGE_FLAG_FIRSTBUTTON | POINTER_MESSAGE_FLAG_INCONTACT), position);
        draw();
        CallWindowProcW(pointer_proc, window.value, WM_POINTERUP, MAKEWPARAM(1, POINTER_MESSAGE_FLAG_PRIMARY), position);
        draw();
        require(pointer_checkbox, "Pointer click must toggle the overlay checkbox");
        require(game_pointer_messages == game_pointer_before, "Menu pointer click leaked to game");
        // FH6 polls mouse buttons directly instead of delivering click messages.
        test_mouse_down[0] = true;
        require((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0, "Open menu leaked a polled mouse press to the game");
        draw(); draw();
        require(pointer_checkbox, "Checkbox changed before physical button release");
        test_mouse_down[0] = false;
        draw(); draw();
        require(!pointer_checkbox, "Physical mouse click without messages must toggle the menu checkbox once");
        // Drive the production XR entry point, not a synthetic Win32 click.
        wchar_t exe_path[32768]{};
        require(GetModuleFileNameW(nullptr, exe_path, 32768) != 0, "Test executable path");
        const auto layer_path = std::filesystem::path(exe_path).parent_path() / L"CheekyOpenXRLayer.dll";
        const auto layer = LoadLibraryW(layer_path.c_str());
        require(layer != nullptr, "Load matching OpenXR layer beside the overlay test executable");
        attach_input(window.value)->desktop_pointer_tick = 0;
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, false, true);
        draw(); draw();
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, true, true);
        draw(); draw();
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, false, true);
        draw(); draw();
        require(pointer_checkbox, "OpenXR pointer must toggle the real overlay checkbox");
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, true, true);
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, false, true);
        draw(); draw(); draw();
        require(!pointer_checkbox, "OpenXR press/release between Presents must not be lost");
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, true, true);
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, false, true);
        CheekyOpenXRMenuSetPointer(0, 0, false, true);
        for (unsigned i = 0; i < 6; ++i) draw();
        require(pointer_checkbox, "Motion after an XR release must not move the queued click off its checkbox");
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, true, true);
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, false, true);
        for (unsigned i = 0; i < 6; ++i) draw();
        require(!pointer_checkbox, "Queued click restores checkbox state");
        test_foreground = nullptr;
        SendMessageW(window.value, WM_KILLFOCUS, 0, 0);
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, true, true);
        draw(); draw();
        CheekyOpenXRMenuSetPointer(pointer_checkbox_position.x, pointer_checkbox_position.y, false, true);
        draw(); draw();
        require(pointer_checkbox, "Headset click must work without desktop focus");
        test_foreground = window.value;
        SendMessageW(window.value, WM_SETFOCUS, 0, 0);
        CheekyOpenXRMenuSetPointer(0, 0, false, false);
        draw(); draw();
        auto* raw_input = attach_input(window.value);
        queue_raw_motion(*raw_input, -100, 100);
        draw(); draw();
        require(std::abs(ImGui::GetIO().MousePos.x - (pointer_checkbox_position.x - 100)) < 1.F,
            "Raw mouse motion must move menu cursor independently of OS cursor");
        SendMessageW(window.value, WM_MOUSEMOVE, 0, MAKELPARAM(400, 300));
        draw(); draw();
        require(std::abs(ImGui::GetIO().MousePos.x - (pointer_checkbox_position.x - 100)) < 1.F,
            "Game cursor recenter must not reset raw menu pointer");
        queue_raw_motion(*raw_input, 100, -100);
        draw(); draw();
        test_mouse_down[0] = true; draw(); draw();
        test_mouse_down[0] = false; draw(); draw();
        require(!pointer_checkbox, "Raw pointer plus physical mouse click must toggle checkbox");
        // Host warps cursor in the same message batch as the click. The menu
        // pointer must own the position BEFORE ImGui processes that edge.
        SendMessageW(window.value, WM_MOUSEMOVE, 0, MAKELPARAM(400, 300));
        SendMessageW(window.value, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(400, 300));
        test_mouse_down[0] = true; draw(); draw();
        SendMessageW(window.value, WM_MOUSEMOVE, 0, MAKELPARAM(400, 300));
        SendMessageW(window.value, WM_LBUTTONUP, 0, MAKELPARAM(400, 300));
        test_mouse_down[0] = false; draw(); draw();
        require(pointer_checkbox, "Same-batch game cursor warp must not steal raw-pointer click");
        test_foreground = nullptr; test_mouse_down[0] = true;
        require((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0, "Unfocused menu suppressed the game's mouse polling");
        test_foreground = window.value; test_mouse_down[0] = false;
        const auto* draw_data = ImGui::GetDrawData();
        require(std::abs(draw_data->DisplaySize.x * draw_data->FramebufferScale.x - 800.0F) < .1F &&
            std::abs(draw_data->DisplaySize.y * draw_data->FramebufferScale.y - 720.0F) < .1F,
            "Menu viewport must match actual backbuffer, not window client size");
        require(ImGui::GetIO().MouseDrawCursor, "Menu cursor must remain visible at the hit-test position");
        ImGui::RemoveContextHook(imgui, hook_id);
        // Real menu -> real input queue -> command protocol -> settings snapshot.
        // Record item bounds only; do not directly set UI state or synthesize a
        // successful command. Include the game's warp in each mouse click batch.
        const auto click_control = [&](const char* label) {
            require(control_positions.contains(label), "Real menu control not rendered");
            const auto target = control_positions.at(label);
            const auto cursor = ImGui::GetIO().MousePos;
            queue_raw_motion(*raw_input, LONG(std::lround(target.x-cursor.x)), LONG(std::lround(target.y-cursor.y)));
            draw(); draw();
            SendMessageW(window.value, WM_MOUSEMOVE, 0, MAKELPARAM(400, 300));
            SendMessageW(window.value, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(400, 300));
            test_mouse_down[0] = true; draw(); draw();
            SendMessageW(window.value, WM_MOUSEMOVE, 0, MAKELPARAM(400, 300));
            SendMessageW(window.value, WM_LBUTTONUP, 0, MAKELPARAM(400, 300));
            test_mouse_down[0] = false; draw(); draw();
        };
        draw(); draw();
        const auto hook_before = settings.d3d12_lower_hook;
        const auto commands_before = setting_commands;
        click_control("D3D12LowerHook");
        require(settings.d3d12_lower_hook != hook_before && setting_commands > commands_before,
            "Actual General checkbox must send and apply runtime setting");
        click_control("DLSS-SR");
        const auto enabled_before = settings.enabled;
        click_control("Enabled");
        require(settings.enabled != enabled_before, "Actual DLSS-SR checkbox must change runtime setting");
        const auto enabled_after_mouse = settings.enabled;
        const auto xr_target = control_positions.at("Enabled");
        raw_input->desktop_pointer_tick = 0;
        CheekyOpenXRMenuSetPointer(xr_target.x, xr_target.y, false, true); draw(); draw();
        CheekyOpenXRMenuSetPointer(xr_target.x, xr_target.y, true, true); draw(); draw();
        CheekyOpenXRMenuSetPointer(xr_target.x, xr_target.y, false, true); draw(); draw();
        require(settings.enabled != enabled_after_mouse, "Actual controller click must change runtime setting");
        std::puts("PASS: real General/SR tabs and settings commands with warped mouse and XR pointer");
        auto* focus_input = attach_input(window.value);
        test_foreground = nullptr;
        SendMessageW(window.value, WM_KILLFOCUS, 0, 0);
        SendMessageW(window.value, WM_ACTIVATEAPP, FALSE, 0);
        require(focus_input->open && !focus_input->cursor_released,
            "Focus loss must keep the menu open and release cursor ownership");
        toggle(window.value);
        const auto keys_before_blur = game_keys;
        SendMessageW(window.value, WM_KEYDOWN, 'W', 1);
        SendMessageW(window.value, WM_KEYUP, 'W', LPARAM{1} << 31);
        require(game_keys == keys_before_blur + 2, "Unfocused menu captured desktop keyboard input");
        gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle();
        require(gpu.pixels() != baseline && focus_input->open,
            "Unfocused menu must keep rendering and ignore background F8");
        require(!focus_input->cursor_released, "Background rendering reclaimed the desktop cursor");
        test_foreground = window.value;
        SendMessageW(window.value, WM_SETFOCUS, 0, 0);
        SendMessageW(window.value, WM_ACTIVATEAPP, TRUE, 0);
        // Simulate the game restoring its own cursor confinement on activation.
        if (test_clip) ClipCursor(&actual_clip);
        toggle(window.value, true); gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle();
        require(gpu.pixels() != baseline, "F8 autorepeat incorrectly closed the overlay");
        toggle(window.value); gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle();
        require(gpu.pixels() == baseline, "F8 did not close the overlay");
        test_mouse_down[0] = true;
        require((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0, "Closed menu suppressed the game's mouse polling");
        test_mouse_down[0] = false;
        CallWindowProcW(pointer_proc, window.value, WM_POINTERDOWN, MAKEWPARAM(1, POINTER_MESSAGE_FLAG_PRIMARY | POINTER_MESSAGE_FLAG_FIRSTBUTTON), position);
        CallWindowProcW(pointer_proc, window.value, WM_POINTERUP, MAKEWPARAM(1, POINTER_MESSAGE_FLAG_PRIMARY), position);
        require(game_pointer_messages == game_pointer_before + 2, "Closed overlay must pass pointer clicks to game");
        const auto pump = [] {
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message); DispatchMessageW(&message);
            }
        };
        // No keyboard window message: simulate a game consuming F8 upstream.
        test_f8_down = true;
        overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime);
        pump();
        for (unsigned frame = 0; frame < 3; ++frame) {
            gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle(); pump();
        }
        require(gpu.pixels() != baseline, "Polled F8 must open the overlay without a key message and stay open while held");
        // A normal key message arriving after polling must not toggle again.
        SendMessageW(window.value, WM_KEYDOWN, VK_F8, 1);
        gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle();
        require(gpu.pixels() != baseline, "Polled and window F8 toggled the same press twice");
        test_f8_down = false;
        overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime);
        // Also check the opposite order: message first, polling second.
        test_f8_down = true;
        SendMessageW(window.value, WM_KEYDOWN, VK_F8, 1);
        gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle(); pump();
        gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle();
        require(gpu.pixels() == baseline, "Window and polled F8 reopened the menu on one press");
        test_f8_down = false;
        overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime);
        if (test_clip) { RECT restored{}; require(GetClipCursor(&restored) && EqualRect(&actual_clip, &restored), "Closing overlay did not restore cursor confinement"); }
        SendMessageW(window.value, WM_KEYDOWN, 'W', 1); SendMessageW(window.value, WM_KEYUP, 'W', LPARAM{1} << 31);
        require(game_keys == keys_before_blur + 4, "Closed overlay did not pass keyboard input through");
        // Rebinding must consume the captured press, persist the new key, and
        // leave the former key unable to toggle the menu.
        auto* input = attach_input(window.value);
        require(input != nullptr, "Menu input state unavailable for rebind test");
        const auto test_ini = std::filesystem::temp_directory_path() /
            (std::wstring(L"CheekyOverlayTests-") + std::to_wstring(GetCurrentProcessId()) + L".ini");
        input->config_path = test_ini.wstring();
        toggle(window.value);
        begin_menu_key_rebind(*input);
        SendMessageW(window.value, WM_KEYDOWN, VK_F9, 1);
        require(consume_menu_key_rebind(*input) == VK_F9, "Rebind did not capture F9");
        require(save_menu_key(*input, VK_F9), "Rebind did not save F9");
        SendMessageW(window.value, WM_KEYUP, VK_F9, LPARAM{1} << 31);
        require(GetPrivateProfileIntW(L"Overlay", L"MenuKey", 0, test_ini.c_str()) == VK_F9,
            "Rebind did not persist F9");
        toggle(window.value);
        gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle();
        require(gpu.pixels() != baseline, "Old F8 key toggled the rebound menu");
        test_extra_key = VK_F9; test_extra_down = true;
        overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); pump();
        gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle();
        require(gpu.pixels() == baseline, "Polled F9 did not close the rebound menu");
        test_extra_down = false;
        overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime);
        SendMessageW(window.value, WM_KEYDOWN, VK_F9, 1);
        SendMessageW(window.value, WM_KEYUP, VK_F9, LPARAM{1} << 31);
        gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle();
        require(gpu.pixels() != baseline, "F9 did not reopen the rebound menu");
        begin_menu_key_rebind(*input);
        SendMessageW(window.value, WM_KEYDOWN, VK_ESCAPE, 1);
        require(consume_menu_key_rebind(*input) == VK_ESCAPE && input->menu_key == VK_F9,
            "Escape did not cancel the key change");
        SendMessageW(window.value, WM_KEYUP, VK_ESCAPE, LPARAM{1} << 31);
        require(save_menu_key(*input, VK_F8), "Could not restore F8 after rebind test");
        require(GetPrivateProfileIntW(L"Overlay", L"MenuKey", 0, test_ini.c_str()) == VK_F8,
            "F8 reset did not persist");
        DeleteFileW(test_ini.c_str());
        toggle(window.value);
        gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle();
        require(gpu.pixels() == baseline, "Reset F8 did not close the menu");
        test_foreground = nullptr; toggle(window.value);
        gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime);
        require(gpu.pixels() == baseline, "Unfocused F8 opened the overlay");
        test_foreground = window.value;
        overlay_before_resize(gpu.swapchain.Get());
        check(gpu.swapchain->ResizeBuffers(2, 800, 720, format, 0), "Resize retained overlay backbuffer references");
        overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); toggle(window.value);
        for (int i = 0; i < 3; ++i) { gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle(); }
        require(gpu.pixels() != baseline, "Overlay failed to recreate after resize");
        // A game can release its old chain and create another on the same
        // HWND without ResizeBuffers. Host factory hooks must drop our refs.
        gpu.swapchain.Reset(); overlay_before_create(window.value);
        gpu.create_chain(window.value);
        overlay_set_color_space(gpu.swapchain.Get(), space);
        overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); toggle(window.value);
        for (int i = 0; i < 3; ++i) { gpu.clear(); overlay_present(gpu.swapchain.Get(), gpu.queue.Get(), runtime); gpu.idle(); }
        require(gpu.pixels() != baseline, "Overlay failed after same-HWND swap-chain replacement");
        overlay_shutdown(); gpu.verify_errors();
        std::printf("Overlay %s %s passed: F8, input capture, actual pixels, white %.3f, resize, GPU validation\n", dx11 ? "DX11" : "DX12", hdr10 ? "HDR10" : scrgb ? "scRGB" : "SDR", peak);
        return 0;
    } catch (const std::exception& error) { std::fprintf(stderr, "Overlay test failed: %s (%s)\n", error.what(), overlay_status()); return 1; }
}
