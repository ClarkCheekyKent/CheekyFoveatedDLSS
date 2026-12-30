// Cheeky in games that UEVR turns into VR games. This DLL only connects UEVR to
// the Cheeky that setup installed: its files, its per-game switch and its
// settings folder are the ones the OpenXR layer uses in other games.
#include "runtime_api.hpp"
#include "../shared/cheeky_fg_bridge.hpp"
#include "../shared/store_games.hpp"
#include "../standalone/host_api.hpp"
#include <uevr/API.h>
#include <atomic>
#include <array>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace {
namespace companion = cheeky::companion;
const UEVR_PluginInitializeParam* api{};
CheekyUEVRStartFn runtime_start{};
CheekyUEVRDetachFn runtime_detach{};
CheekyUEVRTickFn runtime_tick{};
CheekyUEVRPublishStereoFn runtime_publish_stereo{};
CheekyUEVRPublishRenderingModeFn runtime_publish_mode{};
CheekyUEVRCommandFn runtime_command{};
CheekyUEVRSnapshotFn runtime_snapshot{}, runtime_watch{};
CheekyHostPresentMenuFn present_menu{};
CheekyHostReleaseMenuFn release_menu{};
bool menu_failed{};
std::filesystem::path executable, host_directory;
std::wstring config_directory;

std::atomic<bool> initialized{};
std::atomic<bool> should_load{};
bool callbacks_registered{}, load_attempted{}, not_installed{};
std::atomic<bool> loader_status_requested{true};
ULONGLONG next_switch_check{};
std::mutex lifecycle_mutex;
// v1 belongs to the plugin this one replaces, whose script repeats its own saved
// choice every two seconds. A copy of it left in a game's folder must not turn games off here.
constexpr char load_event[] = "cheeky.foveated_dlss.load.v2";
constexpr char load_state_event[] = "cheeky.foveated_dlss.load_state.v1";
std::uint64_t attachment{};
std::mutex commands_mutex;
std::deque<std::string> commands;
constexpr char command_event[] = "cheeky.foveated_dlss.command.v1";
constexpr char snapshot_event[] = "cheeky.foveated_dlss.snapshot.v1";

// Forward declarations
bool initialize_dll();
void detach_runtime();
void draw_menu();

void log_error(const char* text, unsigned long error = 0) {
    if (api && api->functions->log_error) api->functions->log_error(text, error);
}
// UEVR's folder for this game.
std::filesystem::path uevr_profile() {
    const auto size = api->functions->get_persistent_dir(nullptr, 0);
    if (!size || size > 32767) return {};
    std::vector<wchar_t> directory(size + 1, L'\0');
    api->functions->get_persistent_dir(directory.data(), static_cast<unsigned>(directory.size()));
    return directory.data();
}
// So that the companion lists the game, also while Cheeky is off in it.
void register_game() {
    if (const auto profile = uevr_profile(); !profile.empty()) companion::remember_uevr(executable, profile);
    companion::remember_path(executable);
}
void on_custom_event(const char* event, const char* data) {
    if (event && data && strcmp(event, load_event) == 0) {
        if (strcmp(data, "true") != 0 && strcmp(data, "false") != 0) return;
        try { // The same switch as in the companion.
            const bool on = data[0] == 't';
            const auto name = executable.filename().wstring();
            if (on) companion::set_removed(name, false);
            if (!companion::set_opted_in(name, on)) log_error("Cheeky: could not save the switch for this game");
            should_load.store(on, std::memory_order_release);
            loader_status_requested = true;
        } catch (...) {}
        return; // Never load or detach from a Lua/custom-event callback.
    }
    if (!initialized || !event || !data || strcmp(event, command_event) != 0 || strnlen_s(data, 8193) > 8192) return;
    try {
        std::lock_guard lock(commands_mutex);
        if (commands.size() < 32) commands.emplace_back(data);
    } catch (...) {}
}

std::string read_snapshot() {
    if (!runtime_snapshot) return {};
    std::string text(cheeky_uevr_message_capacity, '\0');
    if (!runtime_snapshot(text.data(), static_cast<std::uint32_t>(text.size()))) return {};
    text.resize(std::char_traits<char>::length(text.data()));
    return text;
}

