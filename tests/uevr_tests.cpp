#include "runtime_api.hpp"
#include "settings_io.hpp"
#include "../shared/performance_overlay.hpp"
#include "processing_owner.hpp"
#include "late_attach_tests.hpp"
#include "runtime_search.hpp"
#include "frame_cadence.hpp"
#include "gpu_memory.hpp"
#include "support_bundle.hpp"
#include "../shared/cheeky_fg_bridge.hpp"
#include "../shared/companion.hpp"
#include "../shared/cheeky_nr_universal.hpp"
#include "../shared/cheeky_fg_shader11.hpp"
#include "../shared/cheeky_xr_borders.hpp"
#include "mock_ngx_parameters.hpp"
#include "registry_scratch.hpp"
#include <uevr/API.h>
#include <d3d12.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <string>
#include <vector>
#include "../src/fg_source_lifecycle.hpp"
#include "reflex_override_tests.hpp"

using namespace cheeky::foveated_dlss;
using Microsoft::WRL::ComPtr;
namespace {
void require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
void check(HRESULT hr, const char* why) { require(SUCCEEDED(hr), why); }
std::wstring directory; // UEVR's own folder for the game.
constexpr char load_event[] = "cheeky.foveated_dlss.load.v2";
std::string received, loader_received;
unsigned present_registrations{}, reset_registrations{}, custom_registrations{};
UEVR_OnPresentCb present{};
UEVR_OnDeviceResetCb reset{};
UEVR_OnCustomEventCb custom{};
void* cached_compositor{};
bool openvr_active{};
bool hmd_active{true};
std::string rendering_mode{"3"};
void get_mod_value(const char* key, char* value, unsigned size) {
    if (std::string(key) == "VR_RenderingMethod") strncpy_s(value, size, rendering_mode.c_str(), _TRUNCATE);
}
bool is_hmd_active() { return hmd_active; }
unsigned hmd_extent() { return 256; }
void get_projection(UEVR_Eye eye, UEVR_Matrix4x4f* out) {
    *out = {};
    out->m[0][0] = out->m[1][1] = out->m[2][3] = 1.F; out->m[3][2] = 10.F;
    out->m[2][0] = eye == 0 ? .4F : -.2F;
}
bool is_openvr() { return openvr_active; }
UEVR_IVRCompositor get_compositor() { return reinterpret_cast<UEVR_IVRCompositor>(cached_compositor); }
bool add_present(UEVR_OnPresentCb f) { ++present_registrations; present = f; return true; }
bool add_reset(UEVR_OnDeviceResetCb f) { ++reset_registrations; reset = f; return true; }
bool add_custom(UEVR_OnCustomEventCb f) { ++custom_registrations; custom = f; return true; }
bool remove_callback(void* f) {
    if (f == reinterpret_cast<void*>(present)) present = nullptr;
    if (f == reinterpret_cast<void*>(reset)) reset = nullptr;
    if (f == reinterpret_cast<void*>(custom)) custom = nullptr;
    return true;
}
unsigned get_dir(wchar_t* out, unsigned capacity) {
    if (out && capacity > directory.size()) wcscpy_s(out, capacity, directory.c_str());
    return static_cast<unsigned>(directory.size());
}
void dispatch(const char* event, const char* data) {
    if (std::string(event) == "cheeky.foveated_dlss.snapshot.v1") received = data;
    if (std::string(event) == "cheeky.foveated_dlss.load_state.v1") loader_received = data;
}
void log(const char* format, ...) { va_list args; va_start(args, format); vprintf(format, args); va_end(args); puts(""); }
double field(const std::string& json, const std::string& name) {
    auto p = json.find('"' + name + "\":"); require(p != json.npos, "Missing JSON field");
    p += name.size() + 3; return std::stod(json.substr(p));
}
void command(const char* text) { custom("cheeky.foveated_dlss.command.v1", text); present(); }
std::string snapshot(CheekyUEVRSnapshotFn fn) {
    std::vector<char> text(cheeky_uevr_message_capacity);
    require(fn(text.data(), static_cast<unsigned>(text.size())), "Snapshot export failed"); return text.data();
}
void wait_gpu(ID3D12Device* device, ID3D12CommandQueue* queue) {
    ComPtr<ID3D12Fence> fence; check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "Fence");
    check(queue->Signal(fence.Get(), 1), "Signal");
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr); require(event != nullptr, "Fence event");
    check(fence->SetEventOnCompletion(1, event), "SetEventOnCompletion");
    auto result = WaitForSingleObject(event, 10000); CloseHandle(event); require(result == WAIT_OBJECT_0, "GPU timeout");
}
void settings_tests(const std::filesystem::path& root) {
    {
        Settings nr;
        require(nr.nr_universal.optical_preset==2&&nr.nr_universal.optical_percent==25&&nr.nr_universal.optical_grid==4,
            "Universal NR owns Fast/25%/4x4 defaults independently of FG");
        require(set_named_setting(nr,"NrUniversalMotion","2")&&nr.nr_universal.motion==2,
            "Universal NR accepts no-motion input");
        require(!set_named_setting(nr,"NrUniversalMotion","3"),"Universal NR rejects unknown motion input");
    }
    {
        Settings fg;
        require(fg.fg.dlssg_preset==3,"DLSS-G preset defaults to C");
        for(const auto preset:{"1","2","3"})require(set_named_setting(fg,"FgDlssgPreset",preset),"DLSS-G preset accepts A/B/C");
        for(const auto preset:{"0","4","-1","C","1.5"})require(!set_named_setting(fg,"FgDlssgPreset",preset)&&fg.fg.dlssg_preset==3,"Invalid DLSS-G presets preserve the selection");
        require(!fg.fg.automatic_multiplier&&set_named_setting(fg,"FgAutoMultiplier","true")&&fg.fg.automatic_multiplier&&
            !set_named_setting(fg,"FgAutoMultiplier","invalid"),"Auto FG is opt-in and validates boolean values");
        require(fg.fg.multiplier==2&&set_named_setting(fg,"FgMultiplier","3")&&fg.fg.multiplier==3&&
            set_named_setting(fg,"FgMultiplier","4")&&!set_named_setting(fg,"FgMultiplier","1")&&
            !set_named_setting(fg,"FgMultiplier","5")&&!set_named_setting(fg,"FgMultiplier","-1"),"FG multiplier validates 2x/3x/4x");
        require(!fg.fg.enabled && set_named_setting(fg,"FgEnabled","true") && fg.fg.enabled,
            "FG is opt-in and configurable");
        require(fg.fg.match_sr_region && !fg.fg.show_border &&
            fg.fg.width == fg.width && fg.fg.height == fg.height,
            "FG follows SR by default, uses matching manual dimensions, and hides debug border");
        require(set_named_setting(fg,"FgMatchSrRegion","false") && !fg.fg.match_sr_region &&
            set_named_setting(fg,"FgMatchSrRegion","true") && fg.fg.match_sr_region &&
            set_named_setting(fg,"FgShowBorder","true") && fg.fg.show_border &&
            set_named_setting(fg,"FgShowBorder","false") && !fg.fg.show_border &&
            !set_named_setting(fg,"FgShowBorder","invalid"),
            "FG match-SR and blue-border options parse independently");
        require(fg.fg.release_point == 3 && fg.fg.resolution_percent == 100 && fg.fg.peripheral_percent == 50 &&
            fg.fg.center_method == cheeky_fg_optical_flow && fg.fg.peripheral_method == cheeky_fg_optical_fast &&
            fg.fg.optical.center_preset == 1 && fg.fg.optical.center_percent == 50 &&
            fg.fg.optical.peripheral_preset == 2 && fg.fg.optical.peripheral_percent == 25,
            "FG starts with separately tuned center and peripheral optical flow");
        require(set_named_setting(fg,"FgWaitForCompletion","false")&&fg.fg.release_point==0&&set_named_setting(fg,"FgWaitForCompletion","true")&&
            fg.fg.release_point==2&&!set_named_setting(fg,"FgWaitForCompletion","invalid"),
            "Legacy completion checkbox still selects both policies and validates boolean values");
        require(set_named_setting(fg,"FgWidth","0.37") && set_named_setting(fg,"FgYOffset","-0.12") &&
            !set_named_setting(fg,"FgEnabled","invalid") && !set_named_setting(fg,"FgWidth","nan"),
            "FG settings validate types");
        require(set_named_setting(fg,"FgReleasePoint","1")&&fg.fg.release_point==1&&
            set_named_setting(fg,"FgReleasePoint","3")&&set_named_setting(fg,"FgReleasePoint","4")&&fg.fg.release_point==4&&
            set_named_setting(fg,"FgReleasePoint","5")&&fg.fg.release_point==5&&set_named_setting(fg,"FgReleasePoint","6")&&fg.fg.release_point==6&&set_named_setting(fg,"FgReleasePoint","7")&&fg.fg.release_point==7&&set_named_setting(fg,"FgReleasePoint","8")&&fg.fg.release_point==8&&!set_named_setting(fg,"FgReleasePoint","9")&&!set_named_setting(fg,"FgReleasePoint","-1"),"Release points validate");
        require(set_named_setting(fg,"FgReleasePoint","3"),"Select generated submission for persistence");
        for(const auto key:{"FgHooklessMode3","FgBackbufferFrameId","FgDepthBits","FgMotionBits","FgSubmitRepeats","FgGuideCaptureMode","FgCompactStorage",
                "FgColorCaptureMode","FgUploadMode","FgDirectPeripheralShading","FgDiagnosticMode",
                "D3D11D3D12SharedGuides","D3D11D3D12SingleBuffer","HookRescanOnModuleChange",
                "FgDedicatedPresentQueue","FgGpuWaitedPresent","FgPacingClock","FgCarryMissedTicks","FgPacingHeadroom"})
            require(set_named_setting(fg,key,"0")&&set_named_setting(fg,key,"invalid")&&
                setting_groups_json().find(std::string("\"")+key+"\"")==std::string::npos,"Retired FG options are accepted from older menus but not persisted");
        require(fg.fg.queue_priority==2&&set_named_setting(fg,"FgQueuePriority","0")&&fg.fg.queue_priority==2&&
            set_named_setting(fg,"FgQueuePriority","1")&&set_named_setting(fg,"FgQueuePriority","2")&&
            !set_named_setting(fg,"FgQueuePriority","3")&&!set_named_setting(fg,"FgQueuePriority","-1")&&fg.fg.queue_priority==2,
            "Shared is default, legacy NORMAL maps to shared, and optical HIGH remains selectable");
        require(fg.fg.latency_diagnostics==0,"Latency timeline defaults off");
        require(fg.fg.direct_xr_output==0,"Direct XR experiment defaults off");
        for(const auto key:{"FgLatencyDiagnostics","FgDirectXrOutput"})
            require(!set_named_setting(fg,key,"2")&&!set_named_setting(fg,key,"-1")&&set_named_setting(fg,key,"1"),"Transport dropdown bounds validate");
        require(set_named_setting(fg,"FgCenterMethod","1")&&set_named_setting(fg,"FgCenterMethod","2")&&
            set_named_setting(fg,"FgCenterMethod","3")&&!set_named_setting(fg,"FgCenterMethod","-1"),"Center FG validates shader methods");
        require(set_named_setting(fg,"FgCenterMethod","5")&&set_named_setting(fg,"FgPeripheralMethod","5")&&
            set_named_setting(fg,"FgOpticalCenterPreset","0")&&set_named_setting(fg,"FgOpticalPeripheralPreset","2")&&
            set_named_setting(fg,"FgOpticalCenterPercent","75")&&set_named_setting(fg,"FgOpticalPeripheralPercent","25")&&
            !set_named_setting(fg,"FgOpticalCenterPercent","0")&&!set_named_setting(fg,"FgOpticalPeripheralPreset","3"),
            "Independent optical flow controls accept valid presets/scales and reject malformed settings");
        for(unsigned method=1;method<=12;++method){
            require(set_named_setting(fg,"FgCenterMethod",std::to_string(method))&&set_named_setting(fg,"FgPeripheralMethod",std::to_string(method)),
                "Combined method IDs follow the menu order");
            require(cheeky_fg_shader_only(method,method,true),"Combined methods use the shader backend");
        }
        require(!set_named_setting(fg,"FgCenterMethod","13")&&!set_named_setting(fg,"FgPeripheralMethod","14"),"Unknown combined methods are rejected");
        require(set_named_setting(fg,"FgCenterMethod","5"),"Restore Optical Flow Simple Warping for the settings round trip");
        for(const auto retired:{"FgOpticalCenterCache","FgOpticalPeripheralCache","FgOpticalRgbInput","FgOpticalFullEye"})
            require(set_named_setting(fg,retired,"false")&&set_named_setting(fg,retired,"true"),"Retired optical options load harmlessly without changing fixed policy");
        require(fg.fg.optical.center_validation==1&&fg.fg.optical.peripheral_validation==1&&
            set_named_setting(fg,"FgOpticalCenterValidation","0")&&set_named_setting(fg,"FgOpticalPeripheralValidation","2")&&
            fg.fg.optical.center_validation==1&&fg.fg.optical.peripheral_validation==1,"Retired optical validation keys load harmlessly; image agreement stays fixed");
        std::string error;const auto path=root/"fg.ini";
        require(set_named_setting(fg,"FgResolutionPercent","75")&&set_named_setting(fg,"FgPeripheralPercent","25")&&
            set_named_setting(fg,"FgPeripheralMethod","0"),"FG quality and periphery controls parse");
        require(set_named_setting(fg,"FgDlssgPreset","2"),"Select non-default preset B for persistence coverage");
        require(write_settings_file(path,fg,error),"Save FG settings");
        Settings restored;
        require(read_settings_file(path,restored,error)&&restored.fg.optical.center_preset==0&&restored.fg.optical.peripheral_preset==2&&
            restored.fg.optical.center_percent==75&&restored.fg.optical.peripheral_percent==25&&restored.fg.center_method==5&&
            restored.fg.optical.center_validation==1&&restored.fg.optical.peripheral_validation==1,
            "Optical flow center method and independent controls survive profile round trip");
        require(read_settings_file(path,restored,error) && restored.fg.enabled && restored.fg.width==0.37f &&
            restored.fg.y==-0.12f&&restored.fg.resolution_percent==75&&restored.fg.peripheral_percent==25&&
            restored.fg.automatic_multiplier&&restored.fg.multiplier==4&&restored.fg.dlssg_preset==2&&restored.fg.center_method==5&&restored.fg.peripheral_method==0&&
            restored.fg.release_point==3&&restored.fg.latency_diagnostics==1&&restored.fg.queue_priority==2&&restored.fg.direct_xr_output==1,
            "FG settings survive restart");
        require(reset_settings_group(restored,"sr") && restored.fg.enabled&&restored.fg.dlssg_preset==2,"SR reset must preserve FG and its DLSS-G preset");
        require(reset_settings_group(restored,"fg") && !restored.fg.enabled&&restored.fg.release_point==3&&
            !restored.fg.automatic_multiplier && restored.fg.multiplier == 2 && restored.fg.dlssg_preset == 3 &&
            restored.fg.center_method == cheeky_fg_optical_flow && restored.fg.peripheral_method == cheeky_fg_optical_fast &&
            restored.fg.peripheral_percent == 50 && restored.fg.optical.center_percent == 50 &&
            restored.fg.optical.peripheral_percent == 25 && restored.fg.queue_priority == 2,
            "FG reset restores the tested preset and opt-out");
        {std::ofstream out(path);out<<"[CheekyFoveatedDLSS]\nWidth=0.4\n";}
        restored=fg;
        require(read_settings_file(path,restored,error) && !restored.fg.enabled&&restored.fg.release_point==3&&restored.fg.dlssg_preset==3,
            "Old profiles inherit the tested FG preset and default FG off");
        {std::ofstream out(path);out<<"[CheekyFoveatedDLSS]\nFgWaitForCompletion=1\n";}
        require(read_settings_file(path,restored,error)&&restored.fg.release_point==2,"Migrate old completion checkbox with fresh-only default");
        {std::ofstream out(path);out<<"[CheekyFoveatedDLSS]\nFgReleasePoint=1\nFgWaitForCompletion=1\n";}
        require(read_settings_file(path,restored,error)&&restored.fg.release_point==1,"Explicit release point overrides legacy key");
        {
            // The SteamVR runtime queue is automatic: the setting is gone and its
            // pacing-options slot is a retired zero.
            Settings steamvr;
            require(!set_named_setting(steamvr,"FgSteamVrRuntimeQueue","false"),"The retired SteamVR queue setting is not accepted");
            {std::ofstream out(path);out<<"[CheekyFoveatedDLSS]\nFgSteamVrRuntimeQueue=0\nFgPacingClock=2\nFgCarryMissedTicks=1\nFgPacingHeadroom=1\nWidth=0.4\n";}
            Settings loaded;
            require(read_settings_file(path,loaded,error) && loaded.width == .4f && write_settings_file(path,loaded,error),
                "Profiles with retired pacing settings still load and save");
            std::ifstream saved(path);
            const std::string contents{std::istreambuf_iterator<char>(saved), {}};
            for (const auto key : {"FgSteamVrRuntimeQueue", "FgPacingClock", "FgCarryMissedTicks", "FgPacingHeadroom"})
                require(contents.find(key) == contents.npos, "Saving an old profile drops retired pacing keys");
        }
        {
            // The old eye swap is read as Manual's right-first order and not written again.
            {std::ofstream out(path);out<<"[CheekyFoveatedDLSS]\nInvertStereoXOffset=1\nManualStereoMapping=0\nManualStereoRightFirst=0\n";}
            Settings migrated;
            require(read_settings_file(path,migrated,error) && migrated.manual_stereo_right_first && !migrated.manual_stereo_mapping,
                "InvertStereoXOffset=1 becomes right-first, wherever the newer key stands");
            require(serialize_settings(migrated).find("InvertStereoXOffset")==std::string::npos &&
                serialize_settings(migrated).find("ManualStereoRightFirst=1")!=std::string::npos,"The old swap is saved as right-first only");
            require(write_settings_file(path,migrated,error),"Write the migrated profile");
            Settings again;
            require(read_settings_file(path,again,error) && again.manual_stereo_right_first,"Right-first survives the rewrite");
            again.manual_stereo_right_first=false;
            require(write_settings_file(path,again,error) && read_settings_file(path,again,error) && !again.manual_stereo_right_first,
                "Once rewritten, right-first can be turned off");
            {std::ofstream out(path);out<<"[CheekyFoveatedDLSS]\nManualStereoRightFirst=1\nInvertStereoXOffset=0\n";}
            require(read_settings_file(path,again,error) && again.manual_stereo_right_first,"InvertStereoXOffset=0 leaves right-first alone");
            {std::ofstream out(path);out<<"[CheekyFoveatedDLSS]\nInvertStereoXOffset=maybe\n";}
            require(!read_settings_file(path,again,error),"A malformed old swap rejects the file");
            require(!set_named_setting(again,"InvertStereoXOffset","1"),"The old swap is no longer a setting");
        }
        fg.fg.width=5;fg.fg.height=-1;fg.fg.feather=3;
        update_settings(fg);
        require(current_settings().fg.enabled && current_settings().fg.width==1 && current_settings().fg.height==0.2f &&
            current_settings().fg.feather==0.3f,"Runtime clamps FG geometry");
        set_processing_allowed(false);
        require(!current_settings().fg.enabled && configured_settings().fg.enabled,"Detach pauses FG and preserves preference");
        set_processing_allowed(true);update_settings(Settings{});
    }
    Settings s; require(s.d3d12_lower_hook, "Lower hook is the default");
    require(!s.manual_stereo_mapping && !s.manual_stereo_right_first && !s.independent_openxr_gaze,
        "Gaze compatibility must be opt-in");
    for (const auto key : {"ManualStereoMapping", "ManualStereoRightFirst", "IndependentOpenXRGaze"})
        require(set_named_setting(s, key, "true"), "Parse gaze compatibility option");
    require(s.fix_motion_blur, "Motion blur compatibility is enabled by default");
    require(set_named_setting(s, "FixMotionBlur", "false") && !s.fix_motion_blur, "Disable motion blur fix");
    require(!set_named_setting(s, "FixMotionBlur", "invalid"), "Reject malformed motion blur setting");
    s.center_preset = s.peripheral_dlaa_preset = 10U;
    require(set_named_setting(s, "D3D12LowerHook", "false") && !s.d3d12_lower_hook, "Select higher hook");
    require(!set_named_setting(s, "D3D12LowerHook", "invalid"), "Reject invalid hook toggle");
    require(set_named_setting(s, "Width", "0.2"), "Parse setting");
    require(!set_named_setting(s, "Width", "nan"), "Reject NaN");
    require(!set_named_setting(s, "Width", "0.7trailing"), "Reject trailing garbage");
    require(!set_named_setting(s, "Enabled", "maybe"), "Reject bad bool");
    require(!set_named_setting(s, "CenterMode", "99"), "Reject enum");
    require(!set_named_setting(s, "GazeQuantizationPixels", "-1"), "Reject negative unsigned");
    s.height = s.nr_width = s.nr_height = .2F;
    s.enabled = false; s.nr_motion_scale_x_multiplier = -1.25f;
    require(set_named_setting(s, "NrStyle", "2"), "Parse Cinematic style");
    require(set_named_setting(s, "NrPasses", "3") && set_named_setting(s, "NrPass2SameAsPass1", "false") &&
        set_named_setting(s, "NrPass2Intensity", "0.5") && set_named_setting(s, "NrPass3Style", "1"),
        "Parse NR pass settings");
    {
        Settings p; p.nr_intensity = .8F; p.nr_style = 2U; p.nr_local_tone_strength = 1.5F;
        p.nr_preset = 2U;
        p.nr_extra_passes[0] = {true, 1U, .25F, .5F, 0.F};
        p.nr_extra_passes[1] = {false, 1U, .25F, .5F, 0.F};
        const auto same = nr_pass_settings(p, 1U), own = nr_pass_settings(p, 2U);
        require(same.nr_intensity == .8F && same.nr_style == 2U && same.nr_local_tone_strength == 1.5F &&
            own.nr_intensity == .25F && own.nr_style == 1U && own.nr_local_structure_strength == .5F &&
            own.nr_local_tone_strength == 0.F && own.nr_skin_structure_strength == p.nr_skin_structure_strength,
            "Later NR passes use pass 1's tuning unless they have their own");
        require(nr_pass_settings(p, 0U).nr_preset == 2U && same.nr_preset == 2U && own.nr_preset == 2U,
            "All NR passes must share the selected model preset, including passes with custom tuning");
    }
    require(set_named_setting(s, "AfwWarpMargin", "0.125"), "Parse the AFW margin");
    require(!set_named_setting(s, "AfwManualCoverage", "true") && !set_named_setting(s, "AfwAutomaticCoverage", "true"),
        "AFW coverage is no longer a choice");
    require(!Settings{}.eye_calibration_continuous, "Default calibration must stop after acquisition");
    require(set_named_setting(s, "EyeCalibrationMethod", "3") &&
        !set_named_setting(s, "EyeCalibrationMethod", "4"), "Validate calibration override enum");
    s.eye_calibration_learned_method = 2; s.eye_calibration_learned_sessions = 2;
    s.eye_calibration_learned_signature = 0xfedcba9876543210ULL;
    std::string error; const auto path = root / "roundtrip.ini";
    require(write_settings_file(path, s, error), "Write settings");
    Settings r; require(read_settings_file(path, r, error), "Read settings");
    require(!r.fix_motion_blur && r.center_preset == 10U && r.peripheral_dlaa_preset == 10U,
        "Preset J and a saved motion blur opt-out survive settings roundtrip");
    require(r.nr_passes == 3U && !r.nr_extra_passes[0].same_as_pass1 && r.nr_extra_passes[0].intensity == .5F &&
        r.nr_extra_passes[1].same_as_pass1 && r.nr_extra_passes[1].style == 1U,
        "NR pass settings survive settings roundtrip");
    require(r.manual_stereo_mapping && r.manual_stereo_right_first && r.independent_openxr_gaze,
        "Gaze opt-ins survive per-application settings roundtrip");
    auto reset_gaze = r;
    require(reset_settings_group(reset_gaze, "gaze") && !reset_gaze.manual_stereo_mapping &&
        !reset_gaze.manual_stereo_right_first && !reset_gaze.independent_openxr_gaze,
        "Gaze reset restores opt-outs");
    update_settings(r);
    require(!current_settings().fix_motion_blur && current_settings().center_preset == 10U &&
        current_settings().peripheral_dlaa_preset == 10U, "Runtime accepts J and a motion blur opt-out");
    auto reset_sr = r;
    require(reset_settings_group(reset_sr, "sr") && reset_sr.fix_motion_blur,
        "SR reset restores motion blur compatibility");
    require(serialize_settings(r) == serialize_settings(s), "Roundtrip all persisted fields");
    require(r.eye_calibration_method == EyeCalibrationMethod::full && r.eye_calibration_learned_method == 2 &&
        r.eye_calibration_learned_signature == 0xfedcba9876543210ULL && r.eye_calibration_learned_sessions == 2,
        "Persist learned calibration without losing 64-bit signature precision");
    for (const auto order : {"0", "1", "2"}) {
        require(set_named_setting(s, "NrProcessingOrder", order), "Parse NR rendering order");
        s.nr_working_scale = 0.37f;
        require(write_settings_file(path, s, error) && read_settings_file(path, r, error), "Persist NR order");
        require(r.nr_processing_order == s.nr_processing_order && r.nr_working_scale == 0.37f,
            "Rendering order roundtrip changed working scale");
        require(settings_json(r).find(std::string("\"NrProcessingOrder\":") + order) != std::string::npos,
            "Runtime/support settings omit rendering order");
        require(serialize_settings(r).find("SchemaVersion=1\n") != std::string::npos, "Additive key changed schema");
    }
    for (const auto value : {"-1", "3", "1.5", "nan", "invalid"}) {
        const auto before = serialize_settings(r);
        require(!set_named_setting(r, "NrProcessingOrder", value) && serialize_settings(r) == before,
            "Invalid rendering order changed settings");
        { std::ofstream out(path); out << "[CheekyFoveatedDLSS]\nWidth=0.2\nNrProcessingOrder=" << value << '\n'; }
        require(!read_settings_file(path, r, error) && serialize_settings(r) == before,
            "Invalid NR order file was not rejected atomically");
    }
    { std::ofstream out(path); out << "[CheekyFoveatedDLSS]\nSchemaVersion=1\nFixMotionBlur=0\nAfwDepthCoverage=1\nGazeJumpResetRatio=0.125\nNrWorkingScale=0.37\n"; }
    require(read_settings_file(path, r, error) && r.nr_processing_order == NrProcessingOrder::after_upscaling &&
        r.nr_working_scale == 0.37f, "Missing NR order must default to After");
    require(r.nr_style == 0U, "Legacy settings must restore Standard style");
    require(r.d3d12_lower_hook, "Legacy settings default to lower hook even over a higher-hook draft");
    require(r.fix_motion_blur, "Legacy settings adopt the new motion blur default");
    SettingsEdits edits;
    require(write_settings_overrides(path, {{"FixMotionBlur", "false"}}, error) &&
        read_settings_overrides(path, r, error, &edits) && !r.fix_motion_blur && edits.at("FixMotionBlur") == "false",
        "A motion blur opt-out also persists in a store draft");
    require(!r.manual_stereo_mapping && !r.manual_stereo_right_first && !r.independent_openxr_gaze,
        "Files without gaze opt-ins cannot inherit previously enabled compatibility modes");
    require(serialize_settings(r).find("AfwDepthCoverage") == std::string::npos,
        "Retired depth setting is ignored when loading older files and omitted on save");
    require(serialize_settings(r).find("GazeJumpResetRatio") == std::string::npos,
        "Retired gaze jump setting is ignored when loading older files and omitted on save");
    require(r.afw_warp_margin == .05F, "Legacy settings restore the default AFW margin");
    require(serialize_settings(r).find("AfwManualCoverage") == std::string::npos &&
        serialize_settings(r).find("AfwAutomaticCoverage") == std::string::npos, "The old AFW coverage keys are not written");
    require(setting_group("AfwWarpMargin") == "gaze", "The shared AFW margin belongs to the Stereo/gaze reset group");
    auto reset_afw = s;
    require(reset_settings_group(reset_afw, "sr") && reset_afw.afw_warp_margin == .125F,
        "SR reset must preserve the shared AFW margin used by NR");
    require(reset_settings_group(reset_afw, "gaze") && reset_afw.afw_warp_margin == .05F,
        "Stereo/gaze reset restores the AFW margin");
    require(setting_groups_json().find("\"NrProcessingOrder\":\"nr\"") != std::string::npos,
        "Rendering order is missing from NR group metadata");
    r = s;
    { std::ofstream out(path); out << "[CheekyFoveatedDLSS]\nWidth=0.4\nHeight=nan\n"; }
    require(!read_settings_file(path, r, error) && r.width == s.width, "Atomic malformed file rejection");
    { std::ofstream out(path); out << "[CheekyFoveatedDLSS]\nSchemaVersion=99\n"; }
    require(!read_settings_file(path, r, error), "Unknown schema rejection");
    Settings preview;
    preview.center_mode = FoveationCenterMode::openxr_gaze;
    require(set_named_setting(preview, "GazeFallbackFixedOffset", "-0.3") &&
        set_named_setting(preview, "PreviewGazeFallback", "true"), "Fallback controls accept settings edits");
    update_settings(preview);
    require(configured_settings().preview_gaze_fallback &&
        settings_json(configured_settings()).find("\"PreviewGazeFallback\":true") != std::string::npos,
        "The live menu receives the preview state");
    require(write_settings_file(path, configured_settings(), error) && read_settings_file(path, preview, error) &&
        preview.gaze_fallback_fixed_offset == -.3F && !preview.preview_gaze_fallback &&
        serialize_settings(configured_settings()).find("PreviewGazeFallback") == std::string::npos,
        "The offset roundtrips through the profile and preview starts off");
    require(set_named_setting(preview, "FovCropAdvanced", "1") && set_named_setting(preview, "FovCropInner", ".75") &&
        set_named_setting(preview, "FovCropPreview", "1"), "FOV crop and preview accept live settings edits");
    update_settings(preview);
    require(configured_settings().fov_crop.preview && settings_json(configured_settings()).find("\"FovCropPreview\":true") != std::string::npos,
        "Crop preview is visible in live settings");
    require(write_settings_file(path, configured_settings(), error) && read_settings_file(path, preview, error) &&
        preview.fov_crop.advanced && preview.fov_crop.inner == .75F && preview.fov_crop.outer == 1.F && !preview.fov_crop.preview,
        "Crop amounts survive a restart while the flashing preview starts off");
    require(!Settings{}.performance_overlay, "The performance overlay starts off");
    require(set_named_setting(preview, "PerformanceOverlay", "3") && set_named_setting(preview, "PerformanceOverlaySize", "30") &&
        set_named_setting(preview, "PerformanceOverlayHeight", "-99") && set_named_setting(preview, "PerformanceOverlaySide", "12"), "Performance overlay settings are known");
    update_settings(preview);
    require(write_settings_file(path, configured_settings(), error) && read_settings_file(path, preview, error) && preview.performance_overlay == 3 &&
        preview.performance_overlay_size == 30 && preview.performance_overlay_height == -performance_overlay_max_height && preview.performance_overlay_side == 12,
        "The performance overlay roundtrips within its limits");
    update_settings(s); set_processing_allowed(false);
    require(!current_settings().enabled && configured_settings().width == s.width, "Detach preserves configured settings");
    set_processing_allowed(true);
    Settings a, b; a.width = a.height = 0.3f; b.width = b.height = 0.8f;
    update_settings(a); std::atomic<bool> running{true}, coherent{true};
    std::thread writer([&] { for (int i=0;i<20000;++i) update_settings(i%2 ? a : b); running=false; });
    while (running) { const auto value = current_settings(); if (value.width != value.height) coherent=false; }
    writer.join(); require(coherent, "Coherent concurrent settings snapshots");
}
}
int run_uevr_menu_tests(const std::filesystem::path& bin);
int main(int argc, char** argv) {
    // A live release-mode switch retains the source revision. A DLSS-SR
    // quality change (new source revision) cannot interpolate from old guides.
    constexpr auto a=fg_source_configuration(0xabcdu,2u);
    constexpr auto b=fg_source_configuration(0xabcdu,3u);
    static_assert(a!=b && fg_same_source_history(a,a) &&
        !fg_same_source_history(a,b) && !fg_same_source_history(0,a));
    try {
        if(argc>1&&std::string(argv[1])=="--reflex-override"){
            cheeky::tests::reflex_override_tests();puts("Reflex cached-entry hooks, live toggle, restoration and settings passed");return 0;
        }
        wchar_t exe[MAX_PATH]{}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const auto bin = std::filesystem::path(exe).parent_path();
        SetEnvironmentVariableW(L"LOCALAPPDATA", (bin / "test-local-app-data").c_str()); // Not the DLSS 5 file that the user downloaded.
        if (argc > 1 && std::string(argv[1]) == "--menu") return run_uevr_menu_tests(bin);
        // Neither the user's own switches and games, nor the Cheeky that is installed on this PC.
        const RegistryScratch user(HKEY_CURRENT_USER);
        // Windows reuses PIDs. Keep fixtures from earlier runs from masquerading
        // as the files and reports produced by this invocation.
        const auto run = std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(std::chrono::system_clock::now().time_since_epoch().count());
        const auto root = bin / "uevr-test-data" / run;
        std::filesystem::create_directories(root); directory = root.wstring();
        SetEnvironmentVariableW(L"LOCALAPPDATA", (root / "local").c_str());
        namespace companion = cheeky::companion;
        const auto game = std::filesystem::path(exe).filename().wstring();
        const auto config = companion::config_directory(exe);
        settings_tests(root);
        const auto issue = support_issue_url(L"report #&.zip", "state & details\n");
        require(issue.starts_with(L"https://github.com/ClarkCheekyKent/CheekyFoveatedDLSS/issues/new?") &&
            issue.find(L"report=report%20%23%26.zip") != issue.npos && issue.find(L"diagnostics=state%20%26%20details%0A") != issue.npos,
            "Support issue link encodes user-visible summary and ZIP filename");
        {
            const auto primary = root / "runtime", executable = root / "game";
            std::filesystem::create_directories(primary); std::filesystem::create_directories(executable);
            const auto fixture = bin / "test-fixtures" / "nvngx_dlss.dll";
            std::filesystem::copy_file(fixture, executable / "cheeky-loader-test.dll");
            auto loaded = load_runtime_library(L"cheeky-loader-test.dll", primary.c_str(), executable.c_str());
            require(loaded.module && loaded.error == 0 && std::filesystem::path(loaded.path.data()).parent_path() == executable,
                "Optional runtime loads from executable directory when absent beside runtime");
            FreeLibrary(loaded.module);
            std::filesystem::copy_file(fixture, primary / "cheeky-loader-test.dll");
            loaded = load_runtime_library(L"cheeky-loader-test.dll", primary.c_str(), executable.c_str());
            require(loaded.module && std::filesystem::path(loaded.path.data()).parent_path() == primary, "Runtime directory takes precedence");
            FreeLibrary(loaded.module);
            loaded = load_runtime_library(L"cheeky-missing-test.dll", primary.c_str(), executable.c_str());
            require(!loaded.module && loaded.error != 0, "Missing optional runtime reports loader failure");
            const auto layer = root / "layer", layer_host = layer / "Host", shared = root / "shared";
            std::filesystem::create_directories(layer_host); std::filesystem::create_directories(shared);
            const auto search = [&] {
                loaded = load_runtime_library(L"cheeky-shared-test.dll", primary.c_str(), executable.c_str(), nullptr,
                    layer.c_str(), layer_host.c_str(), shared.c_str());
                const auto found = std::filesystem::path(loaded.path.data()).parent_path();
                require(loaded.module != nullptr, "Optional runtime loads from a shared folder");
                FreeLibrary(loaded.module);
                return found;
            };
            std::filesystem::copy_file(fixture, executable / "cheeky-shared-test.dll");
            require(search() == executable, "A game's own copy is searched last");
            std::filesystem::copy_file(fixture, layer_host / "cheeky-shared-test.dll");
            require(search() == layer_host, "The OpenXR Host subfolder precedes it");
            std::filesystem::copy_file(fixture, layer / "cheeky-shared-test.dll");
            require(search() == layer, "OpenXR folder precedes its Host subfolder");
            std::filesystem::copy_file(fixture, shared / "cheeky-shared-test.dll");
            require(search() == shared, "The copy that the companion downloads comes first");
            FrameCadence cadence;
            for (unsigned i = 0; i <= 100; ++i) cadence.sample(10 + i * 0.01, true);
            require(std::abs(cadence.average_ms - 10) < 0.001, "Present cadence averages real intervals");
            cadence.sample(12, true);
            require(cadence.average_ms == 0, "Pause clears stale present cadence");
            for (unsigned i = 1; i <= 100; ++i) cadence.sample(12 + i * 0.02, true);
            require(std::abs(cadence.average_ms - 20) < 0.001, "Cadence recovers after pause");
            cadence.sample(14.02, false);
            require(cadence.average_ms == 0, "SR toggle starts a fresh cadence window");
        }
        const bool conflict_mode = argc > 1 && std::string(argv[1]) == "--conflict";
        bool hardware{}, inactive_afw{}, higher_hook{};
        for (int i = 1; i < argc; ++i) {
            if (std::string(argv[i]) == "--higher-hook") higher_hook = true;
            if (std::string(argv[i]) == "--hardware") hardware = true;
            if (std::string(argv[i]) == "--inactive-afw") inactive_afw = true;
        }
        const std::string mode = argc > 1 ? argv[1] : "";
        const bool late = mode.starts_with("--late-");
        const bool afw = mode.starts_with("--afw-");
        const bool realvr = mode.starts_with("--realvr-") || mode.starts_with("--lower-");
        const bool openvr_late = mode.starts_with("--openvr-late-");
        const bool dx11 = mode == "--dx11" || (late && mode.find("dx11")!=mode.npos);
        HANDLE conflict = conflict_mode ? claim_processing_owner() : nullptr;
        require(!conflict_mode || conflict, "Create conflicting owner");
        ComPtr<IDXGIFactory4> factory; check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "DXGI factory");
        ComPtr<IDXGIAdapter> warp; check(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "WARP adapter");
        ComPtr<ID3D12Device> device; check(D3D12CreateDevice(hardware ? nullptr : warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12 device");
        if (hardware) puts("Testing native D3D12 hooks on the default hardware adapter (no game).");
        D3D12_COMMAND_QUEUE_DESC q{}; q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue; check(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)), "Queue");
        {
            GpuMemory::Segment segment;DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            info.CurrentUsage=1024;info.Budget=2048;segment.update(S_OK,info);
            require(segment.valid&&segment.headroom==1024&&segment.over_budget==0&&segment.peak==1024,"Memory budget headroom");
            info.CurrentUsage=4096;segment.update(S_OK,info);
            require(segment.headroom==0&&segment.over_budget==2048&&segment.over_budget_samples==1&&segment.peak==4096,
                "Over-budget memory must not underflow headroom");
            segment.update(E_FAIL,{});
            require(!segment.valid&&segment.usage==0&&segment.peak==4096,"Failed memory queries are unavailable, not valid zero usage");
            GpuMemory memory;memory.attach(1,device.Get(),queue.Get());
            const auto expected=device->GetAdapterLuid();
            require(memory.adapter&&memory.luid.LowPart==expected.LowPart&&memory.luid.HighPart==expected.HighPart,"Memory adapter must match the actual render device");
            require(memory.poll(1000)&&memory.samples==1&&!memory.poll(1500)&&memory.samples==1,"GPU memory queries are throttled to one per second");
            require(memory.mark_baseline(1600,false)==memory.local.valid&&memory.baseline_at==1600&&!memory.baseline_fg_enabled,
                "Baseline performs a fresh query and preserves FG state");
            if(hardware)require(memory.local.valid&&memory.nonlocal.valid,"Hardware DXGI local and nonlocal memory queries succeed");
            memory.attach(2,nullptr,nullptr);
            require(!memory.adapter&&!memory.baseline_valid&&memory.samples==0,"Device changes discard stale memory samples and baselines");
        }
        UEVR_PluginVersion version{2,39,0};
        UEVR_PluginFunctions functions{};
        functions.get_persistent_dir = get_dir; functions.dispatch_lua_event = dispatch; functions.remove_callback = remove_callback;
        functions.log_info = log; functions.log_error = log; functions.log_warn = log;
        UEVR_PluginCallbacks callbacks{};
        callbacks.on_present = add_present; callbacks.on_device_reset = add_reset; callbacks.on_custom_event = add_custom;
        UEVR_RendererData renderer{UEVR_RENDERER_D3D12, device.Get(), nullptr, queue.Get()};
        ComPtr<ID3D11Device> device11;
        if (dx11) {
            check(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device11,nullptr,nullptr),"DX11 device");
            renderer = {UEVR_RENDERER_D3D11, device11.Get(), nullptr, nullptr};
        }
        UEVR_PluginInitializeParam api{}; api.version = &version; api.functions = &functions; api.callbacks = &callbacks; api.renderer = &renderer;
        UEVR_VRData vr_api{}; vr_api.is_openvr = is_openvr;
        vr_api.is_hmd_active = is_hmd_active; vr_api.get_ue_projection_matrix = get_projection;
        vr_api.get_mod_value = get_mod_value;
        vr_api.get_hmd_width = vr_api.get_hmd_height = hmd_extent;
        if (afw || inactive_afw || mode == "--fg-controls") api.vr = &vr_api;
        if (inactive_afw) rendering_mode = "0";
        UEVR_OpenVRData openvr_api{}; openvr_api.get_vr_compositor = get_compositor;
        void* original_wait{};
        if (openvr_late) {
            auto fixture = LoadLibraryW((bin / "test-fixtures" / "openvr_api.dll").c_str());
            require(fixture != nullptr, "Load mock OpenVR before Cheeky");
            auto configure = reinterpret_cast<void (*)(unsigned)>(GetProcAddress(fixture, "CheekyFakeOpenVR_SetVersion"));
            auto get_interface = reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(fixture, "VR_GetGenericInterface"));
            require(configure && get_interface, "OpenVR fixture exports");
            const auto abi = static_cast<unsigned>(std::stoul(mode.substr(mode.size() - 3)));
            configure(abi);
            int error{};
            cached_compositor = get_interface(("IVRCompositor_" + mode.substr(mode.size() - 3)).c_str(), &error);
            require(cached_compositor && !error, "Host caches compositor before Cheeky loads");
            original_wait = (*static_cast<void***>(cached_compositor))[2];
            api.vr = &vr_api; api.openvr = &openvr_api;
        }
        const auto plugin_path = bin / "CheekyUEVRBridge.dll";
        // The installed Cheeky, as setup registers it.
        const auto installed = root / "installed", host_files = installed / "Host";
        std::filesystem::create_directories(host_files);
        const auto runtime_file = host_files / "CheekyFoveatedDLSSRuntime.dll";
        if (mode != "--loader-missing") std::filesystem::copy_file(bin / "CheekyFoveatedDLSS" / "CheekyFoveatedDLSSRuntime.dll", runtime_file);
        // A fake NR runtime, apart from ordinary host fixtures and other test processes.
        if ((late && !dx11) || afw || realvr) std::filesystem::copy_file(bin / "test-fixtures" / "nvngx_dlss.dll", host_files / "nvngx_dlssnr.dll");
        std::filesystem::path late_ngx_path;
        for (int i = 1; i < argc; ++i) if (std::string(argv[i]) == "--ota-runtime") {
            require(late, "OTA runtime option requires a late-attachment test");
            late_ngx_path = root / "NVIDIA/NGX/models/dlss/versions/20318464/files/160_E658700.bin";
            std::filesystem::create_directories(late_ngx_path.parent_path());
            std::filesystem::copy_file(bin / "test-fixtures/nvngx_dlss.dll", late_ngx_path);
        }
        if (late) prepare_late_attach_test(bin,device11.Get(),device.Get(),queue.Get(),mode.ends_with("-c"),mode.starts_with("--late-streamline"),late_ngx_path);
        if (afw || realvr) prepare_afw_test(bin,root,device.Get(),queue.Get(),mode);
        if (inactive_afw) {
            require(late, "Inactive AFW fixture requires a late-attachment route");
            const auto afw_path = root / "PDAFWPlugin.dll";
            std::filesystem::copy_file(bin / "test-fixtures/nvngx_dlss.dll", afw_path);
            require(LoadLibraryW(afw_path.c_str()) != nullptr, "Load inactive AFW before Cheeky");
        }
        if (higher_hook) {
            Settings initial; initial.d3d12_lower_hook = false; std::string error;
            require(write_settings_file(root / "CheekyFoveatedDLSS.ini", initial, error), "Save higher-hook startup setting");
        }
        const RegistryScratch machine(HKEY_LOCAL_MACHINE);
        const auto install = [&] {
            const DWORD on = 0;
            require(RegSetKeyValueW(HKEY_LOCAL_MACHINE, companion::layers_key, (installed / "XR_APILAYER_CHEEKY_foveated_dlss.json").c_str(), REG_DWORD, &on, sizeof(on)) == ERROR_SUCCESS, "Register the layer");
        };
        if (mode != "--loader-missing") install();
        HMODULE plugin = LoadLibraryW(plugin_path.c_str()); require(plugin != nullptr, "Load actual UEVR plugin DLL");
        auto init = reinterpret_cast<UEVR_PluginInitializeFn>(GetProcAddress(plugin, "uevr_plugin_initialize"));
        require(init != nullptr, "Plugin entry export");
        require(!init(nullptr), "Reject invalid host API");
        version.minor=0; require(!init(&api), "Reject old UEVR API"); version.minor=39;
        require(init(&api), "Initialize real plugin via fake UEVR callbacks");
        require(init(&api), "Repeated host init is idempotent");
        require(present && custom && reset, "All callbacks registered");
        require(present_registrations == 1 && reset_registrations == 1 && custom_registrations == 1,
            "Repeated initialization must not register duplicate callbacks");
        present(); reset();
        require(GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll") == nullptr && loader_received == "disabled",
            "Plugin stays dormant without loading runtime");
        require(companion::uevr_profile(game).empty() && companion::known_path(game).empty(), "A program that is no Unreal game is not listed by itself");
        custom("load", "true"); custom(load_event, "invalid"); custom("cheeky.foveated_dlss.load.v1", "true"); present();
        require(GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll") == nullptr,
            "Foreign and malformed events must not load Cheeky");
        custom(load_event, "true");
        require(GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll") == nullptr,
            "Custom callback must defer loading to present");
        require(companion::opted_in(game), "UEVR's checkbox is the companion's switch");
        present();
        if (mode == "--loader-missing") {
            require(loader_received == "not_installed" && GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll") == nullptr,
                "Missing runtime reports failure without leaving pointers active");
            reset(); present();
            install();
            custom(load_event, "false"); present(); custom(load_event, "true"); present();
            require(loader_received == "not_installed", "A layer without its Host files is not an installed Cheeky");
            const auto& destination = runtime_file;
            std::filesystem::copy_file(bin / "test-fixtures" / "nvngx_dlss.dll", destination);
            custom(load_event, "false"); present();
            custom(load_event, "true"); present(); reset();
            require(loader_received == "failed" && GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll") == nullptr,
                "Incomplete runtime exports leave no dangling callbacks");
            std::filesystem::copy_file(bin / "CheekyFoveatedDLSS" / "CheekyFoveatedDLSSRuntime.dll",
                destination, std::filesystem::copy_options::overwrite_existing);
            custom(load_event, "false"); present();
            custom(load_event, "true"); present();
            require(loader_received == "enabled", "Explicit retry can recover after package repair");
        }
        const auto runtime = GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll"); require(runtime != nullptr, "Runtime dependency loaded");
        require(companion::module_file(runtime) == runtime_file, "The installed files run in the game");
        require(companion::uevr_profile(game) == root && companion::known_path(game) == exe, "The companion knows it is played with UEVR");
        if (higher_hook) require(std::filesystem::exists(config / "CheekyFoveatedDLSS.ini"), "Settings from UEVR's folder are carried over");
        auto get = reinterpret_cast<CheekyUEVRSnapshotFn>(GetProcAddress(runtime, "CheekyUEVR_Snapshot"));
        auto start = reinterpret_cast<CheekyUEVRStartFn>(GetProcAddress(runtime, "CheekyUEVR_Start"));
        if (mode == "--fg-controls") {
            const auto control_fn=reinterpret_cast<CheekyFgControlFn>(GetProcAddress(runtime,"CheekyFG_GetControl"));
            require(control_fn!=nullptr,"FG controls export missing");
            CheekyFgControl control;
            require(control_fn(&control) && !control.enabled,"FG starts disabled");
            control.abi=999;
            require(!control_fn(&control),"FG control rejects ABI mismatch");
            control=CheekyFgControl{};
            // FG only activates in UEVR Native Stereo (VR_RenderingMethod=0).
            rendering_mode="0"; present();
            command("1\n901\nset\nFgEnabled=true\nFgWidth=0.37\nFgFeather=0.08\nFgReleasePoint=3\nFgLatencyDiagnostics=0\nFgQueuePriority=2\nFgDirectXrOutput=1");
            const auto direct_fn=reinterpret_cast<CheekyFgDirectOutputFn>(GetProcAddress(runtime,"CheekyFG_GetDirectOutputOptionsV1"));
            CheekyFgDirectOutput direct;require(direct_fn&&direct_fn(&direct)&&direct.requested&&
                snapshot(get).find("\"direct_output\":{")!=std::string::npos,"Direct XR Lua option reaches runtime export and diagnostics");
            direct.abi=999;require(!direct_fn(&direct)&&!direct_fn(nullptr),"Direct output options validate ABI and pointer");
            command("1\n906\nset\nFgDirectPeripheralShading=2");
            require(!GetProcAddress(runtime,"CheekyFG_GetDirectShadingOptionsV1")&&
                snapshot(get).find("\"FgDirectPeripheralShading\"")==std::string::npos,"Retired shading option has no runtime export");
            const auto transport_fn=reinterpret_cast<CheekyFgTransportOptionsFn>(GetProcAddress(runtime,"CheekyFG_GetTransportOptionsV1"));
            CheekyFgTransportOptions options;require(transport_fn&&transport_fn(&options)&&options.latency_diagnostics==0,
                "Lua transport options reach real runtime bridge");
            options.size=0;require(!transport_fn(&options),"Transport options reject incorrect ABI size");
            require(control_fn(&control) && control.enabled && std::abs(field(snapshot(get),"FgWidth")-0.37)<0.00001,
                "Lua protocol controls real FG runtime");
            const auto mode_fn=reinterpret_cast<CheekyFgUevrModeFn>(GetProcAddress(runtime,"CheekyFG_GetUevrModeV1"));
            CheekyFgUevrModeV1 mode_status;
            require(mode_fn && mode_fn(&mode_status) && mode_status.attached && mode_status.known && mode_status.mode==0,
                "FG mode reports Native Stereo before mode transitions");
            const auto mode_v2_fn=reinterpret_cast<CheekyFgUevrModeV2Fn>(
                GetProcAddress(runtime,"CheekyFG_GetUevrModeV2"));
            CheekyFgUevrModeV2 mode_v2;
            require(mode_v2_fn && mode_v2_fn(&mode_v2) && mode_v2.mode==0 &&
                mode_v2.transition_epoch!=0,"FG mode V2 exports the transition epoch");
            const auto initial_mode_epoch=mode_v2.transition_epoch;
            // Native -> AFW -> Native can occur without any OpenXR xrWaitFrame.
            rendering_mode="3";present();
            rendering_mode="0";present();
            require(mode_v2_fn(&mode_v2) && mode_v2.mode==0 &&
                mode_v2.transition_epoch>=initial_mode_epoch+2,
                "Native -> AFW -> Native leaves a detectable transition epoch");
            for(const auto method : {1U,2U,3U}){
                rendering_mode=std::to_string(method);present();
                require(control_fn(&control) && !control.enabled && mode_fn(&mode_status) &&
                    mode_status.known && mode_status.mode==method &&
                    snapshot(get).find("\"FgEnabled\":true")!=std::string::npos,
                    "Non-native rendering modes pause producer without changing saved FG preference");
                require(mode_v2_fn(&mode_v2) && mode_v2.mode==method,
                    "FG mode V2 observes paused method");
                const auto previous_epoch=mode_v2.transition_epoch;
                rendering_mode="0";present();
                require(control_fn(&control) && control.enabled && mode_fn(&mode_status) && mode_status.mode==0,
                    "Returning to Native Stereo automatically reactivates FG");
                require(mode_v2_fn(&mode_v2) && mode_v2.transition_epoch>previous_epoch,
                    "Returning to Native Stereo advances the presenter epoch");
            }
            rendering_mode="garbage";present();
            require(control_fn(&control)&&!control.enabled&&mode_fn(&mode_status)&&!mode_status.known,
                "Unknown UEVR rendering mode fails closed");
            rendering_mode="0";present();
            require(control_fn(&control)&&control.enabled,"Native Stereo recovers from unknown mode");
            // Release policy is scheduling-only: do not restart FG or invalidate NGX history.
            const auto before_release_configuration=control.configuration;
            command("1\n907\nset\nFgReleasePoint=4");
            require(control_fn(&control)&&control.enabled&&control.configuration==before_release_configuration&&
                snapshot(get).find("\"FgReleasePoint\":4")!=std::string::npos,
                "4ms soft release is live without resetting FG or its capture configuration");
            command("1\n908\nset\nFgReleasePoint=3");
            require(control_fn(&control)&&control.enabled&&control.configuration==before_release_configuration,
                "Switching release modes preserves an enabled FG pipeline and its temporal configuration");
            const auto color_fn=reinterpret_cast<CheekyFgColorOptionsFn>(GetProcAddress(runtime,"CheekyFG_GetColorOptionsV1"));
            command("1\n930\nset\nFgCenterMethod=6\nFgOpticalRgbInput=true\nFgOpticalFullEye=true\nFgOpticalCenterValidation=1\nFgOpticalPeripheralValidation=2");
            CheekyFgColorOptionsV1 color_options;
            require(color_fn&&color_fn(&color_options)&&color_options.eyes[0].optical.center_validation==1&&
                color_options.eyes[1].optical.peripheral_validation==1&&control_fn(&control)&&control.configuration!=before_release_configuration,
                "Optical options reach both eyes and retire the prior capture configuration");
            const auto optical_configuration=control.configuration;
            auto obsolete_color_options=color_options;obsolete_color_options.abi=1;
            require(!color_fn(&obsolete_color_options),"Color metadata rejects the retired optical settings layout");
            command("1\n933\nset\nFgOpticalRgbInput=false\nFgOpticalFullEye=true\nFgOpticalCenterCache=false\nFgOpticalPeripheralCache=false");
            require(control_fn(&control)&&control.configuration==optical_configuration,"Retired RGB/full-eye/cache keys cannot alter the fixed optical policy");
            command("1\n931\nset\nFgOpticalCenterValidation=2\nFgOpticalPeripheralValidation=0");
            require(control_fn(&control)&&control.configuration==optical_configuration&&color_fn(&color_options)&&
                color_options.eyes[0].optical.center_validation==1&&color_options.eyes[1].optical.peripheral_validation==1,
                "Retired validation keys cannot leave image agreement validation");
            command("1\n932\nset\nFgCenterMethod=7\nFgOpticalRgbInput=false\nFgOpticalFullEye=false\nFgOpticalCenterValidation=0\nFgOpticalPeripheralValidation=0");
            require(control_fn(&control)&&control.configuration==before_release_configuration,"Restoring optical defaults restores the original configuration");
            const auto rate_fn=reinterpret_cast<CheekyFgRateOptionsFn>(GetProcAddress(runtime,"CheekyFG_GetRateOptionsV1"));
            CheekyFgRateOptions rate;
            require(rate_fn&&rate_fn(&rate)&&rate.multiplier==2,"Older configurations retain 2x default");
            command("1\n909\nset\nFgMultiplier=4");
            require(rate_fn(&rate)&&rate.multiplier==4&&control_fn(&control)&&control.configuration!=before_release_configuration,
                "Multiplier reaches layer export and retires the old presenter configuration");
            rate.abi=999;require(!rate_fn(&rate),"FG rate export validates ABI");
            command("1\n910\nset\nFgMultiplier=2");
            const auto preset_fn=reinterpret_cast<CheekyFgDlssgOptionsV1Fn>(GetProcAddress(runtime,"CheekyFG_GetDlssgOptionsV1"));
            CheekyFgDlssgOptionsV1 preset_options;
            require(preset_fn&&preset_fn(&preset_options)&&preset_options.preset==3,"DLSS-G export defaults to C");
            require(control_fn(&control),"Read configuration before preset selection");const auto before_preset=control.configuration;
            command("1\n920\nset\nFgDlssgPreset=1");
            require(preset_fn(&preset_options)&&preset_options.preset==1&&control_fn(&control)&&control.configuration!=before_preset,
                "Preset A reaches the layer and requests a safe presenter rebuild");
            preset_options.abi=2;require(!preset_fn(&preset_options),"Preset export validates ABI");
            preset_options={};--preset_options.size;require(!preset_fn(&preset_options)&&!preset_fn(nullptr),"Preset export validates size and pointer");
            command("1\n921\nset\nFgDlssgPreset=3");
            require(control_fn(&control)&&control.configuration==before_preset,"Preset C restores the original FG configuration");
            require(control_fn(&control),"Read current fixed multiplier configuration");const auto fixed_configuration=control.configuration;
            const auto automatic_fn=reinterpret_cast<CheekyFgRateOptionsV2Fn>(GetProcAddress(runtime,"CheekyFG_GetRateOptionsV2"));
            CheekyFgRateOptionsV2 automatic;
            command("1\n911\nset\nFgAutoMultiplier=true");
            require(automatic_fn&&automatic_fn(&automatic)&&automatic.automatic&&automatic.multiplier==2&&
                control_fn(&control)&&control.configuration==fixed_configuration,"Auto toggle retains the source configuration and temporal history");
            automatic.abi=1;require(!automatic_fn(&automatic),"Rate V2 rejects old ABI");
            command("1\n912\nset\nFgAutoMultiplier=false");
            const auto pacing_fn=reinterpret_cast<CheekyFgPacingOptionsFn>(GetProcAddress(runtime,"CheekyFG_GetPacingOptionsV1"));
            CheekyFgPacingOptions pacing;
            pacing.retired_runtime_queue=7;pacing.gpu_waited_present=7;
            require(pacing_fn&&pacing_fn(&pacing)&&pacing.retired_runtime_queue==0&&pacing.gpu_waited_present==0,
                "Retired pacing slots reach the layer as zero");
            pacing={};pacing.size=offsetof(CheekyFgPacingOptions,retired_runtime_queue);pacing.retired_runtime_queue=7;
            require(pacing_fn(&pacing)&&pacing.retired_runtime_queue==7,
                "Older layers' shorter pacing options are not written past their size");
            command("1\n903\nset\nEnabled=false");
            command("1\n905\nset\nFgReleasePoint=0");
            require(snapshot(get).find("\"FgReleasePoint\":0")!=std::string::npos,
                "Lua protocol restores overlapping native rendering");
            CheekyFgCaptureHealth health;
            auto capture_health=reinterpret_cast<CheekyFgCaptureHealthFn>(GetProcAddress(runtime,"CheekyFG_GetCaptureHealth"));
            require(capture_health&&capture_health(&health)&&
                !GetProcAddress(runtime,"CheekyFG_AttachUEVRFrameSource")&&!GetProcAddress(runtime,"CheekyFG_NeedsUEVRFrameSourceV1"),
                "UEVR matches FG guides at xrEndFrame without frame-source hooks");
            custom(load_event,"false");present();
            require(control_fn(&control) && !control.enabled && snapshot(get).find("\"FgEnabled\":true")!=std::string::npos,
                "Host detach pauses FG without discarding saved preference");
            custom(load_event,"true");present();
            require(control_fn(&control) && control.enabled,"Host re-enable restores FG preference");
            command("1\n902\ndefaults_fg");
            direct=CheekyFgDirectOutput{};require(direct_fn(&direct)&&!direct.requested&&
                snapshot(get).find("\"FgDirectXrOutput\":0")!=std::string::npos,"FG reset disables the direct XR experiment");
            options=CheekyFgTransportOptions{};require(transport_fn(&options)&&options.latency_diagnostics==0&&
                snapshot(get).find("\"FgReleasePoint\":3")!=std::string::npos,"Tested defaults reset live settings");
            require(control_fn(&control) && !control.enabled,"FG reset restores live opt-out");
            // No DLSS evaluations are submitted here: these exports must expose
            // direct OpenXR placement without waiting for marker calibration.
            command("1\n940\nset\nFgEnabled=true\nFgCenterMethod=7\nFgFoveated=true\nFgMatchSrRegion=true\nCenterMode=0\nAutoStereoAlignment=true\nAlignedHeightOffset=0.12\nNrEnabled=true\nNrProcessingOrder=2");
            color_options={};
            require(color_fn(&color_options)&&color_options.automatic_alignment_mask==3&&
                std::abs(color_options.aligned_height_offset-.12f)<1.e-5f,
                "Hook-free FG settings fallback requests direct OpenXR alignment and height bias");
            const auto nr_fn=reinterpret_cast<CheekyNrGetUniversalOptionsV1Fn>(GetProcAddress(runtime,"CheekyNR_GetUniversalOptionsV1"));
            CheekyNrUniversalOptionsV1 nr_options;
            require(nr_fn&&nr_fn(&nr_options)&&nr_options.enabled&&nr_options.automatic_alignment&&
                std::abs(nr_options.aligned_height_offset-.12f)<1.e-5f,
                "Universal NR alignment settings are available without intercepted DLSS");
            command("1\n941\nset\nAutoStereoAlignment=false");
            require(color_fn(&color_options)&&!color_options.automatic_alignment_mask&&nr_fn(&nr_options)&&!nr_options.automatic_alignment,
                "Automatic alignment can be disabled for both direct OpenXR consumers");
            command("1\n942\nset\nAutoStereoAlignment=true\nFgMatchSrRegion=false");
            require(color_fn(&color_options)&&!color_options.automatic_alignment_mask,
                "Custom FG placement does not inherit SR automatic alignment");
            // Universal NR asks for the game's guides (automatic depth), but
            // nothing evaluates DLSS here, so image-only FG stays color-only.
            command("1\n947\nset\nFgPeripheralMethod=13");
            color_options={};
            require(color_fn(&color_options)&&color_options.enabled,
                "Without game DLSS, image-only FG stays color-only while Universal NR wants game guides");
            command("1\n948\nset\nFgPeripheralMethod=2");
            // Older layers supply only the original prefix. A canary in the
            // extension verifies the new runtime does not write past it.
            color_options.abi=2;color_options.size=CHEEKY_FG_COLOR_OPTIONS_V2_SIZE;color_options.automatic_alignment_mask=0x12345678;
            require(color_fn(&color_options)&&color_options.automatic_alignment_mask==0x12345678,
                "Color options retain ABI v2 prefix compatibility");
            nr_options.abi=1;nr_options.size=CHEEKY_NR_UNIVERSAL_OPTIONS_V1_SIZE;nr_options.automatic_alignment=0x12345678;
            require(nr_fn(&nr_options)&&nr_options.automatic_alignment==0x12345678,
                "Universal options retain ABI v1 prefix compatibility");
            nr_options.size=0;require(!nr_fn(&nr_options),"Universal options reject invalid prefix sizes");
            // Simulated gaze without intercepted DLSS: the layer places FG focus,
            // NR and the boxes on its own per-frame projected gaze.
            command("1\n943\nset\nFgMatchSrRegion=true\nCenterMode=2\nNrUseSrFoveation=false");
            color_options={};nr_options={};
            require(color_fn(&color_options)&&color_options.gaze_mask==3&&nr_fn(&nr_options)&&nr_options.follow_gaze,
                "Gaze center modes hand placement to the layer without game DLSS");
            const auto border_fn=reinterpret_cast<CheekyXrGetBorderOptionsV1Fn>(GetProcAddress(runtime,"CheekyOpenXR_GetBorderOptionsV1"));
            CheekyXrBorderOptionsV1 border_options;
            require(border_fn&&border_fn(&border_options)&&border_options.gaze_mask==3,"Boxes follow layer gaze without game DLSS");
            command("1\n949\nset\nGazeFallbackFixedOffset=-0.3\nPreviewGazeFallback=true");
            require(color_fn(&color_options) && !color_options.gaze_mask &&
                std::abs(color_options.aligned_height_offset + .3F) < 1.e-5F &&
                nr_fn(&nr_options) && !nr_options.follow_gaze && std::abs(nr_options.aligned_height_offset + .3F) < 1.e-5F &&
                border_fn(&border_options) && !border_options.gaze_mask && border_options.show_sr &&
                std::abs(border_options.aligned_height_offset + .3F) < 1.e-5F,
                "Direct OpenXR consumers and the red border preview the same fixed offset");
            color_options={};color_options.abi=3;color_options.size=CHEEKY_FG_COLOR_OPTIONS_V3_SIZE;color_options.gaze_mask=0x12345678;
            require(color_fn(&color_options)&&color_options.gaze_mask==0x12345678,"Color options retain ABI v3 prefix compatibility");
            nr_options={};nr_options.abi=2;nr_options.size=CHEEKY_NR_UNIVERSAL_OPTIONS_V2_SIZE;nr_options.follow_gaze=0x12345678;
            require(nr_fn(&nr_options)&&nr_options.follow_gaze==0x12345678,"Universal options retain ABI v2 prefix compatibility");
            border_options={};border_options.abi=1;border_options.size=CHEEKY_XR_BORDER_OPTIONS_V1_SIZE;border_options.gaze_mask=0x12345678;
            require(border_fn(&border_options)&&border_options.gaze_mask==0x12345678,"Border options retain ABI v1 prefix compatibility");
            command("1\n944\nset\nCenterMode=0\nNrUseSrFoveation=true");
            color_options={};nr_options={};border_options={};
            require(color_fn(&color_options)&&!color_options.gaze_mask&&nr_fn(&nr_options)&&!nr_options.follow_gaze&&
                border_fn(&border_options)&&!border_options.gaze_mask,"Fixed center mode keeps settings placement");
            const auto report_nr=reinterpret_cast<CheekyNrReportUniversalV1Fn>(GetProcAddress(runtime,"CheekyNR_ReportUniversalV1"));
            const auto report_alignment=reinterpret_cast<CheekyNrReportUniversalAlignmentV1Fn>(
                GetProcAddress(runtime,"CheekyNR_ReportUniversalAlignmentV1"));
            require(report_nr&&report_alignment,"Universal placement reporting exports");
            CheekyNrUniversalStatusV1 nr_status;nr_status.evaluated[0]=nr_status.evaluated[1]=1;report_nr(&nr_status);
            CheekyNrUniversalAlignmentV1 placement;placement.projection_alignment=1;report_alignment(&placement);
            require(snapshot(get).find("\"projection_alignment\":true")!=std::string::npos,
                "Direct OpenXR alignment is visible independently of DLSS eye calibration");
            placement.size=0;placement.projection_alignment=0;report_alignment(&placement);
            require(snapshot(get).find("\"projection_alignment\":true")!=std::string::npos,"Invalid placement ABI cannot overwrite diagnostics");
            report_nr(&nr_status);
            require(snapshot(get).find("\"projection_alignment\":false")!=std::string::npos,
                "A later status without direct alignment cannot retain stale placement proof");
            command("1\n943\nset\nFgEnabled=false\nNrUniversalMotion=2");
            nr_options={};
            require(control_fn(&control)&&!control.enabled&&nr_fn(&nr_options)&&nr_options.enabled&&nr_options.motion==2,
                "Universal NR remains enabled with zero vectors while FG stays disabled");
            command("1\n944\nsave");
            Settings native_nr_saved;std::string native_nr_error;
            // The persistence worker writes asynchronously; reading the file
            // while it is replaced would also make that write fail.
            const auto snapshot_number=[](const std::string& text,const char* key)->std::string{
                const auto at=text.find(key);if(at==std::string::npos)return {};
                const auto begin=at+std::string_view(key).size();return text.substr(begin,text.find_first_not_of("0123456789",begin)-begin);};
            for(int i=0;i<300;++i){
                const auto text=snapshot(get);
                const auto revision=snapshot_number(text,"\"revision\":"),saved=snapshot_number(text,"\"saved_revision\":");
                if(!revision.empty()&&revision==saved)break;
                Sleep(10);
            }
            require(read_settings_file(config/"CheekyFoveatedDLSS.ini",native_nr_saved,native_nr_error)&&
                native_nr_saved.nr_universal.motion==2&&!native_nr_saved.fg.enabled,
                "Native NR and no-motion preference persist independently of FG");
            std::puts("PASS FG protocol, control ABI, host detach/re-enable, group reset and direct OpenXR alignment options");
            return 0;
        }
        if (mode == "--loader-lifecycle" || mode == "--loader-missing") {
            const auto before = field(snapshot(get), "Width");
            custom("cheeky.foveated_dlss.command.v1", "1\n999\nset\nWidth=0.777");
            custom(load_event, "false");
            require(snapshot(get).find("\"attached\":true") != std::string::npos,
                "Event callback must defer detachment");
            present();
            require(loader_received == "disabled" && snapshot(get).find("\"processing\":false") != std::string::npos,
                "Disable detaches processing");
            require(GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll") == runtime,
                "Hook runtime stays resident after disable");
            custom(load_event, "true"); present();
            require(loader_received == "enabled" && field(snapshot(get), "Width") == before,
                "Re-enable must discard commands from the old attachment");
            auto stale_detach = reinterpret_cast<CheekyUEVRDetachFn>(GetProcAddress(runtime, "CheekyUEVR_Detach"));
            custom(load_event, "true"); present();
            stale_detach(1);
            require(snapshot(get).find("\"attached\":true") != std::string::npos,
                "Repeated enable is idempotent and stale detach cannot disable new attachment");
            // Requests may arrive from a Lua/game thread while render/reset callbacks run.
            std::thread events([] { for (int i = 0; i < 200; ++i)
                custom(load_event, i % 2 ? "true" : "false"); });
            for (int i = 0; i < 20; ++i) { present(); reset(); }
            events.join();
            custom(load_event, "false"); present();
            require(loader_received == "disabled" && !companion::opted_in(game), "Final concurrent request is applied");
            // The companion changes the switch while the game runs.
            const auto wait_for = [&](const char* state) { for (int i = 0; i < 100 && loader_received != state; ++i) { present(); Sleep(20); } return loader_received == state; };
            require(companion::set_opted_in(game, true) && wait_for("enabled") && snapshot(get).find("\"attached\":true") != std::string::npos, "Turned on in the companion, Cheeky starts");
            require(companion::set_opted_in(game, false) && wait_for("disabled") && snapshot(get).find("\"attached\":false") != std::string::npos, "And stops again");
            loader_received.clear();
            require(wait_for("disabled"), "A script that starts late hears the state");
            puts("PASS: deferred loader lifecycle, failure recovery and event isolation");
            return 0;
        }
        if (openvr_late) {
            auto attach = reinterpret_cast<CheekyUEVRAttachOpenVRFn>(GetProcAddress(runtime, "CheekyUEVR_AttachOpenVR"));
            require(attach && !attach(0, cached_compositor), "Reject unowned compositor attachment");
            command("1\n729\nset\nEyeMarkerCalibration=true");
            // The bridge itself never touches OpenVR; older plugins attach it through this export.
            for (unsigned i = 0; i < 5; ++i) present();
            require((*static_cast<void***>(cached_compositor))[2] == original_wait, "The bridge leaves OpenVR alone");
            require(attach(1, cached_compositor), "Attach the cached compositor");
            auto hooked_wait = (*static_cast<void***>(cached_compositor))[2];
            require(hooked_wait != original_wait, "Late attachment hooks cached compositor without a new host request");
            using Wait = int (*)(void*, void*, unsigned, void*, unsigned);
            require(reinterpret_cast<Wait>(hooked_wait)(cached_compositor, nullptr, 0, nullptr, 0) == 0, "Original WaitGetPoses return preserved");
            auto observed = snapshot(get);
            const auto calibration_frames=[&](const std::string& json){
                const auto start=json.find("\"eye_calibration\":{");
                require(start!=json.npos,"OpenVR calibration diagnostics present");
                return field(json.substr(start,json.find('}',start)-start),"frames");
            };
            require(observed.find("\"backend\":\"OpenVR\"") != observed.npos && calibration_frames(observed) == 1,
                "Cached WaitGetPoses activates OpenVR calibration exactly once");
            for (unsigned i = 0; i < 5; ++i) present();
            require((*static_cast<void***>(cached_compositor))[2] == hooked_wait, "Repeated host ticks do not stack hooks");
            reinterpret_cast<Wait>(hooked_wait)(cached_compositor, nullptr, 0, nullptr, 0);
            require(calibration_frames(snapshot(get)) == 2, "No duplicate observation after repeated ticks");
            reset(); present();
            require((*static_cast<void***>(cached_compositor))[2] == hooked_wait, "Device reset can reattach without stacking hooks");
            reinterpret_cast<Wait>(hooked_wait)(cached_compositor, nullptr, 0, nullptr, 0);
            require(calibration_frames(snapshot(get)) == 3, "Observation continues after device reset");
            openvr_active = true; present();
            require(loader_received == "openvr" && snapshot(get).find("\"attached\":false") != std::string::npos, "Cheeky stops when UEVR uses OpenVR");
            present(); require(snapshot(get).find("\"attached\":false") != std::string::npos, "And stays off");
            openvr_active = false; present();
            require(loader_received == "enabled", "With OpenXR it starts again");
            puts("PASS: cached OpenVR compositor late attachment");
            return 0;
        }
        CheekyUEVRStart bad; bad.abi=999; require(!start(&bad), "Runtime ABI rejection");
        command("1\n1\nget");
        require(!received.empty(), "Native-to-Lua event bridge");
        if (conflict) {
            require(received.find("Another Cheeky integration") != received.npos, "Duplicate-owner rejection visible");
            require(received.find("\"ready\":false") != received.npos, "Conflicting runtime must stay disabled");
            present=nullptr; custom=nullptr; reset=nullptr; FreeLibrary(plugin); CloseHandle(conflict);
            puts("UEVR ownership conflict test passed"); return 0;
        }
        require(received.find("\"ready\":true") != received.npos, "Renderer initialized");
        require(received.find("\"gpu_memory\":{\"supported\":true,\"scope\":\"process\"")!=received.npos,
            "Actual runtime snapshot reports process GPU memory on the render adapter");
        command("1\n79\nmark_vram_baseline");
        const auto memory_start=received.find("\"gpu_memory\":{");
        const auto memory_json=received.substr(memory_start,received.find(",\"fg\":{",memory_start)-memory_start);
        const bool memory_valid=memory_json.find("\"local\":{\"valid\":true")!=memory_json.npos;
        require(memory_json.find(memory_valid?"\"baseline\":{\"valid\":true":"\"baseline\":{\"valid\":false")!=memory_json.npos,
            "Lua baseline command reflects actual DXGI query availability");
        const auto calibration_start = received.find("\"eye_calibration\":{");
        require(calibration_start != received.npos, "Shared eye calibration diagnostics present");
        const auto calibration = received.substr(calibration_start, received.find('}', calibration_start) - calibration_start);
        require(calibration.find("\"backend\":\"Waiting for VR\"") != calibration.npos &&
            field(calibration, "graphics_api") == 0 && calibration.find("\"enabled\":false") != calibration.npos,
            "Shared eye calibration diagnostics attach with markers off: Consensus is the default");
        command("1\n80\ncalibration_enable");
        require(received.find("Guess: render order") != received.npos, "Consensus does not start markers");
        command("1\n88\nset\nEyeMarkerCalibration=true");
        command("1\n89\ncalibration_enable");
        require(received.find("Waiting for OpenVR, OpenXR or LibOVR") != received.npos, "Marker (Legacy) enables marker calibration");
        command("1\n90\ncalibration_disable");
        require(received.find("\"status\":\"Disabled\"") != received.npos, "Calibration disable command");
        command("1\n81\ncalibration_enable");
        command("1\n83\nset\nManualStereoMapping=true");
        require(received.find("\"status\":\"Disabled\"") != received.npos, "Manual mapping disables automatic calibration");
        command("1\n84\ncalibration_enable");
        require(received.find("\"status\":\"Disabled\"") != received.npos, "Manual mapping cannot enable marker calibration");
        command("1\n85\nset\nManualStereoMapping=false\nEyeCalibrationMethod=0");
        require(received.find("Waiting for OpenVR, OpenXR or LibOVR") != received.npos, "Automatic mapping resumes calibration");
        command("1\n82\ncalibration_reset");
        command("1\n86\ncalibration_recalibrate");
        require(received.find("Waiting for OpenVR, OpenXR or LibOVR") != received.npos, "Unavailable backend must not claim active calibration");
        command("1\n91\nset\nEyeMarkerCalibration=false");
        require(received.find("Guess: render order") != received.npos, "Back to Consensus stops the markers");
        if (late) {
            const auto active_hook = higher_hook ? "\"d3d12_lower_hook_active\":false" : "\"d3d12_lower_hook_active\":true";
            require(snapshot(get).find(active_hook) != std::string::npos, "Saved hook path was not applied at startup");
            command(higher_hook ? "1\n70\nset\nD3D12LowerHook=true" : "1\n70\nset\nD3D12LowerHook=false");
            require(snapshot(get).find(active_hook) != std::string::npos &&
                snapshot(get).find("\"d3d12_hook_restart_required\":true") != std::string::npos,
                "Hook toggle must save a restart request without changing live ownership");
            command(higher_hook ? "1\n71\nset\nD3D12LowerHook=false" : "1\n71\nset\nD3D12LowerHook=true");
            require(snapshot(get).find("\"d3d12_hook_restart_required\":false") != std::string::npos,
                "Restoring the active selection clears the restart request");
            if (inactive_afw) {
                present();
                require(snapshot(get).find("\"afw_experiment\":{\"enabled\":true") != std::string::npos &&
                    snapshot(get).find("\"warp_calls\":0") != std::string::npos,
                    "Inactive fixture detects AFW without executing frame warp");
                if (!dx11) require(snapshot(get).find("\"coverage_enabled\":false") != std::string::npos &&
                    snapshot(get).find("\"rendering_mode_known\":true,\"rendering_mode\":0") != std::string::npos,
                    "Native Stereo explicitly disables AFW coverage before standalone DX12 evaluation");
            }
            command("1\n2\nset\nEnabled=true\nPeripheralDlaa=false\nAutoStereoAlignment=false\nCenterMode=0\nNrEnabled=false");
            // Publish host rendering mode changes through the real adapter callback.
            verify_late_attach_test(get, command, inactive_afw ? present : nullptr,
                inactive_afw && !dx11 ? +[](unsigned mode) { rendering_mode = std::to_string(mode); } : nullptr);
            if (!late_ngx_path.empty()) require(snapshot(get).find("Active (NVIDIA cached runtime)") != std::string::npos,
                "Native and Streamline cached evaluations publish the override source");
            return 0;
        }
        if (realvr) {
            verify_realvr_test(get,command);
            return 0;
        }
        if (afw) {
            const auto publish_mode = reinterpret_cast<CheekyUEVRPublishRenderingModeFn>(GetProcAddress(runtime, "CheekyUEVR_PublishRenderingMode"));
            require(publish_mode && !publish_mode(0, 0) && !publish_mode(999, 0), "Unowned AFW mode publication rejected");
            rendering_mode = "0"; present();
            require(snapshot(get).find("\"coverage_enabled\":false") != std::string::npos &&
                snapshot(get).find("\"rendering_mode\":0") != std::string::npos, "Native Stereo restores ordinary coverage without removing hooks");
            rendering_mode = "garbage"; present();
            require(snapshot(get).find("\"coverage_enabled\":true") != std::string::npos &&
                snapshot(get).find("\"rendering_mode_known\":false") != std::string::npos, "Malformed mode retains conservative AFW coverage");
            rendering_mode = "3"; present();
            auto publish = reinterpret_cast<CheekyUEVRPublishStereoFn>(GetProcAddress(runtime, "CheekyUEVR_PublishStereo"));
            CheekyUEVRStereoProjection invalid;
            require(publish && !publish(0, &invalid) && !publish(999, &invalid), "Unowned projection publication rejected");
            invalid.abi = 9; require(!publish(1, &invalid), "Unknown projection ABI rejected");
            require(snapshot(get).find("\"projection_valid\":true") != std::string::npos, "Adapter publishes public UEVR projections");
            hmd_active = false; present();
            require(snapshot(get).find("\"projection_valid\":false") != std::string::npos, "Inactive host HMD clears projection data");
            hmd_active = true; present(); reset();
            require(snapshot(get).find("\"projection_valid\":false") != std::string::npos, "Device reset invalidates automatic coverage immediately");
            require(snapshot(get).find("\"rendering_mode_known\":false") != std::string::npos, "Device reset clears the published rendering mode");
            present();
            verify_afw_test(get, command, present);
            present = nullptr; custom = nullptr; reset = nullptr;
            FreeLibrary(plugin);
            require(snapshot(get).find("\"projection_valid\":false") != std::string::npos,
                "Adapter unload immediately suppresses cached AFW projections");
            plugin = LoadLibraryW(plugin_path.c_str()); require(plugin != nullptr, "Reload AFW adapter");
            init = reinterpret_cast<UEVR_PluginInitializeFn>(GetProcAddress(plugin, "uevr_plugin_initialize"));
            require(init(&api), "Reconnect AFW adapter");
            custom(load_event, "true"); present();
            hmd_active = false; present(); hmd_active = true;
            require(snapshot(get).find("\"projection_valid\":false") != std::string::npos,
                "Reattachment does not inherit another adapter generation's projections");
            invalid.abi = 1;
            require(!publish(1, &invalid), "Old adapter generation cannot publish after reconnect");
            require(!publish_mode(1, 0), "Old adapter cannot disable new attachment's AFW coverage");
            present();
            require(snapshot(get).find("\"projection_valid\":true") != std::string::npos,
                "Reconnected AFW adapter publishes fresh projections");
            return 0;
        }
        if (dx11) {
            command("1\n10\nset\nD3D11D3D12Transport=true");
            require(received.find("Settings applied")!=received.npos,"UEVR accepts DX11 transport");
            reset(); present();
            require(snapshot(get).find("\"D3D11D3D12Transport\":true") != std::string::npos,
                "UEVR graphics recovery preserves transport preference");
            command("1\n11\ndefaults");
            require(received.find("Settings applied")!=received.npos,"DX11 defaults remain usable");
        }
        std::uint64_t duplicate_attachment = 99;
        CheekyUEVRStart duplicate; duplicate.config_directory=config.c_str(); duplicate.attachment=&duplicate_attachment;
        require(!start(&duplicate) && duplicate_attachment==0, "Duplicate runtime attachment rejected");
        auto detach = reinterpret_cast<CheekyUEVRDetachFn>(GetProcAddress(runtime,"CheekyUEVR_Detach"));
        detach(duplicate_attachment);
        require(snapshot(get).find("\"attached\":true")!=std::string::npos,"Failed attachment cannot detach owner");
        reset();
        require(snapshot(get).find("\"processing\":false")!=std::string::npos,"Device reset pauses processing");
        present();
        require(snapshot(get).find("\"ready\":true")!=std::string::npos,"Renderer recovery");
        command("1\n2\nset\nWidth=0.65\nHeight=0.45\nEnabled=false\nEyeCalibrationContinuous=false");
        require(received.find("\"EyeCalibrationContinuous\":false") != received.npos &&
            received.find("\"continuous_validation\":true") != received.npos,
            "Auto corner calibration must keep validating while the full-search retention preference is disabled");
        require(std::abs(field(received,"Width")-0.65)<0.0001 && received.find("\"Enabled\":false") != received.npos, "Settings bridge transaction");
        const auto revision=field(received,"revision");
        command("1\n3\nset\nWidth=0.4\nHeight=nan");
        require(field(received,"revision")==revision && std::abs(field(received,"Width")-0.65)<0.0001, "Invalid transaction is atomic");
        command("1\n4\nset\nEnabled=true");
        command("1\n83\nset\nNrProcessingOrder=1\nNrWorkingScale=0.37");
        require(field(received,"NrProcessingOrder") == 1 && std::abs(field(received,"NrWorkingScale")-0.37)<0.0001,
            "Before rendering order command/acknowledgement");
        command("1\n84\nset\nNrProcessingOrder=0");
        require(field(received,"NrProcessingOrder") == 0 && std::abs(field(received,"NrWorkingScale")-0.37)<0.0001,
            "After rendering order changed working scale");
        const auto order_revision = field(received,"revision");
        const auto order_ack = field(received,"applied_request");
        for (const auto value : {"-1", "3", "1.5", "nan"}) {
            const auto invalid = std::string("1\n85\nset\nNrWorkingScale=0.5\nNrProcessingOrder=") + value;
            command(invalid.c_str());
            require(field(received,"revision") == order_revision && field(received,"applied_request") == order_ack &&
                field(received,"NrProcessingOrder") == 0 && std::abs(field(received,"NrWorkingScale")-0.37)<0.0001,
                "Invalid order command must reject the whole transaction");
        }
        command("1\n40\nset\nNrProcessingOrder=1\nNrIntensity=0.4\nNrGameWarp=false\nNrDisableEyeTracking=false\nGazeSmoothingMs=60");
        command("1\n41\ndefaults_nr");
        require(std::abs(field(received,"Width")-0.65)<0.0001 && field(received,"NrIntensity")==1 && field(received,"NrProcessingOrder")==0 && field(received,"GazeSmoothingMs")==60,
            "NR reset preserves SR and gaze");
        require(received.find("\"NrGameWarp\":true") != received.npos && received.find("\"NrDisableEyeTracking\":true") != received.npos &&
            received.find("\"NrGameResidual\":false") != received.npos, "NR reset restores a fixed warp with native detail off");
        command("1\n42\nset\nNrIntensity=0.4\nNrProcessingOrder=1");
        command("1\n43\ndefaults_gaze");
        require(std::abs(field(received,"Width")-0.65)<0.0001 && std::abs(field(received,"NrIntensity")-0.4)<0.0001 &&
            field(received,"CenterMode") == 1 && field(received,"GazeSmoothingMs") == 0,
            "Gaze reset preserves SR and NR");
        require(field(received,"NrProcessingOrder")==1, "Gaze reset changed NR order");
        require(received.find("\"EyeCalibrationContinuous\":false") != received.npos,
            "Gaze defaults must restore continuous calibration validation");
        command("1\n44\ndefaults_sr");
        require(std::abs(field(received,"Width")-0.45)<0.0001 && std::abs(field(received,"Height")-0.35)<0.0001 &&
            std::abs(field(received,"TransitionWidth")-0.08)<0.0001 && std::abs(field(received,"NrIntensity")-0.4)<0.0001,
            "SR reset preserves NR");
        require(field(received,"NrProcessingOrder")==1, "SR reset changed NR order");
        const auto reset_revision = field(received,"revision");
        command("1\n45\ndefaults_typo");
        require(field(received,"revision") == reset_revision, "Unknown reset group is atomic");
        command("1\n46\nset\nWidth=0.65\nNrIntensity=1\nNrWorkingScale=0.37\nEyeCalibrationContinuous=false");
        require(received.find("\"setting_groups\":{") != received.npos && received.find("\"nr_details\":{") != received.npos &&
            received.find("\"frame\":{") != received.npos, "Expanded diagnostic snapshot bridge");
        for (unsigned i = 0; i < 35; ++i) { Sleep(10); present(); }
        require(field(snapshot(get), "present_ms") > 0, "Host presents feed the exported frame cadence");
        if (!dx11) {
        const auto before = snapshot(get);
        ComPtr<ID3D12CommandAllocator> allocator; check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator)),"Allocator");
        ComPtr<ID3D12GraphicsCommandList> list;
        check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&list)),"List");
        D3D12_HEAP_PROPERTIES heap{}; heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{}; desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D; desc.Width=64; desc.Height=32;
        desc.DepthOrArraySize=1; desc.MipLevels=1; desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count=1;
        ComPtr<ID3D12Resource> source,destination;
        check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_SOURCE,nullptr,IID_PPV_ARGS(&source)),"Source");
        check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&destination)),"Destination");
        list->CopyResource(destination.Get(),source.Get());
        D3D12_TEXTURE_COPY_LOCATION src{},dst{}; src.pResource=source.Get(); dst.pResource=destination.Get();
        src.Type=dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        check(list->Close(),"Close list"); ID3D12CommandList* lists[]{list.Get()}; queue->ExecuteCommandLists(1,lists); wait_gpu(device.Get(),queue.Get());
        const auto after=snapshot(get);
        require(field(after,"submissions")>field(before,"submissions"),"Actual native ExecuteCommandLists observation");
        require(field(after,"copies")>=field(before,"copies")+2,"Actual native CopyResource/CopyTextureRegion observation");
        require(field(after,"submitted_copies")==field(before,"submitted_copies")+2,"Copy edges publish on submission");
        ComPtr<ID3D12CommandQueue> second_queue;
        check(device->CreateCommandQueue(&q,IID_PPV_ARGS(&second_queue)),"Second queue");
        second_queue->ExecuteCommandLists(1,lists); wait_gpu(device.Get(),second_queue.Get());
        require(field(snapshot(get),"submitted_copies")==field(after,"submitted_copies")+2,"Resubmission on a second queue retains copy edges");
        check(allocator->Reset(),"Allocator reset"); check(list->Reset(allocator.Get(),nullptr),"List reset");
        list->CopyResource(destination.Get(),source.Get()); check(list->Close(),"Close discarded list");
        const auto before_discard=field(snapshot(get),"submitted_copies");
        check(list->Reset(allocator.Get(),nullptr),"Discard unsubmitted recording"); check(list->Close(),"Close reset list");
        queue->ExecuteCommandLists(1,lists); wait_gpu(device.Get(),queue.Get());
        require(field(snapshot(get),"submitted_copies")==before_discard,"Reset discards unsubmitted copy edges");
        require(field(snapshot(get),"resets")>field(before,"resets"),"Actual command-list reset observation");
        list.Reset(); source.Reset(); destination.Reset();
        require(field(snapshot(get),"destroyed")>=field(before,"destroyed")+3,"Resource and list lifetime sentinels");
        }
        command("1\n5\nreport");
        for (int i=0;i<500 && !std::filesystem::exists(config/"CheekyFoveatedDLSS-diagnostics.json");++i) Sleep(10);
        require(std::filesystem::exists(config/"CheekyFoveatedDLSS-diagnostics.json"),"Asynchronous report");
        for (int i=0;i<500 && snapshot(get).find("\"busy\":true")!=std::string::npos;++i) Sleep(10);
        require(snapshot(get).find("\"busy\":false")!=std::string::npos,"Support ZIP worker completed");
        bool zip_found{};
        if (std::filesystem::exists(config/"support")) for (const auto& entry : std::filesystem::directory_iterator(config/"support"))
            if (entry.path().extension()==".zip" && entry.file_size()>0) zip_found=true;
        require(zip_found,"Headless report creates a support ZIP without opening applications");
        for (int i=0;i<500 && field(snapshot(get),"saved_revision")<field(snapshot(get),"revision");++i) Sleep(10);
        Settings saved; std::string error; require(read_settings_file(config/"CheekyFoveatedDLSS.ini",saved,error),"Persisted runtime config");
        require(std::abs(saved.width-0.65f)<0.0001f && saved.enabled,"Persisted configured state");
        require(!saved.eye_calibration_continuous, "Calibration policy must be saved per game");
        require(saved.nr_processing_order == NrProcessingOrder::before_upscaling && saved.nr_working_scale == 0.37f,
            "Asynchronous persistence lost NR rendering order or scale");
        // Reproduce UEVR clearing callbacks before FreeLibrary.
        present=nullptr; custom=nullptr; reset=nullptr;
        FreeLibrary(plugin);
        require(GetModuleHandleW(L"CheekyUEVRBridge.dll")==nullptr,"Thin plugin really unloads");
        require(snapshot(get).find("\"attached\":false")!=std::string::npos,"Unload detaches resident runtime");
        require(snapshot(get).find("\"processing\":false")!=std::string::npos,"Unload disables processing");
        {
            // Markers are off by default, so the status names the eye identity checks: read the switch itself.
            const auto unloaded=snapshot(get); const auto at=unloaded.find("\"eye_calibration\":{");
            require(at!=std::string::npos && unloaded.substr(at,unloaded.find('}',at)-at).find("\"enabled\":false")!=std::string::npos,
                "Unload suspends calibration without loader-lock GPU work");
        }
        plugin=LoadLibraryW(plugin_path.c_str()); require(plugin!=nullptr,"Reload plugin");
        init=reinterpret_cast<UEVR_PluginInitializeFn>(GetProcAddress(plugin,"uevr_plugin_initialize"));
        require(init(&api),"Reconnect existing runtime");
        custom(load_event, "true"); present(); command("1\n6\nget");
        require(received.find("\"attached\":true")!=received.npos && std::abs(field(received,"Width")-0.65)<0.0001,"Reload retains settings");
        require(received.find("\"EyeCalibrationContinuous\":false") != received.npos,
            "Reconnect must retain the saved calibration policy");
        require(field(received,"NrProcessingOrder")==1 && std::abs(field(received,"NrWorkingScale")-0.37)<0.0001,
            "Reconnect lost rendering order or scale");
        detach(1);
        require(snapshot(get).find("\"attached\":true")!=std::string::npos,"Stale attachment cannot detach reloaded plugin");
        puts("UEVR settings, ABI, bridge, native observation, persistence, unload/reload tests passed");
        return 0;
    } catch (const std::exception& e) { fprintf(stderr,"UEVR TEST FAILED: %s\n",e.what()); return 1; }
}