void on_present() {
    if (!api) return;
    try {
        std::vector<std::string> snapshots;
        const char* loader_state{};
        std::unique_lock lifecycle(lifecycle_mutex);
        if (const auto now = GetTickCount64(); now >= next_switch_check) {
            next_switch_check = now + 1000;
            should_load.store(companion::opted_in(executable.filename().wstring()), std::memory_order_release);
            loader_status_requested = true; // A script that starts later must also hear it.
        }
        const bool requested = should_load.load(std::memory_order_acquire);
        // Cheeky supports UEVR on OpenXR only. UEVR may choose its runtime after its first frames.
        const bool openvr = api->vr && api->vr->is_openvr && api->vr->is_openvr();
        bool changed{};
        if ((!requested || openvr) && (initialized || load_attempted)) {
            detach_runtime(); load_attempted = not_installed = false; changed = true;
        } else if (requested && !openvr && !initialized && !load_attempted) {
            load_attempted = true; initialize_dll(); changed = true;
        }
        if (loader_status_requested.exchange(false) || changed)
            loader_state = !requested ? "disabled" : openvr ? "openvr" : initialized ? "enabled" : not_installed ? "not_installed" : "failed";
        if (!initialized) {
            if (requested && loader_state) snapshots.push_back(read_snapshot());
            lifecycle.unlock();
            if (loader_state) api->functions->dispatch_lua_event(load_state_event, loader_state);
            for (const auto& snapshot : snapshots)
                if (!snapshot.empty()) api->functions->dispatch_lua_event(snapshot_event, snapshot.c_str());
            return;
        }
        const auto* r = api->renderer;
        if (runtime_tick && r && attachment) runtime_tick(attachment, r->renderer_type, r->device, r->command_queue);
        if (runtime_publish_mode && attachment) {
            char value[32]{};
            if (api->vr && api->vr->get_mod_value) api->vr->get_mod_value("VR_RenderingMethod", value, sizeof(value));
            const auto mode = value[0] >= '0' && value[0] <= '3' && value[1] == '\0'
                ? static_cast<unsigned>(value[0] - '0') : UINT32_MAX;
            runtime_publish_mode(attachment, mode);
        }
        if (runtime_publish_stereo && attachment) {
            CheekyUEVRStereoProjection projection{};
            if (r && r->renderer_type == UEVR_RENDERER_D3D12 && r->device && r->command_queue &&
                    api->vr && api->vr->is_hmd_active && api->vr->is_hmd_active() &&
                    api->vr->get_ue_projection_matrix && api->vr->get_hmd_width && api->vr->get_hmd_height) {
                projection.output_width = api->vr->get_hmd_width();
                projection.output_height = api->vr->get_hmd_height();
                projection.active = 1;
                UEVR_Matrix4x4f first[2]{}, second[2]{};
                for (int eye = 0; eye < 2; ++eye) {
                    api->vr->get_ue_projection_matrix(eye, &first[eye]);
                }
                for (int eye = 0; eye < 2; ++eye) api->vr->get_ue_projection_matrix(eye, &second[eye]);
                
                if (memcmp(first, second, sizeof(first)) != 0 || projection.output_width != api->vr->get_hmd_width() ||
                        projection.output_height != api->vr->get_hmd_height()) projection.active = 0;
                memcpy(projection.matrices, first, sizeof(first));
            }
            runtime_publish_stereo(attachment, &projection);
        }
        std::deque<std::string> pending;
        { std::lock_guard lock(commands_mutex); pending.swap(commands); }
        for (const auto& command : pending) {
            if (runtime_command && attachment) runtime_command(attachment, command.c_str());
            snapshots.push_back(read_snapshot());
        }
        draw_menu();
        // The status JSON is only shown in the UEVR menu. While it is closed,
        // refresh slowly enough that Lua still sees a live host (it times out
        // after 600 frames), and refresh at once when the menu opens.
        static ULONGLONG next_snapshot{};
        static bool menu_was_open{};
        const auto now = GetTickCount64();
        const bool menu_open = !api->functions->is_drawing_ui || api->functions->is_drawing_ui();
        const bool menu_opened = menu_open && !menu_was_open;
        menu_was_open = menu_open;
        if (pending.empty() && (now >= next_snapshot || changed || menu_opened)) {
            next_snapshot = now + (menu_open ? 250 : 2000);
            snapshots.push_back(read_snapshot());
        }
        // Lua may synchronously send another command; release every plugin lock.
        lifecycle.unlock();
        if (loader_state) api->functions->dispatch_lua_event(load_state_event, loader_state);
        for (const auto& snapshot : snapshots)
            if (!snapshot.empty()) api->functions->dispatch_lua_event(snapshot_event, snapshot.c_str());
    } catch (...) { if (api->functions->log_error) api->functions->log_error("Cheeky UEVR callback failed"); }
}

void on_device_reset() {
    std::lock_guard lifecycle(lifecycle_mutex);
    if (release_menu) release_menu(); // It holds the swap chain's buffers.
    if (runtime_tick && attachment) runtime_tick(attachment, 0, nullptr, nullptr);
}

template<class T> bool load_export(HMODULE dll, const char* name, T& out) {
    out = reinterpret_cast<T>(GetProcAddress(dll, name)); return out != nullptr;
}

// The menu of Cheeky's other versions, opened with F8. Its DLL stays until the game exits.
void draw_menu() {
    const auto* r = api->renderer;
    if (menu_failed || !r || !r->swapchain || !attachment) return;
    if (!present_menu) {
        menu_failed = true;
        const auto host = LoadLibraryExW((host_directory / L"CheekyFoveatedDLSSHost.dll").c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        HMODULE pinned{};
        if (!host || !load_export(host, "CheekyHost_PresentMenu", present_menu) || !load_export(host, "CheekyHost_ReleaseMenu", release_menu) ||
            !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(present_menu), &pinned)) {
            const auto error = GetLastError();
            present_menu = nullptr; release_menu = nullptr;
            log_error("Cheeky: cannot load the F8 menu (error %lu). Install Cheeky again with CheekyCompanionSetup.exe.", error);
            return;
        }
        menu_failed = false;
    }
    CheekyHostMenu menu;
    menu.swapchain = r->swapchain; menu.queue = r->renderer_type == UEVR_RENDERER_D3D12 ? r->command_queue : nullptr;
    menu.attachment = attachment; menu.command = runtime_command; menu.snapshot = runtime_snapshot; menu.watch = runtime_watch;
    menu.config_directory = config_directory.c_str(); menu.name = "UEVR";
    if (!present_menu(&menu)) menu_failed = true;
}

// Load into local pointers first: a missing export must never leave dangling globals.
bool initialize_dll() {
    if (initialized || !api) return initialized;
    try {
        const auto layer = companion::layer_directory();
        host_directory = layer / L"Host";
        const auto runtime_path = host_directory / L"CheekyFoveatedDLSSRuntime.dll";
        std::error_code missing;
        not_installed = layer.empty() || !std::filesystem::is_regular_file(runtime_path, missing);
        if (not_installed) {
            log_error("Cheeky is not installed on this PC. Install Cheeky Companion with CheekyCompanionSetup.exe.");
            return false;
        }
        register_game(); // Now surely one that is played with UEVR.
        companion::carry_over_settings(executable, uevr_profile());
        config_directory = companion::config_directory(executable).wstring();
        if (config_directory.empty()) return false;
        struct Library {
            HMODULE value;
            ~Library() { if (value) FreeLibrary(value); }
        } dll{LoadLibraryExW(runtime_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)};
        if (!dll.value) {
            log_error("Cheeky: cannot load its runtime (error %lu). Install Cheeky again with CheekyCompanionSetup.exe.", GetLastError());
            return false;
        }
        CheekyUEVRStartFn start_fn{};
        CheekyUEVRDetachFn detach_fn{};
        CheekyUEVRTickFn tick_fn{};
        CheekyUEVRCommandFn command_fn{};
        CheekyUEVRSnapshotFn snapshot_fn{};
        if (!load_export(dll.value, "CheekyUEVR_Start", start_fn) ||
            !load_export(dll.value, "CheekyUEVR_Detach", detach_fn) ||
            !load_export(dll.value, "CheekyUEVR_Tick", tick_fn) ||
            !load_export(dll.value, "CheekyUEVR_Command", command_fn) ||
            !load_export(dll.value, "CheekyUEVR_Snapshot", snapshot_fn)) return false;
        HMODULE pinned{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(start_fn), &pinned)) return false;
        runtime_start = start_fn; runtime_detach = detach_fn; runtime_tick = tick_fn;
        runtime_command = command_fn; runtime_snapshot = snapshot_fn;
        load_export(dll.value, "CheekyRuntime_Watch", runtime_watch);
        load_export(dll.value, "CheekyUEVR_PublishStereo", runtime_publish_stereo);
        load_export(dll.value, "CheekyUEVR_PublishRenderingMode", runtime_publish_mode);
        const auto* r = api->renderer;
        CheekyUEVRStart start{};
        start.config_directory = config_directory.c_str(); start.renderer = r->renderer_type;
        start.device = r->device; start.queue = r->command_queue; start.attachment = &attachment;
        initialized = runtime_start(&start);
        if (!initialized) {
            if (attachment) runtime_detach(attachment);
            attachment = 0;
            log_error("Cheeky's runtime could not start; see CheekyFoveatedDLSS-UEVR.log in its settings folder for this game.");
            // Keep pinned snapshot exports available so Lua can show the failure.
        }
        return initialized;
    } catch (...) {
        if (runtime_detach && attachment) runtime_detach(attachment);
        attachment = 0; initialized = false; return false;
    }
}

void detach_runtime() {
    if (release_menu) release_menu();
    present_menu = nullptr; release_menu = nullptr; menu_failed = false;
    if (runtime_detach && attachment) runtime_detach(attachment);
    attachment = 0;
    initialized = false;
    runtime_start = nullptr; runtime_detach = nullptr; runtime_tick = nullptr;
    runtime_publish_stereo = nullptr; runtime_publish_mode = nullptr;
    runtime_command = nullptr; runtime_snapshot = runtime_watch = nullptr;
    std::lock_guard lock(commands_mutex);
    commands.clear();
    // Hook code stays pinned until application exit; this is a detach, not an unload.
}
}

extern "C" __declspec(dllexport) void uevr_plugin_required_version(UEVR_PluginVersion* version) {
    if (version) *version = {UEVR_PLUGIN_VERSION_MAJOR, UEVR_PLUGIN_VERSION_MINOR, UEVR_PLUGIN_VERSION_PATCH};
}

extern "C" __declspec(dllexport) bool uevr_plugin_initialize(const UEVR_PluginInitializeParam* input) {
    if (!input || !input->version || input->version->major != UEVR_PLUGIN_VERSION_MAJOR ||
        input->version->minor < UEVR_PLUGIN_VERSION_MINOR || !input->functions || !input->callbacks || !input->renderer) return false;
    
    if (!input->functions->get_persistent_dir || !input->functions->dispatch_lua_event || !input->functions->remove_callback ||
        !input->callbacks->on_present || !input->callbacks->on_device_reset || !input->callbacks->on_custom_event) return false;

    if (callbacks_registered) return true;
    api = input;
    try { executable = companion::module_file(); } catch (...) { return false; }

    // Register UEVR callbacks right away so custom events can be captured immediately
    const bool a = api->callbacks->on_present(on_present);
    const bool b = api->callbacks->on_device_reset(on_device_reset);
    const bool c = api->callbacks->on_custom_event(on_custom_event);

    if (!a || !b || !c) {
        if (a) api->functions->remove_callback(reinterpret_cast<void*>(&on_present));
        if (b) api->functions->remove_callback(reinterpret_cast<void*>(&on_device_reset));
        if (c) api->functions->remove_callback(reinterpret_cast<void*>(&on_custom_event));
        return false;
    }

    callbacks_registered = true;
    try {
        // New games show up in the companion, turned off, the first time UEVR starts with them.
        if (companion::is_unreal_game(executable) && !companion::is_removed(executable.filename().wstring())) {
            register_game();
            companion::bind_current_store_game(executable);
        }
        if (const auto old = GetModuleHandleW(L"CheekyFoveatedDLSS.dll"); old && GetProcAddress(old, "uevr_plugin_initialize"))
            log_error("Cheeky: its old UEVR plugin CheekyFoveatedDLSS.dll is also in UEVR's plugins folder. Remove it, or press Set up for UEVR in Cheeky Companion.");
    } catch (...) {}
    return true;
}

BOOL APIENTRY DllMain(HMODULE self, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(self); }
    // UEVR removes callbacks before unloading the adapter. Only the runtime's
    // loader-lock-safe atomic detach is allowed here: no mutexes or host logging.
    if (reason == DLL_PROCESS_DETACH && runtime_detach) runtime_detach(attachment);
    return TRUE;
}
