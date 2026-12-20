// Cheeky Companion: turns Cheeky on for OpenXR games and changes its settings
// from the desktop, live while a game runs. The layout follows Sim-QVFR's
// launcher by Williem3; see THIRD-PARTY.txt.
#include "resources.h"
#include "ui/canvas.hpp"
#include "ui/view.hpp"
#include "dlss_versions.hpp"
#include "nvidia_files.hpp"
#include "worker.hpp"
#include "launch.hpp"
#include "support.hpp"
#include "native_vr.hpp"
#include "updates.hpp"
#include "auto_inject_run.hpp"
#include "game_picker.hpp"
#include "../uevr/support_bundle.hpp"
#include <commdlg.h>
#include <dwmapi.h>
#include <memory>
#include <shellapi.h>
#include <windowsx.h>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")

namespace {
using namespace cheeky::companion;
using namespace cheeky::companion::ui;
namespace t = cheeky::companion::ui::tokens;
namespace native_vr = cheeky::native_vr;

constexpr wchar_t window_class[] = L"CheekyCompanion";
constexpr UINT worker_message = WM_APP + 1, download_message = WM_APP + 2, show_message = WM_APP + 3, launch_message = WM_APP + 4,
    finding_message = WM_APP + 5, check_message = WM_APP + 6, report_message = WM_APP + 7, layer_message = WM_APP + 8,
    progress_message = WM_APP + 9, license_message = WM_APP + 10, look_message = WM_APP + 11, update_message = WM_APP + 12,
    opencomposite_message = WM_APP + 13, uevr_message = WM_APP + 14, native_vr_message = WM_APP + 15, auto_message = WM_APP + 16, picker_message = WM_APP + 17;

// What a game's files say about it.
struct Details {
    std::filesystem::path icon_path, dlss_path; // Looked at, or being looked at.
    std::shared_ptr<const Picture> icon;
    DlssFiles dlss;
    bool searching{}, seen_running{}, show_all{};
    Seen ray_reconstruction{}, dx11{}, hdr{}; // While it runs, or the last time it did.
    bool no_dlss() const { return dlss.state == GameDlss::none && !seen_running; }
};

// What was wrong with a game's setup, and what it was then.
struct Checked { SetupCheck setup; std::vector<Problem> problems; };
struct Download { std::atomic<std::uint32_t> done; std::atomic<bool> cancel; };
struct Looked { std::optional<Release> newest; std::string error; bool test_versions{}; FileVersion opencomposite{}; };
struct Updated { std::filesystem::path installer; std::string error; };
// What UEVR's folder looks like, and the choices on the page that sets it up.
struct UevrLook { bool asked{}; UevrState state{}; std::vector<UevrGame> games; std::vector<std::filesystem::path> old; };
struct UevrSetup {
    struct Choice { UevrGame game; std::wstring name; bool add{}; };
    UevrLook look;
    std::vector<Choice> games; // Those not on the list.
    bool remove_old{true};
};
// The Auto Inject page of one game, with its choices until Enable, Save or Cancel.
struct AutoInjectSetup {
    std::wstring executable, name;
    auto_inject::Plan plan;
    std::vector<std::wstring> injectors, labels; // Known injectors, and what the list shows for each.
    std::vector<std::wstring> others, other_names; // Games to copy from.
    int editing{-1}; // The step whose text is being typed.
    std::size_t caret{};
    std::wstring problem; // Why Enable or Save did not close the page.
    bool set_up{}; // Saved before: the page saves, and keeps whether it is on.
};
// Auto Inject at work after Launch, or how it ended.
struct AutoRun {
    std::wstring executable;
    std::shared_ptr<std::atomic<bool>> cancel;
    unsigned id{};
    cheeky::companion::auto_inject::Progress progress;
    bool finished{};
    bool busy() const { return !finished; }
};
struct AutoMessage { unsigned id; cheeky::companion::auto_inject::Progress progress; };
struct PickerResult {
    std::shared_ptr<std::atomic<bool>> scan;
    std::vector<InstalledGame> games;
    bool failed{};
};
struct Report { bool issue{}; CheekyRuntimeHost host{}; SupportZip zip; std::string error; };
struct NativeVrResult { std::filesystem::path program; NativeVrChange change{}; DWORD error{}; std::wstring forget; };

struct App : View {
    HWND window{};
    Canvas window_canvas;
    std::unique_ptr<Worker> worker;
    std::unique_ptr<Inspector> inspector;
    std::map<std::wstring, Details> details; // By executable name.
    std::vector<Game> games;
    std::wstring selected;
    bool loaded{}, prefer_openxr{};
    VulkanProfile vulkan_profile{VulkanProfile::ready};
    std::array<std::shared_ptr<Download>, nvidia_file_count> downloads; // While a file is on its way.
    std::array<std::wstring, nvidia_file_count> download_errors;
    std::array<bool, nvidia_file_count> just_downloaded{}; // Until the page or the game is left.
    bool layer_off{}, layer_busy{}; // By the user's own switch; being changed in Windows.
    LayerState windows_layer{LayerState::on};
    bool layer_on() const { return !layer_off && windows_layer == LayerState::on; }
    std::array<FoundFile, nvidia_file_count> files; // NVIDIA's, for the selected game.
    std::uint64_t last_edit{};
    std::uint64_t launched{}; // Tick count.
    std::wstring launching;   // A game being started.
    std::wstring asking;      // One that Cheeky cannot load in yet, so Launch asks first.
    std::unique_ptr<Checked> checked; // Null: not known yet.
    std::uint64_t checked_at{};
    bool checking{}, reporting{};
    std::wstring report_error;
    float rail_scroll{}, rail_scroll_max{};
    bool reveal_selected_game{};
    std::optional<Release> newest; // Only when it is newer than this one.
    FileVersion skipped{};
    bool looking{}, looked{}, test_versions{};
    std::wstring look_error, update_error;
    FileVersion opencomposite{}; // The newest one.
    std::wstring swapper; // What opens DLSS Swapper, if it is installed.
    bool composing{};            // Being put in a game, or taken out.
    std::shared_ptr<Download> update; // While it is on its way.
    UevrState in_uevr{};
    bool looking_at_uevr{}, uevr_asked{};
    std::unique_ptr<UevrSetup> uevr_setup; // Its page is open.
    std::unique_ptr<AutoInjectSetup> auto_setup; // Its page is open.
    GamePicker picker;
    std::shared_ptr<std::atomic<bool>> picker_scan;
    std::optional<AutoRun> auto_run;
    unsigned auto_runs{};

    App() : View(window_canvas) {}
    void redraw() override { InvalidateRect(window, nullptr, FALSE); }
    void set_value(const char* key, double value) override;
    void send(const std::string& command, const std::string& payload = {}) override;
    void go(Page, const wchar_t* heading = L"") override;
    bool nr_found() const override { return !files[dlss5_file].path.empty(); }
    void set_details(bool on) override;
} app;

// ---- Actions ----
const Game* current_game() {
    for (const auto& game : app.games) if (game.executable == app.selected) return &game;
    return nullptr;
}
void fail(const char* message) { app.message = message; app.failed = true; app.redraw(); }
void check_setup();
void App::go(Page page, const wchar_t* heading) {
    if (!page_available(page)) return;
    if (page != app.open_page) app.just_downloaded = {};
    app.uevr_setup.reset();
    app.auto_setup.reset();
    if (app.picker.open) app.picker.cancel(app);
    app.open_page = page; app.scroll = 0; app.popup = {}; app.jump = heading;
    app.worker->watch(app.wants_numbers());
    check_setup();
    app.redraw();
}
void App::set_details(bool on) {
    const DWORD value = on;
    RegSetKeyValueW(HKEY_CURRENT_USER, app_key, L"DetailedStats", REG_DWORD, &value, sizeof(value));
    show_details = on;
    redraw();
}
void load_details() {
    DWORD value{}, bytes = sizeof(value);
    app.show_details = RegGetValueW(HKEY_CURRENT_USER, app_key, L"DetailedStats", RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS && value;
    bytes = sizeof(value);
    app.test_versions = RegGetValueW(HKEY_CURRENT_USER, app_key, L"TestVersions", RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS && value;
    app.skipped = parse_version(narrow(registry_text(HKEY_CURRENT_USER, app_key, L"SkippedVersion")));
}
void refresh_shown() {
    const auto found = app.details.find(app.selected);
    const auto* game = current_game();
    const bool uevr = game && !game->uevr.empty();
    const bool quad_publication_game = game != nullptr, native = game && game->native_vr;
    if (found == app.details.end()) { app.update_shown({.uevr = uevr, .quad_publication_game = quad_publication_game, .native_vr = native}); return; }
    const auto& details = found->second;
    app.update_shown({details.ray_reconstruction, details.dx11, details.hdr, (details.dlss.parts & dlss_ray_reconstruction) != 0, details.no_dlss(), details.show_all, uevr, quad_publication_game, native});
}
void search_dlss(bool again) {
    const auto* game = current_game();
    if (!game || game->inspection_path().empty()) return;
    auto& details = app.details[game->executable];
    if (details.searching) return;
    details.dlss_path = game->inspection_path();
    details.searching = true;
    if (!game->awaiting_openxr()) details.show_all = dlss_flag(game->executable, L"ShowAll");
    if (again) set_dlss_flag(game->executable, L"SeenRunning", false);
    details.seen_running = dlss_flag(game->executable, L"SeenRunning");
    const auto seen = [&](const wchar_t* name) { return static_cast<Seen>(std::min<DWORD>(dlss_number(game->executable, name), static_cast<DWORD>(Seen::yes))); };
    details.ray_reconstruction = seen(L"RayReconstruction");
    details.dx11 = seen(L"Dx11");
    details.hdr = seen(L"Hdr");
    if (game->awaiting_openxr()) app.inspector->store_folder(game->executable, game->install_folder);
    else app.inspector->dlss(game->path, again);
    app.redraw();
}
void inspect_games() {
    for (const auto& game : app.games) {
        if (game.inspection_path().empty()) continue;
        auto& details = app.details[game.executable];
        if (!game.path.empty() && details.icon_path != game.path) { details.icon_path = game.path; app.inspector->icon(game.path); }
        if (game.executable == app.selected && details.dlss_path != game.inspection_path()) search_dlss(false);
    }
}
void receive_finding(std::unique_ptr<Finding> finding) {
    auto& details = app.details[finding->executable];
    if (finding->dlss) {
        if (finding->dlss->state != details.dlss.state) app.popup = {}; // Its choices may have changed.
        details.dlss = std::move(*finding->dlss);
        app.swapper = std::move(finding->swapper);
        details.searching = false;
        check_setup();
    } else details.icon = std::move(finding->icon);
    app.redraw();
}
void open_swapper() {
    const auto open = [](const std::wstring& target, const std::wstring& folder) {
        return reinterpret_cast<INT_PTR>(ShellExecuteW(app.window, L"open", target.c_str(), nullptr, folder.empty() ? nullptr : folder.c_str(), SW_SHOWNORMAL)) > 32;
    };
    const bool program = !app.swapper.empty() && !app.swapper.starts_with(L"shell:");
    if (app.swapper.empty() || (!open(app.swapper, program ? std::filesystem::path(app.swapper).parent_path().wstring() : std::wstring{}) && GetLastError() != ERROR_CANCELLED))
        open(swapper_page, {});
}
void set_show_all(const std::wstring& executable, bool on) {
    set_dlss_flag(executable, L"ShowAll", on);
    app.details[executable].show_all = on;
    app.redraw();
}
void select_game(const std::wstring& executable) {
    if (app.selected == executable) return;
    app.selected = executable;
    const auto* game = current_game();
    app.prefer_openxr = game && prefers_openxr_launch(*game);
    remember_selected_game(executable);
    app.reveal_selected_game = true;
    app.just_downloaded = {};
    app.loaded = app.failed = false;
    app.values.clear(); app.rates.clear(); app.status = {}; app.popup = {}; app.scroll = 0;
    app.checked.reset(); app.report_error.clear();
    app.worker->select(executable);
    search_dlss(false); // Quick unless the game's files changed since the last time.
    check_setup();
    app.redraw();
}
void App::set_value(const char* key, double value) {
    if (!app.loaded || value_of(app.values, key) == value) return;
    app.values[key] = value;
    refresh_shown();
    char text[32]{};
    sprintf_s(text, "%.5g", value);
    app.last_edit = app.worker->edit(app.selected, key, text);
    app.redraw();
}
void App::send(const std::string& command, const std::string& payload) { app.last_edit = app.worker->command(app.selected, command, payload); app.redraw(); }
void toggle_game(const Game& game) {
    const bool changed = game.awaiting_openxr() ? set_store_game_enabled(game.executable, !game.enabled)
        : set_opted_in(game.executable, !game.enabled);
    if (!changed) { fail("Could not change this game"); return; }
    app.vulkan_profile = sync_vulkan_profile();
    for (auto& entry : app.games) if (entry.executable == game.executable) entry.enabled = !game.enabled;
    app.worker->refresh();
    app.redraw();
}
// Runs this program again as an administrator for one fixed task (see wWinMain)
// and waits for it. Not for the window's thread.
DWORD run_elevated(const std::wstring& arguments, HWND window) {
    const auto program = module_file();
    DWORD result = ERROR_GEN_FAILURE;
    SHELLEXECUTEINFOW run{sizeof(run)};
    run.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC; run.hwnd = window; run.lpVerb = L"runas";
    run.lpFile = program.c_str(); run.lpParameters = arguments.c_str(); run.nShow = SW_HIDE;
    if (!ShellExecuteExW(&run)) return GetLastError();
    if (const Handle process(run.hProcess); process) {
        WaitForSingleObject(process.value, INFINITE);
        GetExitCodeProcess(process.value, &result);
    }
    return result;
}
void read_layer() { app.layer_off = layer_off(); app.windows_layer = windows_layer(); }
// First for this user, which always works, then in Windows, where other tools
// see it too. If permission is refused there, off still holds in every game.
void set_layer(bool on) {
    if (app.layer_busy) return;
    read_layer();
    if (app.windows_layer == LayerState::missing) { app.go(Page::diagnostics); return; }
    if (!set_layer_off(!on)) { fail("Could not change the OpenXR layer"); return; }
    app.vulkan_profile = sync_vulkan_profile();
    read_layer();
    app.layer_busy = true;
    app.redraw();
    std::thread([on, window = app.window] {
        auto result = set_windows_layer(on);
        if (result == ERROR_ACCESS_DENIED) result = run_elevated(on ? L"--layer on" : L"--layer off", window);
        PostMessageW(window, layer_message, result, 0);
    }).detach();
}
void layer_result(DWORD result) {
    app.layer_busy = false;
    read_layer();
    app.vulkan_profile = sync_vulkan_profile();
    app.checked_at = 0;
    check_setup();
    app.redraw();
    if (result != ERROR_SUCCESS && result != ERROR_CANCELLED)
        MessageBoxW(app.window, (L"Windows could not change the OpenXR layer (error " + std::to_wstring(result) + L").").c_str(), L"Cheeky Companion", MB_ICONWARNING);
}
// UEVR starts Cheeky without the layer.
bool held_off(const Game& game) { return !app.layer_on() && game.uevr.empty() && !game.native_vr; }
std::filesystem::path choose_file(const wchar_t* title, const wchar_t* filter, const std::wstring& name = {}) {
    std::vector<wchar_t> path(32768);
    std::copy(name.begin(), name.end(), path.begin());
    OPENFILENAMEW dialog{sizeof(dialog)};
    dialog.hwndOwner = app.window; dialog.lpstrFilter = filter; dialog.lpstrFile = path.data(); dialog.nMaxFile = static_cast<DWORD>(path.size());
    dialog.lpstrTitle = title; dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY | OFN_EXPLORER;
    return GetOpenFileNameW(&dialog) ? std::filesystem::path(path.data()) : std::filesystem::path{};
}
// Adds a program to the list, or finds it there, and turns it on.
void include_game(const std::filesystem::path& chosen) {
    const auto real = real_program(chosen); // Cheeky runs in the game, not in its launcher.
    const auto& path = real.empty() ? chosen : real;
    if (!real.empty()) remember_folder(launchers_key, real, chosen);
    const auto name = lower(path.filename().wstring());
    if (!set_opted_in(name, true)) { fail("Could not add this program"); return; }
    set_removed(name, false);
    remember_path(path);
    app.vulkan_profile = sync_vulkan_profile();
    const auto listed = std::find_if(app.games.begin(), app.games.end(), [&](const Game& game) { return game.executable == name; });
    if (listed == app.games.end()) {
        app.games.push_back({name, display_name(name), true, 0, path, uevr_profile(name)});
        app.games.back().read_native_vr();
    } else {
        listed->enabled = true; listed->path = path; listed->read_native_vr();
    }
    app.uevr_setup.reset();
    select_game(name);
    inspect_games();
    app.worker->refresh();
}
void forget_game(const std::wstring& executable) {
    if (!remove_game(executable)) { fail("Could not remove this game"); return; }
    app.vulkan_profile = sync_vulkan_profile();
    std::size_t at = 0;
    while (at < app.games.size() && app.games[at].executable != executable) ++at;
    if (at < app.games.size()) app.games.erase(app.games.begin() + at);
    if (app.selected == executable) select_game(app.games.empty() ? std::wstring{} : app.games[std::min(at, app.games.size() - 1)].executable);
    app.worker->refresh();
    app.redraw();
}
void change_game_proxies(std::vector<std::filesystem::path> programs, NativeVrChange change, std::wstring forget = {});

// Clean up the game's loader before dropping it from the list.
void ask_to_remove(const std::wstring& executable) {
    const auto listed = std::find_if(app.games.begin(), app.games.end(), [&](const Game& game) { return game.executable == executable; });
    if (listed == app.games.end() || app.composing) return;
    auto programs = native_vr_registry_paths();
    std::erase_if(programs, [&](const auto& program) { return lower(program.filename().wstring()) != executable; });
    if (listed->native_vr && !native_vr_tracked(listed->path)) programs.push_back(listed->path);
    const auto text = L"Remove " + listed->name + L" from the list?\n\nCheeky turns off for this game. Its settings are kept, so adding it again brings them back." +
        (!programs.empty() ? L"\n\nCompanion will also remove the Native VR Proxy. Close the game before continuing."
                           : listed->pid ? L"\n\nThe game is running, and keeps Cheeky until you close it." : L"");
    if (MessageBoxW(app.window, text.c_str(), L"Cheeky Companion", MB_ICONQUESTION | MB_YESNO) != IDYES) return;
    if (programs.empty()) forget_game(executable);
    else change_game_proxies(std::move(programs), NativeVrChange::remove, executable);
}
void add_game() {
    if (app.picker.open) return;
    if (app.picker_scan) app.picker_scan->store(true);
    app.uevr_setup.reset();
    app.auto_setup.reset();
    app.popup = {};
    app.picker.games.clear();
    app.picker.loading = true;
    app.picker.scan_failed = false;
    app.picker.begin(app);
    app.picker_scan = std::make_shared<std::atomic<bool>>(false);
    std::thread([window = app.window, scan = app.picker_scan, library = app.games] {
        const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        auto result = std::make_unique<PickerResult>();
        result->scan = scan;
        try { result->games = find_installed_games(*scan, library); }
        catch (...) { result->failed = true; }
        if (SUCCEEDED(initialized)) CoUninitialize();
        if (!scan->load() && PostMessageW(window, picker_message, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
    }).detach();
}
void receive_picker(std::unique_ptr<PickerResult> result) {
    if (result->scan != app.picker_scan || !app.picker.open) return;
    app.picker.loading = false;
    app.picker.scan_failed = result->failed;
    app.picker.games = std::move(result->games);
    app.redraw();
}
bool include_installed(const InstalledGame& installed) {
    const auto& record = installed.game;
    if (already_added(record, app.games)) return true;
    if (!add_store_game(record, installed.uevr)) { fail("Could not add this game"); return false; }
    const auto name = record.program.empty() ? store_selection(record.target) : lower(record.program.filename().wstring());
    auto& details = app.details[name];
    details.icon = installed.icon;
    auto& game = app.games.emplace_back(Game{name, record.title, true, 0, record.program, uevr_profile(name), false, false, record.target, record.folder});
    if (!game.awaiting_openxr()) game.read_native_vr();
    select_game(name);
    app.worker->refresh();
    return true;
}
void include_picker_games(const std::set<std::size_t>& selected) {
    bool done = true;
    for (const auto index : selected)
        if (index < app.picker.games.size()) done = include_installed(app.picker.games[index]) && done;
    app.vulkan_profile = sync_vulkan_profile();
    if (done) app.picker.cancel(app);
    else MessageBoxW(app.window, L"Companion could not add one or more of the selected games.", L"Add games", MB_ICONWARNING);
}
void browse_game() {
    const auto path = choose_file(L"Choose the game's program", L"Programs (*.exe)\0*.exe\0");
    if (path.empty()) return;
    const auto real = real_program(path);
    const auto& program = real.empty() ? path : real;
    const auto waiting = current_game();
    if (!app.picker.open && waiting && waiting->awaiting_openxr()) {
        const auto record = store_game_for(waiting->executable);
        if (!record || (!same_store_install(*record, program) &&
            (record->family.empty() || lower(record->target) != lower(L"shell:AppsFolder\\" + xbox_app_id(program))))) {
            MessageBoxW(app.window, L"Choose a program inside this game's installation folder.", L"Add games", MB_ICONINFORMATION);
            return;
        }
        auto resolved = *record;
        resolved.program = program;
        const auto profiles = scan_uevr(uevr_root());
        const auto* uevr = find_store_uevr(resolved, profiles);
        if (!add_store_game(resolved, uevr ? uevr->profile : std::filesystem::path{})) { fail("Could not use this program"); return; }
        app.vulkan_profile = sync_vulkan_profile();
        app.worker->refresh();
        return;
    }

    // A manually selected launcher still gets its storefront target when the installed list knows it.
    const InstalledGame* candidate{};
    for (const auto& installed : app.picker.games) {
        if (!same_store_install(installed.game, program)) continue;
        if (candidate) { candidate = nullptr; break; }
        candidate = &installed;
    }
    if (candidate) {
        auto installed = *candidate;
        installed.game.program = program;
        if (include_installed(installed)) app.picker.cancel(app);
        return;
    }

    include_game(path);
    app.picker.cancel(app);
    if (const auto* game = current_game(); game && !game->native_vr && !other_cheeky(game->path).empty()) app.go(Page::diagnostics);
}
// Windows or Steam can take a moment to answer, so this never waits for them.
// Folder evidence is enough for an offer. Launch prompts still use the identified runtime.
bool not_ready(const Game& game, bool show_folder_offer = false) {
    const auto& vr = app.details[game.executable].dlss.vr;
    return !game.native_vr && !game.pid && game.enabled && game.uevr.empty() &&
        vr.prompt_for_opencomposite(show_folder_offer && game.awaiting_openxr(), app.prefer_openxr);
}
bool starting(const std::wstring& executable) { return app.launching == executable && GetTickCount64() - app.launched < 45000; }
// Asks where the game is when that is not known. False: not found.
bool locate_game(const std::wstring& executable) {
    std::error_code error;
    if (const auto known = known_path(executable); known.empty() || !std::filesystem::exists(known, error)) {
        const auto path = choose_file((L"Where is " + executable + L"?").c_str(), L"Programs (*.exe)\0*.exe\0", executable);
        if (path.empty()) return false;
        if (lower(path.filename().wstring()) != executable) { fail("That is a different program. Use Add game for it."); return false; }
        remember_path(path);
    }
    return true;
}
void launch_game(const std::wstring& executable) {
    if (starting(executable) || (!store_game_for(executable) && !locate_game(executable))) return;
    app.launching = executable; app.launched = GetTickCount64();
    app.redraw();
    std::thread([executable, window = app.window] {
        const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        sync_vulkan_profile();
        auto problem = std::make_unique<std::wstring>(launch(executable));
        if (SUCCEEDED(initialized)) CoUninitialize();
        if (PostMessageW(window, launch_message, 0, reinterpret_cast<LPARAM>(problem.get()))) problem.release();
    }).detach();
}
void launch_result(std::unique_ptr<std::wstring> problem) {
    if (problem->empty()) return;
    app.launching.clear();
    app.redraw();
    MessageBoxW(app.window, problem->c_str(), L"Cheeky Companion", MB_ICONINFORMATION);
}
void open_folder(const std::filesystem::path& folder) {
    std::error_code ignored;
    std::filesystem::create_directories(folder, ignored);
    ShellExecuteW(app.window, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}
// ---- NVIDIA's files ----
void start_download(NvidiaFileId id) {
    if (app.downloads[id]) return;
    app.downloads[id] = std::make_shared<Download>();
    app.download_errors[id].clear();
    app.redraw();
    std::thread([id, state = app.downloads[id], window = app.window] {
        std::string error;
        try {
            download(nvidia_files[id], state->cancel, [&, shown = 0U](std::uint32_t done) mutable {
                state->done = done;
                if (const auto percent = static_cast<unsigned>(std::uint64_t{done} * 100 / nvidia_files[id].library.packed); percent != shown) { shown = percent; PostMessageW(window, progress_message, 0, 0); }
            });
        } catch (const DownloadCancelled&) { error = "cancelled"; }
        catch (const std::exception& problem) { error = problem.what(); }
        auto result = std::make_unique<std::string>(std::move(error));
        if (PostMessageW(window, download_message, id, reinterpret_cast<LPARAM>(result.get()))) result.release();
    }).detach();
}
void downloaded(NvidiaFileId id, std::unique_ptr<std::string> error) {
    const bool cancelled = app.downloads[id] && app.downloads[id]->cancel;
    app.downloads[id].reset();
    if (!error->empty() && !cancelled) app.download_errors[id] = wide(*error);
    app.just_downloaded[id] = error->empty();
    // A game that looked for the DLSS 5 file earlier looks again.
    if (error->empty() && id == dlss5_file) for (const auto& game : app.games) if (game.pid) app.worker->command(game.executable, "retry_nr");
    app.worker->refresh();
    app.redraw();
}
void show_license(NvidiaFileId id) {
    std::thread([id, window = app.window] {
        auto error = std::make_unique<std::string>();
        try { ShellExecuteW(window, L"open", get_license(nvidia_files[id]).c_str(), nullptr, nullptr, SW_SHOWNORMAL); return; }
        catch (const std::exception& problem) { *error = problem.what(); }
        if (PostMessageW(window, license_message, id, reinterpret_cast<LPARAM>(error.get()))) error.release();
    }).detach();
}

// ---- Updates ----
void look_for_update() {
    if (app.looking || app.update) return;
    app.looking = true;
    app.redraw();
    std::thread([test_versions = app.test_versions, window = app.window] {
        auto result = std::make_unique<Looked>();
        result->test_versions = test_versions;
        try { result->newest = newest_release(fetch_releases(), test_versions); }
        catch (const std::exception& problem) { result->error = problem.what(); }
        try {
            if (const auto newest = find_opencomposite()) result->opencomposite = newest->version;
        } catch (const std::exception&) {} // The next check finds it.
        if (PostMessageW(window, look_message, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
    }).detach();
}
void receive_look(std::unique_ptr<Looked> result) {
    app.looking = false; app.looked = true;
    app.look_error = wide(result->error);
    if (result->opencomposite != FileVersion{}) { app.opencomposite = result->opencomposite; search_dlss(false); } // Its builds may be in a game.
    app.update_error.clear();
    if (result->error.empty()) app.newest.reset(); // Otherwise what was found before still holds.
    if (result->newest && result->newest->version > parse_version(CHEEKY_VERSION)) app.newest = std::move(result->newest);
    if (result->test_versions != app.test_versions) look_for_update(); // Changed meanwhile.
    app.redraw();
}
void set_test_versions(bool on) {
    const DWORD value = on;
    RegSetKeyValueW(HKEY_CURRENT_USER, app_key, L"TestVersions", REG_DWORD, &value, sizeof(value));
    app.test_versions = on;
    look_for_update();
}
void skip_update(const FileVersion& version) {
    const auto text = version_name(version);
    RegSetKeyValueW(HKEY_CURRENT_USER, app_key, L"SkippedVersion", REG_SZ, text.c_str(), static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    app.skipped = version;
    app.redraw();
}
// Also without Cheeky in it.
bool is_running(const Game& game) { return game.pid || running_programs().contains(lower(game.executable)); }
bool game_running() {
    const auto programs = running_programs();
    return std::any_of(app.games.begin(), app.games.end(), [&](const Game& game) { return game.pid || programs.contains(lower(game.executable)); });
}
void start_update() {
    if (app.update || !app.newest) return;
    app.update_error.clear();
    if (game_running()) { app.update_error = L"Close your VR game first."; app.redraw(); return; }
    app.update = std::make_shared<Download>();
    app.redraw();
    std::thread([release = *app.newest, state = app.update, window = app.window] {
        auto result = std::make_unique<Updated>();
        try {
            result->installer = download_update(release, state->cancel, [&, shown = 0U](std::uint32_t done) mutable {
                state->done = done;
                if (const auto percent = static_cast<unsigned>(std::uint64_t{done} * 100 / release.size); percent != shown) { shown = percent; PostMessageW(window, progress_message, 0, 0); }
            });
        } catch (const DownloadCancelled&) {}
        catch (const std::exception& problem) { result->error = problem.what(); }
        if (PostMessageW(window, update_message, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
    }).detach();
}
// The installer replaces this program, so it closes. The new one starts afterwards.
void receive_download(std::unique_ptr<Updated> result) {
    const bool cancelled = app.update && app.update->cancel;
    app.update.reset();
    app.redraw();
    if (cancelled) return;
    if (!result->error.empty()) { app.update_error = wide(result->error); return; }
    if (game_running()) { app.update_error = L"Close your VR game, then update again."; return; }
    const auto problem = start_installer(result->installer, app.window);
    if (problem == ERROR_SUCCESS) DestroyWindow(app.window);
    else if (problem != ERROR_CANCELLED) app.update_error = L"The installer did not start (error " + std::to_wstring(problem) + L").";
}

// ---- OpenComposite ----
// Also runs in the administrator's copy of this program (see wWinMain). Without a source it rolls back.
DWORD change_openvr(const std::filesystem::path& program, const std::filesystem::path& source, bool switching) {
    if (!source.empty() && native_vr::manages(program)) return ERROR_ALREADY_EXISTS;
    auto copies = game_dlss(program, false, {}).vr.copies;
    const auto folder = game_folder(program);
    std::erase_if(copies, [&](const auto& file) { return lower(file.filename().wstring()) != openvr_file || !is_game_openvr(file, folder); }); // They were kept in the registry.
    return source.empty() ? roll_back_opencomposite(copies, known_builds(), openvr_switched(program)) : install_opencomposite(copies, source, known_builds(), switching);
}
bool install_folder_running(const std::filesystem::path& folder, const std::filesystem::path& real_folder) {
    const Handle list(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!list) return true;
    std::wstring path(32768, L'\0');
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL more = Process32FirstW(list.value, &entry); more; more = Process32NextW(list.value, &entry)) {
        const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        DWORD size = static_cast<DWORD>(path.size());
        if (!process || !QueryFullProcessImageNameW(process.value, 0, path.data(), &size)) continue;
        const std::filesystem::path program(std::wstring_view(path.data(), size));
        if (in_install_folder(program, folder) || in_install_folder(program, real_folder)) return true;
    }
    return false;
}
constexpr std::array<std::wstring_view, 5> store_openvr_actions{L"install", L"update", L"switch", L"original", L"previous"};
DWORD change_openvr_store(const std::wstring& target, const std::filesystem::path& source, StoreOpenVrChange change) {
    const auto game = read_store_game(target);
    if (!game || !game->folder.is_absolute()) return ERROR_PATH_NOT_FOUND;
    std::error_code error;
    const auto real = std::filesystem::canonical(game->folder, error);
    if (error || !real.has_relative_path()) return ERROR_PATH_NOT_FOUND;
    if (!source.empty()) {
        const auto paths = native_vr_registry_paths();
        if (std::ranges::any_of(paths, [&](const auto& program) { return in_install_folder(program, game->folder) || in_install_folder(program, real); }))
            return ERROR_ALREADY_EXISTS;
    }
    const auto builds = known_builds();
    const std::atomic<bool> stop{};
    auto found = inspect_store_folder(real, stop, builds);
    if (install_folder_running(game->folder, real)) return ERROR_SHARING_VIOLATION;
    return change_store_openvr_files(std::move(found), source, builds, change);
}
void start_opencomposite(Fix fix) {
    const auto* selected = current_game();
    if (!selected || app.composing) return;
    const Game game = *selected; // A rollback confirmation can let the selection change.
    const bool pending = game.awaiting_openxr();
    if (pending && app.details[game.executable].searching) return;
    if (game.native_vr && fix != Fix::roll_back) { MessageBoxW(app.window, L"Remove the Native VR Proxy in Diagnostics before switching to OpenComposite.", L"Cheeky Companion", MB_ICONINFORMATION); return; }
    if (is_running(game)) { MessageBoxW(app.window, L"Close the game first.", L"Cheeky Companion", MB_ICONINFORMATION); return; }
    if (pending ? game.store_target.empty() || game.store_target.find(L'"') != std::wstring::npos : game.path.empty()) return;
    bool restore_previous = false;
    if (pending && fix == Fix::roll_back) {
        const auto& found = app.details[game.executable].dlss;
        if (!found.vr.can_roll_back) return;
        restore_previous = found.previous_opencomposite_backup && !found.original_openvr_backup;
        if (found.previous_opencomposite_backup && found.original_openvr_backup) {
            if (const auto switched = store_openvr_switch(game.store_target)) restore_previous = *switched;
            else {
                const int choice = MessageBoxW(app.window,
                    L"Both an original OpenVR DLL and a previous OpenComposite build were saved.\n\n"
                    L"Yes restores the previous OpenComposite build where available. No restores the original OpenVR DLL.",
                    L"Roll back OpenComposite", MB_ICONQUESTION | MB_YESNOCANCEL | MB_DEFBUTTON3);
                if (choice != IDYES && choice != IDNO) return;
                restore_previous = choice == IDYES;
            }
        }
    }
    app.composing = true;
    app.redraw();
    std::thread([program = game.path, target = game.store_target, pending, restore_previous, fix, window = app.window] {
        const bool install = fix != Fix::roll_back, switching = fix == Fix::switch_opencomposite;
        auto error = std::make_unique<std::string>();
        try {
            std::filesystem::path source;
            if (install) source = get_opencomposite();
            const auto change = fix == Fix::opencomposite ? StoreOpenVrChange::install : fix == Fix::update_opencomposite ? StoreOpenVrChange::update
                : switching ? StoreOpenVrChange::switch_build : restore_previous ? StoreOpenVrChange::restore_previous : StoreOpenVrChange::restore_original;
            auto result = pending ? change_openvr_store(target, source, change) : change_openvr(program, source, switching);
            if (result == ERROR_ACCESS_DENIED) {
                const auto command = pending ? L"--openvr-store \"" : L"--openvr \"";
                const auto key = pending ? target : program.wstring();
                const auto mode = pending ? L"\" " + std::wstring(store_openvr_actions[static_cast<std::size_t>(change)])
                    : switching ? L"\" switch" : L"\"";
                result = run_elevated(command + (install ? source.wstring() : std::wstring(L"-")) + L"\" \"" + key + mode, window);
            }
            if (result == ERROR_SHARING_VIOLATION) *error = "Close the game and SteamVR before changing openvr_api.dll.";
            else if (result == ERROR_ALREADY_EXISTS) *error = "Remove the Native VR Proxy in Diagnostics before switching to OpenComposite.";
            else if (result != ERROR_SUCCESS && result != ERROR_CANCELLED) *error = "Windows could not change the game's openvr_api.dll (error " + std::to_string(result) + ").";
            if (fix != Fix::update_opencomposite && result == ERROR_SUCCESS) {
                if (!target.empty()) remember_store_openvr_switch(target, switching);
                if (!pending) set_dlss_flag(program.filename().wstring(), switched_value, switching);
            }
            if (!pending && install && result == ERROR_SUCCESS) set_dlss_flag(program.filename().wstring(), installed_value, true);
        } catch (const std::exception& problem) { *error = problem.what(); }
        if (PostMessageW(window, opencomposite_message, 0, reinterpret_cast<LPARAM>(error.get()))) error.release();
    }).detach();
}
void composed(std::unique_ptr<std::string> error) {
    app.composing = false;
    search_dlss(false); // Reads the files again.
    app.redraw();
    if (!error->empty()) MessageBoxW(app.window, wide(*error).c_str(), L"Cheeky Companion", MB_ICONWARNING);
}

DWORD change_native_vr(const std::filesystem::path& program, NativeVrChange change) {
    if (running_programs().contains(lower(program.filename().wstring()))) return ERROR_SHARING_VIOLATION;
    if (change == NativeVrChange::remove) return remove_installed_native_vr(program);
    if (change == NativeVrChange::refresh) return refresh_native_vr(program, companion_directory());
    if (!other_cheeky(program).empty()) return ERROR_ALREADY_EXISTS;
    const auto vr = game_dlss(program, false, {}).vr;
    if (!vr.can_install_native_vr() || !uevr_profile(program).empty()) return ERROR_NOT_SUPPORTED;
    return install_native_vr(program, companion_directory());
}
void start_native_vr(NativeVrChange change = NativeVrChange::install) {
    const auto* game = current_game();
    if (!game || game->path.empty() || app.composing) return;
    if (is_running(*game)) { MessageBoxW(app.window, L"Close the game first, then try again.", L"Cheeky Companion", MB_ICONINFORMATION); return; }
    const auto& vr = app.details[game->executable].dlss.vr;
    if (change == NativeVrChange::install && (!game->uevr.empty() || !vr.can_install_native_vr())) {
        MessageBoxW(app.window, L"The Native VR Proxy is available for games detected using native SteamVR or LibOVR without OpenXR or UEVR.", L"Cheeky Companion", MB_ICONINFORMATION);
        return;
    }
    const auto program = game->path;
    const auto question = change == NativeVrChange::remove ? L"Remove the Native VR Proxy from this game?\n\nYour per-game settings are kept."
        : change == NativeVrChange::refresh ? L"Refresh the Native VR Proxy files from this installation of Cheeky?\n\nGame folder:\n" + program.parent_path().wstring()
        : L"Install the Cheeky Hook beside this game's executable?\n\nCheeky will start with the game and use its current SteamVR or LibOVR runtime. Companion will connect when the game opens. Cheeky Frame Gen and Universal DLSS 5 require the OpenXR path.\n\nGame executable:\n" + program.wstring();
    if (MessageBoxW(app.window, question.c_str(), L"Cheeky Companion", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
    change_game_proxies({program}, change);
}
void change_game_proxies(std::vector<std::filesystem::path> programs, NativeVrChange change, std::wstring forget) {
    app.composing = true;
    app.redraw();
    std::thread([programs = std::move(programs), change, forget = std::move(forget), window = app.window] {
        auto result = std::make_unique<NativeVrResult>(NativeVrResult{programs.front(), change, ERROR_SUCCESS, forget});
        const auto action = change == NativeVrChange::remove ? L"remove" : change == NativeVrChange::refresh ? L"refresh" : L"install";
        try {
            for (const auto& program : programs) {
                result->program = program;
                result->error = change_native_vr(program, change);
                if (result->error == ERROR_ACCESS_DENIED)
                    result->error = run_elevated(std::wstring(L"--native-vr ") + action + L" \"" + program.wstring() + L"\"", window);
                if (result->error != ERROR_SUCCESS) break;
            }
        } catch (...) { result->error = ERROR_GEN_FAILURE; }
        if (PostMessageW(window, native_vr_message, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
    }).detach();
}
void native_vr_changed(std::unique_ptr<NativeVrResult> result) {
    app.composing = false;
    if (result->error == ERROR_SUCCESS) {
        if (!result->forget.empty()) { forget_game(result->forget); return; }
        const auto name = lower(result->program.filename().wstring());
        const bool enabled = result->change == NativeVrChange::install && set_opted_in(name, true);
        if (enabled) set_removed(name, false);
        for (auto& game : app.games) if (game.path == result->program) {
            game.read_native_vr();
            if (enabled) game.enabled = true;
        }
        app.checked_at = 0;
        app.worker->refresh();
        check_setup();
        if (result->change == NativeVrChange::install && !enabled) MessageBoxW(app.window, L"Native VR Proxy installed. Turn the game on in Companion before launching it.", L"Cheeky Companion", MB_ICONINFORMATION);
    } else if (result->error != ERROR_CANCELLED) {
        const std::wstring text = result->error == ERROR_NOT_SUPPORTED ? L"The Native VR Proxy is available for games detected using native SteamVR or LibOVR without OpenXR or UEVR."
            : result->error == ERROR_FILE_EXISTS || result->error == ERROR_ALREADY_EXISTS ? L"An existing loader or Cheeky installation uses these files. Remove it first or free one loader name. Other mods' files were kept."
            : result->error == ERROR_SHARING_VIOLATION || result->error == ERROR_USER_MAPPED_FILE ? L"Close the game before changing its loader."
            : result->error == ERROR_REVISION_MISMATCH ? L"Remove the older Native VR Proxy in Diagnostics before installing the replacement."
            : result->error == ERROR_FILE_INVALID ? L"Companion could not verify the proxy installation. Check the game's folder."
            : result->error == ERROR_MOD_NOT_FOUND ? L"The files for Native VR are missing. Run the matching CheekyCompanionSetup.exe again."
            : result->error == ERROR_BAD_EXE_FORMAT ? L"This needs a 64-bit game executable and the matching Native VR files from CheekyCompanionSetup.exe."
            : L"Windows could not change the Native VR Proxy files (error " + std::to_wstring(result->error) + L").";
        MessageBoxW(app.window, text.c_str(), L"Cheeky Companion", MB_ICONWARNING);
    }
    if (!result->forget.empty()) app.worker->refresh();
    app.redraw();
}

// ---- UEVR ----
// asked: the user pressed the button, so its page opens afterwards.
void look_at_uevr(bool asked) {
    app.uevr_asked |= asked;
    if (app.looking_at_uevr) return;
    app.looking_at_uevr = true;
    std::thread([asked = std::exchange(app.uevr_asked, false), window = app.window] {
        auto look = std::make_unique<UevrLook>();
        look->asked = asked;
        try {
            const auto root = uevr_root();
            look->state = uevr_state(uevr_package(), root);
            if (asked) { look->games = scan_uevr(root); look->old = old_uevr_plugins(root); }
        } catch (const std::exception&) {}
        if (PostMessageW(window, uevr_message, 0, reinterpret_cast<LPARAM>(look.get()))) look.release();
    }).detach();
}
bool offers_uevr() { return app.in_uevr == UevrState::missing || app.in_uevr == UevrState::outdated; }
const wchar_t* uevr_label() { return app.in_uevr == UevrState::outdated ? L"Update for UEVR" : L"Set up for UEVR"; }
bool uevr_game_running() {
    const auto running = running_games();
    return std::any_of(running.begin(), running.end(), [](const RunningGame& game) { return !uevr_profile(game.executable).empty(); });
}
void close_uevr_games() { MessageBoxW(app.window, L"Close your UEVR games first.", L"Cheeky Companion", MB_ICONINFORMATION); }
void set_up_uevr(const UevrSetup& setup) {
    if (uevr_game_running()) { close_uevr_games(); return; }
    const auto problem = install_uevr(uevr_package(), uevr_root());
    if (problem == ERROR_SHARING_VIOLATION || problem == ERROR_ACCESS_DENIED || problem == ERROR_USER_MAPPED_FILE) { close_uevr_games(); return; } // One that Cheeky is off in.
    if (problem != ERROR_SUCCESS) {
        MessageBoxW(app.window, (L"Could not copy Cheeky's files to UEVR (error " + std::to_wstring(problem) + L").").c_str(), L"Cheeky Companion", MB_ICONWARNING);
        return;
    }
    std::wstring first;
    for (const auto& choice : setup.games) {
        const auto name = choice.game.program.filename().wstring();
        if (choice.add) { add_uevr_game(choice.game); if (first.empty()) first = lower(name); }
        else set_removed(name, true); // Also not when UEVR next starts it.
    }
    // Games already listed keep their switch, which was in UEVR's menu until now.
    if (setup.look.state == UevrState::missing)
        for (const auto& game : setup.look.games)
            if (game.enabled && std::none_of(setup.games.begin(), setup.games.end(), [&](const auto& choice) { return choice.game == game; })) add_uevr_game(game);
    const bool cleaned = !setup.remove_old || setup.look.old.empty() || clean_up(setup.look.old, app.window);
    app.uevr_setup.reset(); // setup may be this one.
    app.in_uevr = UevrState::current;
    app.scroll = 0;
    app.checked_at = 0;
    if (!first.empty() && app.selected.empty()) select_game(first);
    app.worker->refresh();
    look_at_uevr(false);
    check_setup();
    app.redraw();
    if (!cleaned) MessageBoxW(app.window, L"Cheeky is set up for UEVR, but some of the old files could not be moved to the Recycle Bin. UEVR would still load them, so delete them yourself.", L"Cheeky Companion", MB_ICONWARNING);
}
void receive_uevr(std::unique_ptr<UevrLook> look) {
    app.looking_at_uevr = false;
    app.in_uevr = look->state;
    app.redraw();
    check_setup();
    if (app.uevr_asked) { look_at_uevr(true); return; }
    if (!look->asked || !offers_uevr()) return;
    if (uevr_game_running()) { close_uevr_games(); return; }
    auto setup = std::make_unique<UevrSetup>();
    setup->look = std::move(*look);
    bool found = !setup->look.old.empty();
    for (const auto& game : setup->look.games) {
        const auto name = lower(game.program.filename().wstring());
        if (std::any_of(app.games.begin(), app.games.end(), [&](const Game& listed) { return listed.executable == name; })) continue;
        remember_path(game.program); // Its name comes from there.
        const bool removed = is_removed(name); // By the user, so only they bring it back.
        found |= !removed;
        setup->games.push_back({game, display_name(name), !removed});
    }
    if (setup->look.state == UevrState::outdated && !found) { set_up_uevr(*setup); return; }
    app.popup = {};
    app.scroll = 0;
    app.uevr_setup = std::move(setup);
}

// ---- Pages ----
struct Entry { const char* id; std::wstring label; bool primary, enabled; std::function<void()> click; };
// Side by side while they fit.
std::vector<Rect> place_buttons(std::span<const Entry> entries, float x, float y, float right) {
    std::vector<Rect> places;
    float bx = x;
    for (const auto& entry : entries) {
        const float w = app.button_width(entry.label);
        if (bx > x && bx + w > right) { bx = x; y += t::control_height + 10; }
        places.push_back({bx, y, w, t::control_height});
        bx += w + 10;
    }
    return places;
}
void draw_buttons(std::span<const Entry> entries, std::span<const Rect> places) {
    for (std::size_t i = 0; i < places.size(); ++i) app.button(entries[i].id, places[i], entries[i].label, entries[i].primary, entries[i].click, true, entries[i].enabled);
}
std::wstring megabytes(std::uint32_t bytes) { return std::to_wstring((bytes + 500000) / 1000000); }
// Only when there is a newer version. A skipped one shows on Diagnostics alone.
float draw_update(float x, float y, float width) {
    if (!app.newest) return y;
    const auto& release = *app.newest;
    const bool skipped = release.version == app.skipped, failed = !app.update_error.empty(), busy = app.update != nullptr;
    if (skipped && app.open_page != Page::diagnostics && !busy) return y;
    const auto name = version_name(release.version), size = megabytes(release.size) + L" MB";
    const std::wstring title = busy ? L"Downloading Cheeky " + name : L"Cheeky " + name + L" is available";
    const std::wstring text = busy ? (app.update->done >= release.size ? std::wstring(L"Checking it...") : megabytes(app.update->done) + L" of " + size)
        : failed ? app.update_error : L"You have " + wide(CHEEKY_VERSION) + L". Cheeky Companion closes for the update and comes back by itself.";
    std::vector<Entry> entries;
    if (busy) entries = {{"update-cancel", L"Cancel", false, true, [state = app.update] { state->cancel = true; }}};
    else entries = {{"update", L"Update (" + size + L")", true, true, start_update},
        {"update-page", L"What's new", false, true, [page = wide(release.page)] { ShellExecuteW(app.window, L"open", page.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }},
        {"update-skip", width < 720 ? L"Skip" : L"Skip this version", false, true, [version = release.version] { skip_update(version); }}};
    if (skipped && !busy) entries.pop_back();
    auto& canvas = app.canvas;
    float buttons_w{};
    for (const auto& entry : entries) buttons_w += app.button_width(entry.label) + 10;
    const bool one_line = width >= 720; // The buttons are then beside the text.
    const float room = width - 40 - (one_line ? buttons_w + 10 : 0), text_h = canvas.measure_height(text, t::detail, room), bar_h = busy ? 18.F : 0, text_bottom = y + 36 + text_h + bar_h + 14;
    const auto places = one_line ? place_buttons(entries, x + width - 10 - buttons_w, (y + text_bottom - t::control_height) / 2, x + width) : place_buttons(entries, x + 20, text_bottom - 2, x + width - 16);
    const Rect card{x, y, width, (one_line ? text_bottom : places.back().bottom() + 14) - y};
    app.panel(card);
    canvas.text(title, t::strong, {x + 20, y + 12, room, 22}, t::text);
    canvas.text(text, t::detail, {x + 20, y + 36, room, text_h + 4}, failed && !busy ? t::danger : t::muted, Align::leading, true);
    if (busy) {
        const Rect bar{x + 20, y + 46 + text_h, room, 6};
        canvas.fill(bar, t::switch_off, 3);
        canvas.fill({bar.x, bar.y, std::max(6.F, bar.w * app.update->done / release.size), bar.h}, t::accent, 3);
    }
    draw_buttons(entries, places);
    return card.bottom() + 14;
}
float draw_updates(float x, float y, float width) {
    auto& canvas = app.canvas;
    y = draw_update(x, app.draw_title(L"Updates", x, y, width), width);
    const std::wstring state = app.looking ? L"Checking..." : !app.look_error.empty() ? L"Could not check. " + app.look_error : app.newest ? L"The installed version" : app.looked ? L"The newest version" : L"";
    const std::wstring check = L"Check for updates", test = L"Include test versions";
    const float w = app.button_width(check), room = width - w - 56, state_h = canvas.measure_height(state, t::detail, room), top_h = std::max(62.F, state_h + 48);
    app.panel({x, y, width, top_h + 46});
    canvas.text(L"Cheeky " + wide(CHEEKY_VERSION), t::strong, {x + 20, y + 11, room, 22}, t::text);
    canvas.text(state, t::detail, {x + 20, y + 34, room, state_h + 4}, t::muted, Align::leading, true);
    app.button("look", {x + width - w - 18, y + (top_h - t::control_height) / 2, w, t::control_height}, check, false, look_for_update, true, !app.looking && !app.update);
    const Rect row{x, y + top_h, width, 46};
    canvas.line(x + 20, row.y, x + width - 20, row.y, t::line, 1);
    canvas.text(test, t::detail, {x + 20, row.y, width - 100, row.h}, t::text);
    app.switch_control("test-versions", x + width - 20, row.y + row.h / 2, app.test_versions, row, [] { set_test_versions(!app.test_versions); });
    return row.bottom() + 18;
}
bool uses_dlss(const Details& details) { return details.dlss.state == GameDlss::found || details.seen_running || app.status.game_dlss == "active"; }
// The file that the open page needs: DLSS 5, or DLSS-G for frame generation. A
// card while there is something to do, then one quiet line.
float draw_file_card(float x, float y, float width) {
    const auto* game = current_game();
    const auto id = app.open_page == Page::dlss5 ? dlss5_file : frame_gen_file;
    const bool dlss5 = id == dlss5_file;
    const auto& wanted = nvidia_files[id];
    const auto& file = app.files[id];
    const auto& download = app.downloads[id];
    const auto& error = app.download_errors[id];
    const std::wstring what = dlss5 ? L"DLSS 5" : L"DLSS-G";
    const bool missing = file.path.empty(), shared = !missing && file.path.parent_path() == shared_directory(), busy = download != nullptr;
    // DLSS-G needs a game with DLSS, and one that has the newest file itself needs no other.
    const auto* details = game ? &app.details[game->executable] : nullptr;
    const bool wants = dlss5 || (details && (missing ? offers_frame_gen(details->dlss, uses_dlss(*details), false) : uses_dlss(*details)));
    const bool outdated = !dlss5 && missing && details && !details->dlss.files[2].empty();
    const bool old = !missing && file.version < wanted.version, offer = wants && (missing || old);
    const bool failed = !busy && !error.empty();
    if (!wants) return y;
    if (!busy && !failed && !offer && !app.just_downloaded[id]) {
        const std::wstring from = shared ? L"for all your games" : game && file.path.parent_path() == game->path.parent_path() ? L"from this game's folder" : L"from Cheeky's folder";
        app.canvas.text(what + L" file " + version_name(file.version) + L", " + from, t::detail, {x + 4, y, width - 8, 18}, t::muted);
        return y + 26;
    }
    const auto newest = version_name(wanted.version);
    const auto size = megabytes(wanted.library.packed) + L" MB";
    const std::wstring title = busy ? L"Downloading " + what : missing ? (dlss5 ? L"DLSS 5 needs a file from NVIDIA" : outdated ? L"This game's DLSS-G file is older than Cheeky's" : L"This game has no DLSS-G file") : old ? L"A newer " + what + L" file is available" : what + L" file ready";
    const bool unpacking = busy && download->done >= wanted.library.packed;
    const std::wstring help = unpacking ? L"Unpacking and checking it..." : busy ? megabytes(download->done) + L" of " + size
        : missing ? (dlss5 ? std::wstring{} : outdated ? L"The game has " + version_name(details->dlss.versions[2]) + L", but DLSS-G preset C needs " + newest + L" or newer. " : std::wstring(L"The DLSS-G type of frame generation uses it. The other types work without it. ")) + L"Download it once and all your games can use it. Version " + newest + L", " + size + L". By downloading it you accept NVIDIA's license."
        : old ? L"You have " + version_name(file.version) + L". The newest is " + newest + L", for all your games. By downloading it you accept NVIDIA's license."
        : L"Version " + version_name(file.version) + L", for all your games." + (!dlss5 && game && game->pid ? L" A running game uses it after a restart." : L"");
    struct Choice { const char* id; std::wstring label; bool primary; std::function<void()> click; };
    std::vector<Choice> choices;
    if (busy) { if (!unpacking) choices.push_back({"nr-cancel", L"Cancel", false, [state = download] { state->cancel = true; }}); }
    else if (offer) choices = {{"nr-download", (shared ? L"Update (" : L"Download (") + size + L")", true, [id] { start_download(id); }}, {"nr-license", L"NVIDIA's license", false, [id] { show_license(id); }}};
    const float room = width - 40, help_h = app.canvas.measure_height(help, t::detail, room), error_h = failed ? app.canvas.measure_height(error, t::detail, room) + 6 : 0;
    const float height = 44 + help_h + error_h + (busy ? 20 : 0) + (choices.empty() ? 0 : t::control_height + 12) + 14;
    const bool good = !missing && !old && !busy;
    app.panel({x, y, width, height}, good ? t::live_surface : !missing || busy || !dlss5 ? t::surface : t::warning_surface);
    app.canvas.text(title, t::strong, {x + 20, y + 14, room, 22}, good ? t::live : busy || !dlss5 ? t::text : t::warning);
    float at = y + 40;
    app.canvas.text(help, t::detail, {x + 20, at, room, help_h + 4}, t::text, Align::leading, true);
    at += help_h + 6;
    if (failed) { app.canvas.text(error, t::detail, {x + 20, at, room, error_h}, t::danger, Align::leading, true); at += error_h; }
    if (busy) {
        const Rect bar{x + 20, at + 4, room, 6};
        app.canvas.fill(bar, t::switch_off, 3);
        app.canvas.fill({bar.x, bar.y, std::max(6.F, bar.w * download->done / wanted.library.packed), bar.h}, t::accent, 3);
        at += 20;
    }
    float bx = x + 20;
    for (const auto& choice : choices) {
        const float w = app.button_width(choice.label);
        app.button(choice.id, {bx, at + 8, w, t::control_height}, choice.label, choice.primary, choice.click, true);
        bx += w + 10;
    }
    return y + height + 14;
}

// What to do next, or what is going on.
void alert_panel(const Rect& r) {
    app.canvas.fill(r, t::alert_surface, t::radius);
    app.canvas.wear(r, .08F, t::navy);
    app.canvas.stroke(r, t::alert, 2, t::radius);
    app.canvas.stroke(r.inset(5, 5), {t::cream, .35F}, 1, t::radius - 2);
}
std::wstring steamvr_text(const Game& game) {
    const auto& vr = app.details[game.executable].dlss.vr;
    const bool pending = game.awaiting_openxr();
    const wchar_t* detected = pending ? L"OpenVR files were found in the game's install folder."
        : vr.only_steamvr() ? L"This game uses native SteamVR." : L"This game starts in native SteamVR.";
    return std::wstring(detected) + L"\n\n" + openvr_setup_text(pending || vr.can_install_native_vr()) +
        (pending ? L" The Cheeky Hook needs the executable location." : L"");
}
constexpr wchar_t cannot_load[] = L"Choose how Cheeky starts";
constexpr wchar_t install_native_label[] = L"Install Cheeky Hook", install_composite_label[] = L"Install OpenComposite";
std::vector<Entry> steamvr_choices(const Game& game) {
    const auto& details = app.details[game.executable];
    const bool pending = game.awaiting_openxr();
    const bool composing = app.composing || (pending && details.searching);
    const bool can_install_proxy = !app.composing && !game.path.empty() && details.dlss.vr.can_install_native_vr();
    return {
        {"opencomposite", install_composite_label, true, !composing, [] {
            app.asking.clear(); start_opencomposite(Fix::opencomposite); app.redraw();
        }},
        {"native-vr", install_native_label, false, can_install_proxy, [] {
            app.asking.clear(); start_native_vr(); app.redraw();
        }},
        {"prefer-openxr", L"Game uses OpenXR", false, true, [] {
            const auto* selected = current_game();
            if (!selected) return;
            if (!remember_openxr_launch(*selected)) { fail("Could not save the OpenXR launch preference"); return; }
            app.prefer_openxr = true;
            app.asking.clear();
            app.checked.reset();
            app.redraw();
        }}
    };
}
float draw_steamvr(const Game& game, float x, float y, float width) {
    auto& canvas = app.canvas;
    const auto text = steamvr_text(game);
    const float room = width - 48, title_h = canvas.measure_height(cannot_load, t::hero_small, room), text_h = canvas.measure_height(text, t::body, room);
    const auto choices = steamvr_choices(game);
    const auto places = place_buttons(choices, x + 24, y + 40 + title_h + text_h, x + width - 24);
    const float height = places.back().bottom() + 20 - y;
    alert_panel({x, y, width, height});
    canvas.text(cannot_load, t::hero_small, {x + 24, y + 18, room, title_h + 4}, t::text, Align::leading, true);
    canvas.text(text, t::body, {x + 24, y + 26 + title_h, room, text_h + 4}, t::text, Align::leading, true);
    draw_buttons(choices, places);
    return y + height + 18;
}
float draw_hint(const Game& game, float x, float y, float width) {
    const bool live = app.status.reachable, uevr = !game.uevr.empty();
    if (!live && not_ready(game, true)) return draw_steamvr(game, x, y, width);
    if (game.awaiting_openxr()) return y; // The identification banner already covers its status.
    const bool held = held_off(game);
    const std::wstring text = game.legacy_native_vr ? L"Older Native VR Proxy installed. Open Diagnostics to remove it before installing the replacement."
        : live ? std::wstring(L"Live. Changes reach the game as you make them.") + (held ? L" The OpenXR layer is off from the next start." : L"")
        : game.pid ? (app.status.detached ? L"The game is running, but Cheeky is off in it." : L"The game is running, but Cheeky in it is not answering yet.")
        : starting(game.executable) ? (uevr ? L"Starting the game. Inject UEVR once it runs, and this page connects by itself." : L"Starting the game. This can take a minute.")
        : held && app.windows_layer == LayerState::missing ? L"Cheeky's OpenXR layer is not installed. Run CheekyCompanionSetup.exe again."
        : held ? L"The OpenXR layer is off, so Cheeky does not start in any OpenXR game. Turn it on at the bottom left."
        : game.enabled && game.native_vr ? L"Native VR Proxy installed. Launch the game to connect Companion."
        : game.enabled && uevr ? L"You're set. Press Launch, then inject UEVR as usual. This page connects by itself. Changes save as you make them."
        : game.enabled ? L"You're set. Press Launch, or start the game as usual. Changes save as you make them."
        : L"Cheeky is off for this game. Turn it on at the left, then press Launch.";
    const auto color = game.legacy_native_vr ? t::warning : live ? t::live : game.pid || held ? t::warning : game.enabled ? t::accent : t::disabled;
    const float height = app.canvas.measure_height(text, t::body, width - 40) + 24;
    app.panel({x, y, width, height});
    app.canvas.fill({x, y, 5, height}, color, 2);
    app.canvas.text(text, t::body, {x + 22, y + 12, width - 40, height}, t::text, Align::leading, true);
    return y + height + 18;
}
std::wstring dlss_summary(const Game& game, const Details& details) {
    if (game.inspection_path().empty()) return L"Companion doesn't have the game's install folder yet.";
    if (details.searching && details.dlss.state == GameDlss::unknown) return L"Looking in the game's folder...";
    if (details.dlss.state == GameDlss::unknown) return L"Could not search the game's folder.";
    if (details.dlss.state == GameDlss::none) return details.seen_running ? L"In use when the game last ran." : L"No DLSS files in the game's folder.";
    std::wstring parts;
    for (const auto& [part, name] : {std::pair{dlss_upscaling, L"upscaling"}, {dlss_frame_generation, L"frame generation"}, {dlss_ray_reconstruction, L"ray reconstruction"}})
        if (details.dlss.parts & part) parts += (parts.empty() ? L"" : L", ") + std::wstring(name);
    return L"Found: " + (parts.empty() ? std::wstring(L"Streamline") : parts) + L".";
}
float draw_dlss_note(const Game& game, float x, float y, float width) {
    const auto& details = app.details[game.executable];
    return details.no_dlss() ? app.draw_no_dlss(details.show_all, [name = game.executable](bool on) { set_show_all(name, on); }, x, y, width) : y;
}
float draw_game(const Game& game, float x, float y, float width) {
    auto& canvas = app.canvas;
    const auto& details = app.details[game.executable];
    constexpr float pad = 22;
    const float room = width - pad * 2;
    // A long word without a break needs the smaller size.
    float longest{};
    for (std::size_t from = 0, to; from < game.name.size(); from = to + 1) {
        to = std::min(game.name.find(L' ', from), game.name.size());
        longest = std::max(longest, canvas.measure(game.name.substr(from, to - from), t::hero));
    }
    const auto& title = longest > room || canvas.measure_height(game.name, t::hero, room) > 100 ? t::hero_small : t::hero;
    const float name_h = canvas.measure_height(game.name, title, room), hero = 118 + name_h;
    const std::wstring help = game.awaiting_openxr()
        ? (game.enabled ? L"Cheeky will start once the executable is identified." : L"Cheeky is off for this game.")
        : app.status.detached ? L"Running now, but Cheeky is off." : game.pid ? (game.enabled ? L"Running now with Cheeky." : L"Running now. Cheeky stays off from the next start.")
        : game.enabled && held_off(game) ? L"On, but the OpenXR layer is off." : game.enabled ? (game.uevr.empty() ? L"Cheeky starts with this game." : L"Cheeky starts when you inject UEVR.") : L"Turn on to use Cheeky in this game.";
    const auto& own = app.files[frame_gen_file];
    const auto& wanted = nvidia_files[frame_gen_file];
    const auto& download = app.downloads[frame_gen_file];
    const auto versions = dlss_lines(app.status, details.dlss, uses_dlss(details), own.path.empty() ? std::nullopt : std::optional(own.version));
    const bool offer = !game.native_vr && !versions.empty() && offers_frame_gen(details.dlss, uses_dlss(details), !own.path.empty());
    const auto& offer_error = app.download_errors[frame_gen_file];
    const auto frame_gen_size = megabytes(wanted.library.packed) + L" MB";
    const std::wstring offer_text = !offer ? L"" : download ? L"Downloading, " + megabytes(download->done) + L" of " + frame_gen_size + L"..."
        : (offer_error.empty() ? L"" : offer_error + L" ") + L"The default preset of Cheeky's Frame Gen needs " + version_name(wanted.version) + L". Download it once for all games. By downloading it you accept NVIDIA's license.";
    const std::wstring get = L"Download (" + frame_gen_size + L")";
    const bool old = std::any_of(versions.begin(), versions.end(), [](const DlssLine& line) { return line.old; });
    const std::wstring dlss = versions.empty() ? dlss_summary(game, details) : std::wstring{}, rescan = L"Rescan", swapper = app.swapper.empty() ? L"Get DLSS Swapper" : L"Open DLSS Swapper";
    const std::wstring advice = L"The newest is " + version_name(newest_dlss) + (app.swapper.empty() ? L". DLSS Swapper, a free tool, can update the files marked old. Close the game first." : L". DLSS Swapper can update the files marked old. Close the game first.");
    const float rescan_w = game.inspection_path().empty() ? 0 : app.button_width(rescan), dlss_room = room - (rescan_w > 0 ? rescan_w + 12 : 0);
    const float help_h = canvas.measure_height(help, t::detail, room - 60), switch_h = 52 + help_h,
        advice_h = old ? canvas.measure_height(advice, t::detail, room) : 0, offer_h = offer ? canvas.measure_height(offer_text, t::detail, room) : 0;
    float dlss_h = versions.empty() ? 52 + std::max(17.F, canvas.measure_height(dlss, t::detail, dlss_room)) : 56 + (old ? advice_h + t::control_height + 18 : 0) + (offer ? offer_h + (download ? 8 : t::control_height + 18) : 0);
    constexpr float name_w = 128;
    for (const auto& line : versions) dlss_h += canvas.measure_height(line.text, t::detail, room - name_w) + 5;
    const float rates_h = app.frame_rate_height(room);
    const Rect card{x, y, width, hero + switch_h + dlss_h + rates_h + 20};
    app.panel(card);
    // The game's icon on a green band, its name on a maroon one below.
    const Rect sky{x, y, width, 66}, all{x, y, width, hero};
    app.badge(all, t::maroon);
    canvas.fill({x, y, width, sky.h}, t::frame_gen_block, t::radius);
    canvas.fill({x, y + 20, width, sky.h - 20}, t::frame_gen_block);
    app.sparkle(x + width - pad - 92, y + 28, 10, t::cream);
    app.pixels(x + width - pad - 70, y + 42, 3, t::cream);
    canvas.fill({x, sky.bottom() - 1, width, 2}, t::cream);
    canvas.text(L"Selected game", t::section, {x + pad, y + 34, room, 18}, t::text);
    const Rect icon{x + width - pad - 46, y + 11, 46, 46};
    canvas.text(game.name, title, {x + pad, y + 79, room, name_h + 2}, t::text, Align::leading, true);
    const std::wstring subtitle = game.awaiting_openxr()
        ? (game.store_target.starts_with(L"steam:") ? L"Steam" : game.store_target.starts_with(L"com.epicgames.launcher:") ? L"Epic Games" : L"Xbox")
        : game.uevr.empty() ? game.executable : game.executable + L", with UEVR";
    canvas.text(subtitle, t::detail, {x + pad, y + 83 + name_h, room, 18}, t::cream);
    app.badge_finish(all);
    app.draw_icon(details.icon, icon, 1); // Over the wear, so it stays clean.
    float at = y + hero;
    canvas.text(L"Cheeky in this game", t::strong, {x + pad, at + 15, room - 60, 22}, t::text);
    canvas.text(help, t::detail, {x + pad, at + 38, room - 60, help_h + 2}, t::muted, Align::leading, true);
    app.switch_control("enable", x + width - pad, at + 8 + switch_h / 2, game.enabled, {x, at, width, switch_h}, [game] { toggle_game(game); });
    at += switch_h;
    canvas.line(x + pad, at, x + width - pad, at, t::line, 1);
    canvas.text(L"Game's DLSS", t::strong, {x + pad, at + 10, dlss_room, 22}, t::text);
    if (versions.empty()) canvas.text(dlss, t::detail, {x + pad, at + 33, dlss_room, dlss_h}, t::muted, Align::leading, true);
    float line_y = at + 50;
    for (const auto& line : versions) {
        const float h = canvas.measure_height(line.text, t::detail, room - name_w);
        canvas.text(line.name, t::detail, {x + pad, line_y, name_w, 18}, t::muted);
        canvas.text(line.text, t::detail, {x + pad + name_w, line_y, room - name_w, h + 2}, line.old ? t::warning : t::text, Align::leading, true);
        line_y += h + 5;
    }
    if (offer) {
        canvas.text(offer_text, t::detail, {x + pad, line_y + 4, room, offer_h + 2}, offer_error.empty() || download ? t::muted : t::danger, Align::leading, true);
        if (!download) app.button("get-frame-gen", {x + pad, line_y + offer_h + 12, app.button_width(get), t::control_height}, get, true, [] { start_download(frame_gen_file); }, true);
        line_y += offer_h + (download ? 8 : t::control_height + 18);
    }
    if (old) {
        canvas.text(advice, t::detail, {x + pad, line_y + 4, room, advice_h + 2}, t::muted, Align::leading, true);
        app.button("swapper", {x + pad, line_y + advice_h + 12, app.button_width(swapper), t::control_height}, swapper, false,
            [] { open_swapper(); }, true);
    }
    if (rescan_w > 0) app.button("rescan", {x + width - pad - rescan_w, at + 12, rescan_w, t::control_height}, rescan, false, [] { search_dlss(true); }, true);
    at += dlss_h + 8;
    app.rule(x + pad, at, room, t::cream);
    app.draw_frame_rate(x + pad, at, room);
    return card.bottom();
}

// ---- Diagnostics ----
SetupCheck setup_of(const Game& game) {
    return {game.executable, game.path, app.files[dlss5_file].path, game.enabled, game.pid != 0, is_on(app.values, "NrEnabled"),
        game.uevr, app.layer_off, app.details[game.executable].dlss.vr, app.opencomposite, app.in_uevr, game.native_vr,
        app.prefer_openxr, game.install_folder};
}
// Looks again when something about the game changes, and every few seconds while the page is open.
void check_setup() {
    const auto* game = current_game();
    if ((app.open_page != Page::overview && app.open_page != Page::diagnostics) || !game || app.checking) return;
    if (!app.loaded && !game->awaiting_openxr()) return;
    auto wanted = setup_of(*game);
    if (app.checked && app.checked->setup == wanted && app.checked_at && GetTickCount64() - app.checked_at < 5000) return;
    app.checking = true;
    std::thread([wanted = std::move(wanted), window = app.window] {
        auto result = std::make_unique<Checked>(Checked{wanted, {}});
        try { result->problems = find_problems(wanted, openxr_layers()); } catch (...) {}
        if (PostMessageW(window, check_message, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
    }).detach();
}
void receive_check(std::unique_ptr<Checked> checked) {
    app.checking = false; app.checked_at = GetTickCount64();
    if (checked->setup.executable == app.selected) app.checked = std::move(checked);
    app.redraw();
    check_setup(); // The choice may have changed meanwhile.
}
void create_report(bool issue) {
    const auto* game = current_game();
    if (!game || app.reporting) return;
    app.reporting = true; app.report_error.clear();
    app.redraw();
    std::thread([setup = setup_of(*game), issue, window = app.window] {
        auto report = std::make_unique<Report>();
        report->issue = issue;
        report->host = setup.native_vr ? CheekyRuntimeHost::native_vr : setup.uevr.empty() ? CheekyRuntimeHost::openxr_layer : CheekyRuntimeHost::uevr;
        try { report->zip = support_zip(setup); }
        catch (const std::exception& error) { report->error = error.what(); }
        catch (...) { report->error = "Unknown error"; }
        if (PostMessageW(window, report_message, 0, reinterpret_cast<LPARAM>(report.get()))) report.release();
    }).detach();
}
void show_in_folder(const std::filesystem::path& file) {
    std::error_code ignored;
    if (!std::filesystem::exists(file, ignored)) { open_folder(file.parent_path()); return; }
    ShellExecuteW(app.window, L"open", L"explorer.exe", (L"/select,\"" + file.wstring() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}
void receive_report(std::unique_ptr<Report> report) {
    app.reporting = false;
    app.redraw();
    if (!report->error.empty()) { app.report_error = wide(report->error); return; }
    show_in_folder(report->zip.file);
    if (report->issue) ShellExecuteW(app.window, L"open", cheeky::foveated_dlss::support_issue_url(report->zip.file, report->zip.summary, report->host).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}
void repair(const Problem& problem, Fix fix) {
    const auto* game = current_game();
    if (!game) return;
    switch (fix) {
    case Fix::opencomposite: case Fix::update_opencomposite: case Fix::switch_opencomposite: case Fix::roll_back: start_opencomposite(fix); return;
    case Fix::install_native_vr: start_native_vr(); return;
    case Fix::refresh_native_vr: start_native_vr(NativeVrChange::refresh); return;
    case Fix::remove_native_vr: start_native_vr(NativeVrChange::remove); return;
    case Fix::turn_on: if (!game->enabled) toggle_game(*game); break;
    case Fix::layer_on: set_layer(true); return;
    case Fix::layer_off: set_layer(false); return;
    case Fix::download_nr: app.go(Page::dlss5); start_download(dlss5_file); return;
    case Fix::set_up_uevr: look_at_uevr(true); return;
    case Fix::clean_up: {
        const Game affected = *game; // The selection or executable can change during confirmation.
        const auto running = [&] {
            if (!affected.path.empty() || affected.install_folder.empty()) return is_running(affected);
            std::error_code error;
            const auto real = std::filesystem::canonical(affected.install_folder, error);
            return affected.pid || install_folder_running(affected.install_folder, real);
        };
        if (running()) { MessageBoxW(app.window, L"Close the game first.", L"Cheeky Companion", MB_ICONINFORMATION); return; }
        const auto files = problem.files; // The page can change while the question is open.
        std::wstring list;
        for (const auto& file : files) {
            list += L"\n" + file.wstring();
            std::error_code error;
            if (!std::filesystem::is_directory(file, error)) continue;
            int count{};
            for (std::filesystem::recursive_directory_iterator entry(file, error), end; !error && entry != end; entry.increment(error)) {
                std::error_code ignored;
                count += entry->is_regular_file(ignored);
            }
            list += L"\n    the whole folder, " + std::to_wstring(count) + (count == 1 ? L" file" : L" files, with its old settings, logs and support ZIPs");
        }
        const auto question = L"Remove the older Cheeky from this game's folder?\n" + list + L"\n\nThey go to the Recycle Bin. This game's settings in this app stay.";
        if (MessageBoxW(app.window, question.c_str(), L"Cheeky Companion", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
        if (running()) { MessageBoxW(app.window, L"Close the game first.", L"Cheeky Companion", MB_ICONINFORMATION); return; }
        clean_up(files, app.window);
        break;
    }
    default: break;
    }
    app.checked_at = 0;
    check_setup();
}

float draw_problems(float x, float y, float width) {
    auto& canvas = app.canvas;
    y = app.draw_title(L"Problems found", x, y, width);
    const float room = width - 40;
    if (!app.checked) {
        app.panel({x, y, width, 48});
        canvas.text(L"Checking...", t::detail, {x + 20, y, room, 48}, t::muted);
        return y + 66;
    }
    const auto& all = app.checked->problems;
    const auto* game = current_game();
    const bool vulkan_profile_problem = game && game->enabled && !game->native_vr && game->uevr.empty() &&
        app.vulkan_profile != VulkanProfile::ready;
    if (vulkan_profile_problem) {
        const auto* message = app.vulkan_profile == VulkanProfile::other_configuration
            ? L"Another tool manages the Vulkan loader settings. Cheeky's per-game Vulkan activation is paused."
            : L"Companion could not update the Vulkan loader profile for enabled games.";
        const auto height = canvas.measure_height(message, t::detail, room);
        app.panel({x, y, width, height + 24});
        canvas.text(message, t::detail, {x + 20, y + 12, room, height + 2}, t::warning, Align::leading, true);
        y += height + 34;
    }
    if (!vulkan_profile_problem && std::none_of(all.begin(), all.end(), [](const Problem& problem) { return !problem.harmless; })) {
        app.panel({x, y, width, 48}, t::live_surface);
        canvas.text(L"No problems found", t::strong, {x + 20, y, room, 48}, t::live);
        y += 58;
    }
    for (std::size_t i = 0; i < all.size(); ++i) {
        const auto& problem = all[i];
        if (problem.harmless && (!i || !all[i - 1].harmless)) y = app.draw_title(L"Good to know", x, y + 8, width);
        if (app.jump == problem.title) {
            app.scroll = std::max(0.F, app.scroll + y - app.viewport.y - 12);
            app.jump.clear();
            app.redraw();
        }
        const auto label_of = [](Fix fix) -> const wchar_t* {
            switch (fix) {
            case Fix::turn_on: case Fix::layer_on: return L"Turn on";
            case Fix::layer_off: return L"Turn off in Windows";
            case Fix::clean_up: return L"Clean up...";
            case Fix::set_up_uevr: return uevr_label();
            case Fix::download_nr: return L"Download";
            case Fix::install_native_vr: return install_native_label;
            case Fix::refresh_native_vr: return L"Refresh Native VR Proxy";
            case Fix::remove_native_vr: return L"Remove Native VR Proxy";
            case Fix::opencomposite: return install_composite_label;
            case Fix::update_opencomposite: return L"Update";
            case Fix::switch_opencomposite: return app.composing ? L"Switching..." : L"Switch to Cheeky's OpenComposite";
            case Fix::roll_back: return L"Roll back";
            default: return nullptr;
            }
        };
        const float title_h = canvas.measure_height(problem.title, t::strong, room), text_h = canvas.measure_height(problem.text, t::detail, room);
        const bool alert = problem.legacy_dxgi || (!problem.harmless && (problem.fix == Fix::opencomposite || problem.fix == Fix::install_native_vr));
        std::vector<Entry> choices;
        for (const auto fix : {problem.fix, problem.also}) if (const auto* choice = label_of(fix)) {
            const bool opencomposite = fix == Fix::opencomposite || fix == Fix::update_opencomposite ||
                fix == Fix::switch_opencomposite || fix == Fix::roll_back;
            const auto* game = current_game();
            const bool scanning = opencomposite && game && game->awaiting_openxr() && app.details[game->executable].searching;
            const bool proxy = fix == Fix::install_native_vr || fix == Fix::refresh_native_vr || fix == Fix::remove_native_vr;
            const bool busy = scanning || (app.composing && (opencomposite || proxy));
            const bool enabled = !busy && (!proxy || (game && !game->path.empty()));
            choices.push_back({nullptr, choice, !problem.harmless && fix == problem.fix, enabled, [problem, fix] { repair(problem, fix); }});
        }
        const auto places = place_buttons(choices, x + 20, y + 28 + title_h + text_h, x + width - 20);
        const float height = places.empty() ? 32 + title_h + text_h : places.back().bottom() - y + 14;
        if (alert) alert_panel({x, y, width, height});
        else app.panel({x, y, width, height}, problem.harmless ? t::surface : t::warning_surface);
        canvas.text(problem.title, t::strong, {x + 20, y + 12, room, title_h + 2}, problem.harmless || alert ? t::text : t::warning, Align::leading, true);
        canvas.text(problem.text, t::detail, {x + 20, y + 16 + title_h, room, text_h + 4}, problem.harmless ? t::muted : t::text, Align::leading, true);
        for (std::size_t j = 0; j < choices.size(); ++j)
            app.button("repair-" + std::to_string(i) + (j ? "-also" : ""), places[j], choices[j].label, choices[j].primary, choices[j].click, true, choices[j].enabled);
        y += height + 10;
    }
    return y + 8;
}
// The real one: the Microsoft Store lists its games under a link that Explorer may not open.
void open_game_folder(const std::filesystem::path& program) {
    std::error_code error;
    const auto real = std::filesystem::canonical(program, error);
    const auto& path = error ? program : real;
    if (std::filesystem::is_directory(path, error)) open_folder(path);
    else show_in_folder(path);
}
float draw_help(const Game& game, float x, float y, float width) {
    auto& canvas = app.canvas;
    y = app.draw_title(L"Get help", x, y, width);
    const bool failed = !app.report_error.empty();
    const std::wstring text = app.reporting ? (app.status.reachable ? L"Collecting logs, settings and pictures of both eyes. This takes a few seconds." : L"Collecting logs, settings and crash reports...")
        : failed ? L"Could not create the ZIP: " + app.report_error
        : L"The ZIP holds Cheeky's logs, this game's settings and recent crashes" + std::wstring(app.status.reachable ? L", and pictures of both eyes" : L"") + L". Look through it before you share it.";
    const float room = width - 40, text_h = canvas.measure_height(text, t::detail, room);
    const bool can_report = !app.reporting && !game.awaiting_openxr();
    const Entry entries[]{{"report", app.reporting ? L"Creating..." : L"Create support ZIP", true, can_report, [] { create_report(false); }},
        {"report-issue", L"Report an issue...", false, can_report, [] { create_report(true); }},
        {"folder", L"Open settings folder", false, true, [name = game.executable] {
            std::string error;
            const auto file = settings_file_to_open(name, error);
            if (file.empty()) fail(error.empty() ? "No settings folder" : error.c_str());
            else show_in_folder(file);
        }},
        {"game-folder", L"Open game folder", false, !game.inspection_path().empty(), [path = game.inspection_path()] { open_game_folder(path); }}};
    const auto places = place_buttons(entries, x + 20, y + 28 + text_h, x + width - 16);
    const float bottom = places.back().bottom();
    app.panel({x, y, width, bottom + 18 - y});
    canvas.text(text, t::detail, {x + 20, y + 14, room, text_h + 4}, failed ? t::danger : t::muted, Align::leading, true);
    draw_buttons(entries, places);
    return bottom + 36;
}

float draw_diagnostics(const Game& game, float x, float y, float width) {
    const auto& page = app.info(Page::diagnostics);
    y = app.draw_header(page, x, y, width) + 4;
    if (!app.loaded) return draw_problems(x, y, width);
    const bool side_by_side = width >= 960;
    const float right_w = side_by_side ? 372.F : width, left_w = side_by_side ? width - right_w - 24 : width;
    app.tint = page.color;
    float left = app.draw_rows(page.rows(), nullptr, page.color, x, y, left_w);
    left = app.draw_dashboard(game.pid != 0, x, left, left_w);
    if (!side_by_side) left = app.draw_details(x, app.draw_details_switch(x, left, width), width);
    const float right_x = side_by_side ? x + left_w + 24 : x;
    float right = draw_problems(right_x, side_by_side ? y : left + 8, right_w);
    right = draw_help(game, right_x, right, right_w);
    right = draw_updates(right_x, app.draw_restore(right_x, right, right_w), right_w);
    if (!side_by_side) return right - 18;
    return app.draw_details(x, std::max(left, app.draw_details_switch(right_x, right, right_w)), width) - 18;
}
float draw_executable_setup(float x, float y, float width) {
    auto& canvas = app.canvas;
    constexpr float pad = 22;
    const float room = width - 2 * pad;
    const std::wstring label = L"Browse for executable\u2026";
    const float button_w = app.button_width(label), text_w = room - button_w - 24;
    const wchar_t* start = app.windows_layer == LayerState::missing
        ? L"You can edit settings now. Run Companion Setup to enable OpenXR detection, or identify the exe manually."
        : !app.layer_on()
            ? L"You can edit settings now. Turn on the OpenXR layer to detect the exe on launch. Restart the game if OpenXR was already active."
            : L"You can edit settings now. Launch it in OpenXR or inject UEVR to identify the exe. Restart if OpenXR was already active.";
    const float text_h = canvas.measure_height(start, t::detail, text_w);
    const Rect card{x, y, width, 55 + text_h};
    app.panel(card);
    canvas.fill({x, y, 5, card.h}, t::warning, 2);
    canvas.text(L"Executable not identified", t::heading, {x + pad, y + 12, text_w, 24}, t::text);
    canvas.text(start, t::detail, {x + pad, y + 38, text_w, text_h + 2}, t::muted, Align::leading, true);
    app.button("store-program", {card.right() - pad - button_w, y + (card.h - t::control_height) / 2, button_w, t::control_height}, label, false, browse_game, true);
    return card.bottom();
}
float draw_legacy_dxgi_warning(const Game& game, float x, float y, float width) {
    if (!app.checked || app.checked->setup.executable != game.executable || app.checked->setup.path != game.path ||
        app.checked->setup.install_folder != game.install_folder || game.native_vr) return y;
    const auto& problems = app.checked->problems;
    const auto problem = std::ranges::find(problems, true, &Problem::legacy_dxgi);
    if (problem == problems.end()) return y;

    constexpr wchar_t title[] = L"Old Cheeky DXGI loader found";
    constexpr wchar_t text[] = L"The old dxgi.dll can load Cheeky twice and crash the game. Close the game, then use Clean up in Diagnostics before launching again.";
    constexpr float pad = 24;
    const float room = width - 2 * pad;
    auto& canvas = app.canvas;
    const float title_h = canvas.measure_height(title, t::hero_small, room), text_h = canvas.measure_height(text, t::body, room);
    const float button_y = y + 40 + title_h + text_h;
    constexpr wchar_t label[] = L"Review cleanup in Diagnostics";
    const Rect button{x + pad, button_y, app.button_width(label), t::control_height};
    const float height = button.bottom() + 20 - y;
    alert_panel({x, y, width, height});
    canvas.text(title, t::hero_small, {x + pad, y + 18, room, title_h + 4}, t::text, Align::leading, true);
    canvas.text(text, t::body, {x + pad, y + 26 + title_h, room, text_h + 4}, t::text, Align::leading, true);
    app.button("legacy-dxgi-cleanup", button, label, true, [heading = problem->title] { app.go(Page::diagnostics, heading.c_str()); }, true);
    return y + height + 18;
}
float draw_overview(const Game& game, float x, float y, float width) {
    const bool side_by_side = width >= 720;
    const float left = side_by_side ? std::min(330.F, width * .36F) : width;
    y = draw_legacy_dxgi_warning(game, x, y, width);
    y = draw_update(x, y, width);
    if (game.awaiting_openxr()) y = draw_executable_setup(x, y, width) + 16;
    float bottom = draw_game(game, x, y, left);
    if (side_by_side) bottom = app.draw_focus_card(x, bottom + 16, left);
    const float right_x = side_by_side ? x + left + 24 : x, right_w = side_by_side ? width - left - 24 : width;
    const float right_y = side_by_side ? y : bottom + 20;
    float at = draw_hint(game, right_x, right_y, right_w);
    at = draw_dlss_note(game, right_x, at, right_w);
    for (const auto page : {Page::upscaling, Page::frame_gen, Page::dlss5, Page::headset})
        if (app.page_available(page) && (page != Page::upscaling || app.game_dlss)) at = app.draw_section(page, right_x, at, right_w);
    return std::max(bottom, at - 10);
}
float draw_welcome(float x, float y, float width) {
    y = draw_update(x, y, std::min(width, 720.F));
    const Rect card{x, y, std::min(width, 720.F), 250};
    app.badge(card, t::maroon);
    if (card.w >= 660) app.canvas.logo({card.right() - 226, y + 25, 200, 200});
    app.canvas.text(L"Add your first game", t::hero, {x + 30, y + 30, card.w - 60, 40}, t::text);
    app.canvas.text(std::wstring(L"Choose an installed game or browse for its executable. Cheeky starts in OpenXR games through its installed layer. For native SteamVR or LibOVR, choose a per-game setup after adding it.") +
        (offers_uevr() ? L" For UEVR games, use " + std::wstring(uevr_label()) + L" at the left." : L""),
        t::body, {x + 30, y + 80, std::min(card.w - 60, 400.F), 100}, t::text, Align::leading, true);
    app.badge_finish(card);
    app.button("first", {x + 30, y + 190, 150, t::control_height + 4}, L"Add a game...", true, add_game, true);
    return card.bottom();
}

// Asks before anything is put in UEVR's folder, or taken out of it.
float draw_uevr_setup(float x, float y, float width) {
    auto& canvas = app.canvas;
    auto& setup = *app.uevr_setup;
    const bool update = setup.look.state == UevrState::outdated;
    width = std::min(width, 820.F);
    const float room = width - 40;
    const auto root = uevr_root();
    const auto note = [&](const std::wstring& text) {
        const float h = canvas.measure_height(text, t::detail, room);
        canvas.text(text, t::detail, {x + 4, y, room, h + 4}, t::muted, Align::leading, true);
        y += h + 12;
    };
    y = app.draw_title(update ? L"Update for UEVR" : L"Set up for UEVR", x, y, width);
    note(L"UEVR then starts Cheeky in the games you turn on in this app. Use OpenXR in UEVR, not OpenVR. These files go to UEVR's folder for all games:");
    const auto paths = [&](const std::vector<std::filesystem::path>& files, float at) {
        for (const auto& file : files) {
            const auto name = file.lexically_relative(root).wstring();
            const float h = canvas.measure_height(name, t::detail, room);
            canvas.text(name, t::detail, {x + 20, at, room, h + 4}, t::text, Align::leading, true);
            at += h + 5;
        }
        return at;
    };
    const auto paths_height = [&](const std::vector<std::filesystem::path>& files) {
        float h{};
        for (const auto& file : files) h += canvas.measure_height(file.lexically_relative(root).wstring(), t::detail, room) + 5;
        return h;
    };
    std::vector<std::filesystem::path> added;
    for (const auto& file : uevr_files({}, root)) added.push_back(file.target);
    const float added_h = paths_height(added) + 23;
    app.panel({x, y, width, added_h});
    paths(added, y + 14);
    y += added_h + 18;
    if (!setup.games.empty()) {
        y = app.draw_title(L"Games found in UEVR", x, y, width);
        note(L"Those chosen here are added to your list. Cheeky is off in them until you turn it on, unless it was on in UEVR.");
        constexpr float row = 58;
        app.panel({x, y, width, row * setup.games.size()});
        for (std::size_t i = 0; i < setup.games.size(); ++i) {
            const auto& choice = setup.games[i];
            const Rect r{x, y + row * i, width, row};
            if (i) canvas.line(x + 20, r.y, x + width - 20, r.y, t::line, 1);
            canvas.text(choice.name, t::strong, {x + 20, r.y + 9, width - 110, 22}, t::text);
            canvas.text(choice.game.program.filename().wstring(), t::detail, {x + 20, r.y + 31, width - 110, 18}, t::muted);
            app.switch_control("uevr-game-" + std::to_string(i), x + width - 20, r.y + row / 2, choice.add, r, [i] { if (app.uevr_setup) { auto& add = app.uevr_setup->games[i].add; add = !add; app.redraw(); } });
        }
        y += row * setup.games.size() + 18;
    }
    if (!setup.look.old.empty()) {
        y = app.draw_title(L"Older Cheeky files", x, y, width);
        note(L"UEVR would load them too, and only one Cheeky can be in a game. Settings and your own copies of UEVR's folders stay.");
        const float row = 46, height = row + paths_height(setup.look.old) + 20;
        app.panel({x, y, width, height}, setup.remove_old ? t::surface : t::warning_surface);
        canvas.text(L"Move them to the Recycle Bin", t::strong, {x + 20, y, width - 110, row}, t::text);
        app.switch_control("uevr-old", x + width - 20, y + row / 2, setup.remove_old, {x, y, width, row}, [] { if (app.uevr_setup) { app.uevr_setup->remove_old = !app.uevr_setup->remove_old; app.redraw(); } });
        canvas.line(x + 20, y + row, x + width - 20, y + row, t::line, 1);
        paths(setup.look.old, y + row + 10);
        y += height + 18;
    }
    const Entry entries[]{{"uevr-go", update ? L"Update" : L"Set up", true, true, [] { if (app.uevr_setup) { const auto chosen = *app.uevr_setup; set_up_uevr(chosen); } }},
        {"uevr-cancel", L"Cancel", false, true, [] { app.uevr_setup.reset(); app.scroll = 0; app.redraw(); }}};
    const auto places = place_buttons(entries, x, y, x + width);
    draw_buttons(entries, places);
    return places.back().bottom() + 10;
}

// ---- Auto Inject ----
namespace ai = cheeky::companion::auto_inject;
void read_injectors(AutoInjectSetup& setup) {
    setup.injectors = ai::injectors();
    if (!setup.plan.injector.empty() && std::none_of(setup.injectors.begin(), setup.injectors.end(), [&](const std::wstring& path) { return lower(path) == lower(setup.plan.injector); }))
        setup.injectors.push_back(setup.plan.injector);
    setup.labels.clear();
    for (const auto& path : setup.injectors) setup.labels.push_back(std::filesystem::path(path).parent_path().filename().wstring());
}
// turn_on: it was being turned on, so Save keeps it on.
void open_auto_setup(const Game& game, bool turn_on = false) {
    auto setup = std::make_unique<AutoInjectSetup>();
    setup->executable = game.executable;
    setup->name = game.name;
    setup->plan = ai::load(game.executable);
    setup->set_up = ai::is_set_up(setup->plan);
    if (turn_on) setup->plan.enabled = true;
    if (setup->plan.steps.empty()) setup->plan.steps = ai::press_any();
    read_injectors(*setup);
    if (setup->plan.injector.empty() && !setup->injectors.empty()) setup->plan.injector = setup->injectors.front();
    setup->others = ai::games_with_steps(game.executable);
    for (const auto& other : setup->others) setup->other_names.push_back(display_name(other));
    app.uevr_setup.reset();
    app.popup = {}; app.scroll = 0; app.focus.clear();
    app.auto_setup = std::move(setup);
    app.redraw();
}
void add_injector() {
    const auto path = choose_file(L"Choose UEVR's injector", L"UEVR injector (UEVRInjector.exe)\0UEVRInjector.exe\0Programs (*.exe)\0*.exe\0");
    if (path.empty() || !app.auto_setup) return;
    if (!ai::is_injector(path)) {
        MessageBoxW(app.window, L"Not a UEVR injector. UEVRBackend.dll should be in the same folder.", L"Cheeky Companion", MB_ICONINFORMATION);
        return;
    }
    if (!ai::add_injector(path.wstring())) { fail("Could not remember the injector"); return; }
    app.auto_setup->plan.injector = path.wstring();
    read_injectors(*app.auto_setup);
    app.redraw();
}
void close_auto_setup(bool keep) {
    if (!app.auto_setup) return;
    if (keep) {
        auto& setup = *app.auto_setup;
        setup.editing = -1;
        if (!setup.set_up) setup.plan.enabled = true; // Enable.
        setup.problem = ai::problem(setup.plan);
        if (!setup.problem.empty()) { app.redraw(); return; }
        if (!ai::save(setup.executable, setup.plan)) { fail("Could not save Auto Inject"); return; }
    }
    app.auto_setup.reset();
    app.popup = {}; app.scroll = 0;
    app.redraw();
}
// Changes the page's steps, if it is still open and the step is still there.
void edit_step(std::size_t i, const std::function<void(ai::Step&)>& change) {
    if (!app.auto_setup || i >= app.auto_setup->plan.steps.size()) return;
    change(app.auto_setup->plan.steps[i]);
    app.auto_setup->problem.clear();
    app.redraw();
}
// Choices side by side, as the settings pages show few short ones.
void segmented(const std::string& id, float right, float middle, std::initializer_list<const wchar_t*> labels, int chosen, std::function<void(int)> pick) {
    auto& canvas = app.canvas;
    float each{};
    for (const auto* label : labels) each = std::max(each, canvas.measure(label, t::value) + 24);
    const int count = static_cast<int>(labels.size());
    const Rect track{right - each * count, middle - t::control_height / 2, each * count, t::control_height};
    canvas.fill(track, t::raised, t::control_radius);
    app.add_hit({track, id, {}, {}, [pick, chosen, count](int d) { if (chosen + d >= 0 && chosen + d < count) pick(chosen + d); }, true});
    int i = 0;
    for (const auto* label : labels) {
        const Rect part{track.x + each * i, track.y, each, track.h};
        if (i == chosen) canvas.fill(part.inset(3, 3), app.tint, t::control_radius - 2);
        else if (app.over(part)) canvas.fill(part.inset(3, 3), t::raised_hover, t::control_radius - 2);
        canvas.text(label, t::value, part, i == chosen ? t::on_accent : t::text, Align::center);
        app.hits.push_back({part, {}, [pick, i, id] { app.focus = id; pick(i); }, {}, {}, true});
        ++i;
    }
}
void dropdown(const std::string& id, const Rect& box, const std::wstring& shown, std::vector<Option> options, int current, std::function<void(int)> pick) {
    auto& canvas = app.canvas;
    const bool any = !options.empty();
    canvas.fill(box, any && app.over(box) ? t::raised_hover : t::raised, t::control_radius);
    canvas.text(shown, t::value, {box.x + 12, box.y, box.w - 40, box.h}, any ? t::text : t::muted);
    app.chevron(box.right() - 17, box.y + box.h / 2, t::muted, true);
    if (any) app.add_hit({box, id, [box, options = std::move(options), current, pick] { app.popup = {&picker_row, options, box, -1, pick, current}; app.redraw(); }, {}, {}, true});
}
// "-  5 min  +"
void stepper(const std::string& id, float right, float middle, const std::wstring& shown, std::function<void(int)> change) {
    auto& canvas = app.canvas;
    constexpr float w = 136, end = 34;
    const Rect box{right - w, middle - t::control_height / 2, w, t::control_height};
    canvas.fill(box, t::raised, t::control_radius);
    for (const int sign : {-1, 1}) {
        const Rect part{sign < 0 ? box.x : box.right() - end, box.y, end, box.h};
        const bool hot = app.over(part);
        if (hot) canvas.fill(part.inset(3, 3), t::raised_hover, t::control_radius - 2);
        const float cx = part.x + part.w / 2;
        canvas.line(cx - 5, middle, cx + 5, middle, hot ? t::text : t::muted, 1.8F);
        if (sign > 0) canvas.line(cx, middle - 5, cx, middle + 5, hot ? t::text : t::muted, 1.8F);
        app.hits.push_back({part, {}, [change, sign, id] { app.focus = id; change(sign); }, {}, {}, true});
    }
    canvas.text(shown, t::value, {box.x + end, box.y, box.w - 2 * end, box.h}, t::text, Align::center);
    app.add_hit({box, id, {}, {}, change, true});
}
// One line of text, typed into while it has the caret.
void text_field(const std::string& id, const Rect& r, std::size_t step, const std::wstring& text, const wchar_t* placeholder) {
    auto& canvas = app.canvas;
    auto& setup = *app.auto_setup;
    const bool editing = setup.editing == static_cast<int>(step);
    canvas.fill(r, t::rail, t::control_radius);
    canvas.stroke(r, editing ? app.tint : app.over(r) ? t::border : t::line, editing ? 1.5F : 1.F, t::control_radius);
    const Rect inner{r.x + 12, r.y, r.w - 24, r.h};
    const float caret_x = editing ? canvas.measure(text.substr(0, std::min(setup.caret, text.size())), t::value) : 0;
    const float shift = std::max(0.F, caret_x - inner.w + 2);
    canvas.push_clip(inner);
    if (text.empty()) canvas.text(placeholder, t::value, inner, t::disabled);
    else canvas.text(text, t::value, {inner.x - shift, inner.y, 4000, inner.h}, t::text);
    if (editing) canvas.fill({inner.x - shift + caret_x, r.y + 8, 1.5F, r.h - 16}, t::text);
    canvas.pop_clip();
    app.add_hit({r, id, [step, inner, shift] {
        if (!app.auto_setup || step >= app.auto_setup->plan.steps.size()) return;
        auto& setup = *app.auto_setup;
        const auto& text = setup.plan.steps[step].text;
        // The caret goes to the nearest gap between letters.
        std::size_t caret = 0;
        for (const float at = app.mouse_x - inner.x + shift; caret < text.size() && app.canvas.measure(text.substr(0, caret + 1), t::value) - 3 < at;) ++caret;
        setup.editing = static_cast<int>(step);
        setup.caret = caret;
        app.redraw();
    }, {}, {}, true});
}
// Keys while a text field has the caret. Returns whether it took the key.
bool text_key(WPARAM key) {
    if (!app.auto_setup || app.auto_setup->editing < 0) return false;
    auto& setup = *app.auto_setup;
    if (static_cast<std::size_t>(setup.editing) >= setup.plan.steps.size()) { setup.editing = -1; return false; }
    auto& text = setup.plan.steps[setup.editing].text;
    setup.caret = std::min(setup.caret, text.size());
    switch (key) {
    case VK_BACK: if (setup.caret) text.erase(--setup.caret, 1); break;
    case VK_DELETE: if (setup.caret < text.size()) text.erase(setup.caret, 1); break;
    case VK_LEFT: if (setup.caret) --setup.caret; break;
    case VK_RIGHT: if (setup.caret < text.size()) ++setup.caret; break;
    case VK_HOME: setup.caret = 0; break;
    case VK_END: setup.caret = text.size(); break;
    case VK_RETURN: case VK_ESCAPE: setup.editing = -1; break;
    case VK_TAB: setup.editing = -1; app.redraw(); return false; // On to the next control.
    default: return VK_SPACE <= key && key <= 'Z'; // Typed: it comes as WM_CHAR.
    }
    setup.problem.clear();
    app.redraw();
    return true;
}
void text_char(wchar_t c) {
    if (!app.auto_setup || app.auto_setup->editing < 0 || c < 0x20 || c == 0x7F) return;
    auto& setup = *app.auto_setup;
    if (static_cast<std::size_t>(setup.editing) >= setup.plan.steps.size()) return;
    auto& text = setup.plan.steps[setup.editing].text;
    if (text.size() >= 200) return;
    setup.caret = std::min(setup.caret, text.size());
    text.insert(setup.caret++, 1, c);
    setup.problem.clear();
    app.redraw();
}
std::wstring seconds_text(int seconds) { return std::to_wstring(seconds) + L" s"; }
int next_seconds(int seconds, int direction) {
    const int step = seconds + direction < 10 || (seconds == 10 && direction < 0) ? 1 : 5;
    return std::clamp(seconds + direction * step, 0, ai::longest_wait);
}
void copy_menu(const Rect& anchor) {
    if (!app.auto_setup || app.auto_setup->others.empty()) return;
    const auto menu = CreatePopupMenu();
    for (std::size_t i = 0; i < app.auto_setup->others.size(); ++i) AppendMenuW(menu, MF_STRING, i + 1, app.auto_setup->other_names[i].c_str());
    POINT at{static_cast<LONG>(anchor.x * app.window_canvas.scale()), static_cast<LONG>(anchor.bottom() * app.window_canvas.scale())};
    ClientToScreen(app.window, &at);
    const auto chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, app.window, nullptr);
    DestroyMenu(menu);
    if (chosen <= 0 || !app.auto_setup || static_cast<std::size_t>(chosen) > app.auto_setup->others.size()) return;
    auto& setup = *app.auto_setup;
    ai::copy_from(setup.plan, ai::load(setup.others[chosen - 1]));
    if (setup.plan.steps.empty()) setup.plan.steps = ai::press_any();
    read_injectors(setup);
    setup.editing = -1; setup.problem.clear();
    app.redraw();
}
float draw_auto_setup(float x, float y, float width) {
    auto& canvas = app.canvas;
    auto& setup = *app.auto_setup;
    auto& plan = setup.plan;
    width = std::min(width, 820.F);
    app.tint = t::accent;
    constexpr float pad = 20;
    const float right = x + width - pad;
    const auto note = [&](const std::wstring& text) {
        const float h = canvas.measure_height(text, t::detail, width - 40);
        canvas.text(text, t::detail, {x + 4, y, width - 40, h + 4}, t::muted, Align::leading, true);
        y += h + 12;
    };
    // A row's height, from its help beside a control `control_w` wide.
    const auto row_height = [&](const std::wstring& help, float control_w) {
        return help.empty() ? 54.F : canvas.measure_height(help, t::detail, width - 2 * pad - control_w - 24) + 46;
    };
    const auto row_text = [&](float top, float height, const wchar_t* label, const std::wstring& help, float control_w) {
        const float room = width - 2 * pad - control_w - 24;
        canvas.text(label, t::strong, {x + pad, help.empty() ? top + height / 2 - 12 : top + 10, room, 24}, t::text);
        if (!help.empty()) canvas.text(help, t::detail, {x + pad, top + 34, room, height - 34}, t::muted, Align::leading, true);
    };
    const auto divider = [&](float top) { canvas.line(x + pad, top, right, top, t::line, 1); };

    y = app.draw_title((L"Auto Inject \u00B7 " + setup.name).c_str(), x, y, width);
    note(L"When you press Launch, Cheeky starts the game, runs these steps, then starts UEVR minimised and attaches it. Starting the game anywhere else leaves UEVR to you.");

    // ---- The whole plan ----
    {
        const std::wstring add_label = L"Add injector...";
        const float add_w = app.button_width(add_label), list_w = 280, injector_w = list_w + 10 + add_w;
        const std::wstring folder = plan.injector.empty() ? L"Choose UEVRInjector.exe. Its folder must have UEVRBackend.dll." : std::filesystem::path(plan.injector).parent_path().wstring();
        const float injector_h = row_height(folder, injector_w);
        const std::wstring give_up_help = L"If the steps are not done by then, Cheeky stops. The game keeps running.";
        const float give_up_h = row_height(give_up_help, 136);
        app.panel({x, y, width, injector_h + give_up_h});
        row_text(y, injector_h, L"UEVR injector", folder, injector_w);
        const float middle = y + injector_h / 2;
        std::vector<Option> options;
        int current = -1;
        for (std::size_t i = 0; i < setup.labels.size(); ++i) {
            options.push_back({static_cast<int>(i), setup.labels[i].c_str()});
            if (lower(setup.injectors[i]) == lower(plan.injector)) current = static_cast<int>(i);
        }
        dropdown("ai-injector", {right - injector_w, middle - t::control_height / 2, list_w, t::control_height},
            current >= 0 ? setup.labels[current] : std::wstring(L"None yet"), std::move(options), current,
            [](int i) { if (app.auto_setup && i >= 0 && static_cast<std::size_t>(i) < app.auto_setup->injectors.size()) { app.auto_setup->plan.injector = app.auto_setup->injectors[i]; app.redraw(); } });
        app.button("ai-add-injector", {right - add_w, middle - t::control_height / 2, add_w, t::control_height}, add_label, false, add_injector, true);
        y += injector_h;
        divider(y);
        row_text(y, give_up_h, L"Give up after", give_up_help, 136);
        stepper("ai-give-up", right, y + give_up_h / 2, std::to_wstring(plan.give_up / 60) + L" min", [](int d) {
            if (!app.auto_setup) return;
            auto& p = app.auto_setup->plan;
            p.give_up = std::clamp((p.give_up / 60 + d) * 60, ai::shortest_give_up, ai::longest_give_up);
            app.redraw();
        });
        y += give_up_h + 18;
    }

    // ---- Steps ----
    y = app.draw_title(L"Steps", x, y, width);
    note(L"They start once the game's window is open. The last step injects UEVR.");
    const auto& steps = plan.steps;
    for (std::size_t i = 0; i < steps.size(); ++i) {
        const auto& step = steps[i];
        const bool text = step.wait == ai::Wait::text, key = step.action == ai::Action::key;
        constexpr float header_h = 58, field_w = 330;
        const std::wstring text_help = L"Every phrase must be on screen at once. Case and punctuation don't matter. Separate phrases with commas.";
        const std::wstring delay_help = i == 0 ? L"Counted from the game's window opening." : L"Counted from the step before.";
        const std::wstring front_help = L"Some games ignore keys while they are in the background.";
        const float wait_h = 54, text_h = row_height(text_help, field_w), then_wait_h = row_height(L"After the text shows.", 136), delay_h = row_height(delay_help, 136);
        const float action_h = 54, key_h = 54, front_h = row_height(front_help, t::switch_width);
        const float height = header_h + wait_h + (text ? text_h + then_wait_h : delay_h) + action_h + (key ? key_h + front_h : 0);
        app.panel({x, y, width, height});
        // Header: its number on a printed block, what it does, and a cross.
        const Rect block{x + pad, y + 14, 30, 30};
        canvas.fill(block, t::dlss5_block, 4);
        canvas.stroke(block, t::cream, 1.5F, 4);
        canvas.text(std::to_wstring(i + 1), t::hero_small, block, t::cream, Align::center);
        canvas.text(ai::summary(step), t::heading, {block.right() + 14, y + 17, width - 2 * pad - 90, 24}, t::text);
        if (steps.size() > 1) {
            const Rect cross{right - 26, y + 16, 26, 26};
            const bool aimed = app.over(cross);
            if (aimed) canvas.fill(cross, t::raised_hover, 4);
            const float cx = cross.x + 13, cy = cross.y + 13;
            for (const float side : {-1.F, 1.F}) canvas.line(cx - 4, cy - 4 * side, cx + 4, cy + 4 * side, aimed ? t::cream : t::muted, 1.6F);
            app.add_hit({cross, "ai-remove-" + std::to_string(i), [i] {
                if (!app.auto_setup || i >= app.auto_setup->plan.steps.size()) return;
                auto& all = app.auto_setup->plan.steps;
                all.erase(all.begin() + static_cast<std::ptrdiff_t>(i));
                app.auto_setup->editing = -1; app.auto_setup->problem.clear(); app.focus.clear();
                app.redraw();
            }, {}, {}, true}, 4);
        }
        float top = y + header_h;
        const auto id = [&](const char* part) { return std::string("ai-") + part + '-' + std::to_string(i); };
        divider(top);
        row_text(top, wait_h, L"Wait for", {}, 260);
        segmented(id("wait"), right, top + wait_h / 2, {L"Fixed delay", L"Text on screen"}, text ? 1 : 0,
            [i](int to) { edit_step(i, [to](ai::Step& s) { s.wait = to ? ai::Wait::text : ai::Wait::delay; if (s.wait == ai::Wait::text && s.seconds > 10) s.seconds = 3; }); });
        top += wait_h;
        divider(top);
        if (text) {
            row_text(top, text_h, L"Text", text_help, field_w);
            text_field(id("text"), {right - field_w, top + text_h / 2 - t::control_height / 2, field_w, t::control_height}, i, step.text, L"press any");
            top += text_h;
            divider(top);
            row_text(top, then_wait_h, L"Then wait", L"After the text shows.", 136);
            stepper(id("after"), right, top + then_wait_h / 2, seconds_text(step.seconds), [i](int d) { edit_step(i, [d](ai::Step& s) { s.seconds = next_seconds(s.seconds, d); }); });
            top += then_wait_h;
        } else {
            row_text(top, delay_h, L"Delay", delay_help, 136);
            stepper(id("delay"), right, top + delay_h / 2, seconds_text(step.seconds), [i](int d) { edit_step(i, [d](ai::Step& s) { s.seconds = next_seconds(s.seconds, d); }); });
            top += delay_h;
        }
        divider(top);
        row_text(top, action_h, L"Then", {}, 260);
        segmented(id("action"), right, top + action_h / 2, {L"Press key", L"Inject UEVR"}, key ? 0 : 1,
            [i](int to) { edit_step(i, [to](ai::Step& s) { s.action = to ? ai::Action::inject : ai::Action::key; }); });
        top += action_h;
        if (key) {
            divider(top);
            row_text(top, key_h, L"Key", {}, 280);
            std::vector<Option> options;
            for (const auto& known : ai::keys) options.push_back({static_cast<int>(known.key), known.name});
            dropdown(id("key"), {right - 280, top + key_h / 2 - t::control_height / 2, 280, t::control_height}, ai::key_name(step.key), std::move(options), static_cast<int>(step.key),
                [i](int to) { edit_step(i, [to](ai::Step& s) { s.key = static_cast<unsigned>(to); }); });
            top += key_h;
            divider(top);
            row_text(top, front_h, L"Bring game to front", front_help, t::switch_width);
            app.switch_control(id("front"), right, top + front_h / 2, step.front, {x, top, width, front_h}, [i] { edit_step(i, [](ai::Step& s) { s.front = !s.front; }); });
        }
        y += height + 14;
    }

    // ---- Adding steps ----
    {
        const std::vector<Entry> starts{{"ai-press-any", L"Press Any", false, true, [] { if (app.auto_setup) { app.auto_setup->plan.steps = ai::press_any(); app.auto_setup->editing = -1; app.auto_setup->problem.clear(); app.redraw(); } }},
            {"ai-after-60", L"Inject after 60 s", false, true, [] { if (app.auto_setup) { app.auto_setup->plan.steps = ai::inject_after_60(); app.auto_setup->editing = -1; app.auto_setup->problem.clear(); app.redraw(); } }},
            {"ai-copy", L"Copy from...", false, !setup.others.empty(), {}}};
        float starts_w = -10;
        for (const auto& entry : starts) starts_w += app.button_width(entry.label) + 10;
        const std::wstring start_label = L"Start from";
        const float label_w = canvas.measure(start_label, t::detail) + 12;
        app.button("ai-add-step", {x, y, app.button_width(L"+  Add step"), t::control_height}, L"+  Add step", false, [] {
            if (!app.auto_setup) return;
            auto& all = app.auto_setup->plan.steps;
            // Before the step that injects, which stays last.
            if (!all.empty() && all.back().action == ai::Action::inject) all.insert(all.end() - 1, ai::Step{ai::Wait::text, {}, 0, ai::Action::key});
            else all.push_back(ai::Step{});
            app.auto_setup->problem.clear();
            app.redraw();
        }, true);
        float bx = x + width - starts_w;
        if (bx - label_w < x + app.button_width(L"+  Add step") + 16) { y += t::control_height + 10; bx = x + width - starts_w; }
        canvas.text(start_label, t::detail, {bx - label_w, y, label_w, t::control_height}, t::muted);
        for (const auto& entry : starts) {
            const float w = app.button_width(entry.label);
            const Rect place{bx, y, w, t::control_height};
            if (std::string_view(entry.id) == "ai-copy") app.button(entry.id, place, entry.label, false, [place] { copy_menu(place); }, true, entry.enabled);
            else app.button(entry.id, place, entry.label, false, entry.click, true);
            bx += w + 10;
        }
        y += t::control_height + 24;
    }

    if (const auto problem = !setup.problem.empty() ? setup.problem : ai::problem(plan.steps); !problem.empty()) {
        const float h = canvas.measure_height(problem, t::detail, width - 40);
        canvas.text(problem, t::detail, {x + 4, y, width - 40, h + 4}, setup.problem.empty() ? t::muted : t::warning, Align::leading, true);
        y += h + 14;
    }
    const Entry entries[]{{"ai-save", setup.set_up ? L"Save" : L"Enable", true, true, [] { close_auto_setup(true); }},
        {"ai-cancel", L"Cancel", false, true, [] { close_auto_setup(false); }}};
    const auto places = place_buttons(entries, x, y, x + width);
    draw_buttons(entries, places);
    return places.back().bottom() + 10;
}
bool auto_running(const std::wstring& executable) { return app.auto_run && app.auto_run->executable == executable && app.auto_run->busy(); }
// Launch in a UEVR game with Auto Inject on. False: it is off, so Launch does as always.
bool start_auto_inject(const Game& game) {
    if (game.uevr.empty()) return false;
    auto plan = ai::load(game.executable);
    if (!plan.enabled) return false;
    if (app.auto_run && app.auto_run->busy()) {
        if (app.auto_run->executable != game.executable) MessageBoxW(app.window, L"Auto Inject is still at work for another game. Wait for it, or stop it there first.", L"Cheeky Companion", MB_ICONINFORMATION);
        return true;
    }
    app.auto_run.reset();
    if (const auto wrong = ai::problem(plan); !wrong.empty()) { open_auto_setup(game); app.auto_setup->problem = wrong; return true; }
    if (!locate_game(game.executable)) return true;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    const unsigned id = ++app.auto_runs;
    app.auto_run = AutoRun{game.executable, cancel, id, {ai::Stage::launching, 0, {}}, false};
    app.redraw();
    std::thread([executable = game.executable, plan = std::move(plan), cancel, id, window = app.window] {
        ai::run(executable, plan, *cancel, [&](ai::Progress progress) {
            auto message = std::make_unique<AutoMessage>(AutoMessage{id, std::move(progress)});
            if (PostMessageW(window, auto_message, 0, reinterpret_cast<LPARAM>(message.get()))) message.release();
        });
    }).detach();
    return true;
}
void receive_auto(std::unique_ptr<AutoMessage> message) {
    if (!app.auto_run || app.auto_run->id != message->id) return; // From one that was replaced.
    auto& run = *app.auto_run;
    run.progress = std::move(message->progress);
    using enum ai::Stage;
    const auto stage = run.progress.stage;
    run.finished = stage == done || stage == already || stage == failed || stage == gave_up || stage == cancelled;
    if (stage == done || stage == cancelled) app.auto_run.reset(); // The badge says Live once Cheeky answers in the game.
    app.redraw();
}
// One or two words for the badge beside Launch.
std::wstring auto_word(const AutoRun& run) {
    using enum ai::Stage;
    switch (run.progress.stage) {
    case launching: return L"Launching";
    case reading: return L"Reading screen";
    case key_sent: return L"Key sent";
    case waiting: return L"Waiting " + std::to_wstring(run.progress.seconds) + L"s";
    case injecting: return L"Injecting";
    case already: return L"UEVR loaded";
    case gave_up: return L"Gave up";
    case failed: return L"Inject failed";
    default: return {};
    }
}
// The small part on the right of Launch, in UEVR games.
void auto_inject_menu(const Game game, const Rect& anchor) { // A copy: the list can change while the menu is open.
    if (app.auto_run && !app.auto_run->busy()) app.auto_run.reset();
    auto plan = ai::load(game.executable);
    const auto menu = CreatePopupMenu();
    // On and off only once it is set up; the tick says which it is.
    const bool set_up = ai::is_set_up(plan);
    if (set_up) AppendMenuW(menu, MF_STRING | (plan.enabled ? MF_CHECKED : MF_UNCHECKED), 1, L"Auto Inject");
    AppendMenuW(menu, MF_STRING, 2, set_up ? L"Change setup..." : L"Set up Auto Inject...");
    POINT at{static_cast<LONG>(anchor.right() * app.window_canvas.scale()), static_cast<LONG>((anchor.bottom() + 4) * app.window_canvas.scale())};
    ClientToScreen(app.window, &at);
    const auto chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_RIGHTALIGN, at.x, at.y, 0, app.window, nullptr);
    DestroyMenu(menu);
    if (chosen == 2) { open_auto_setup(game); return; }
    if (chosen != 1) return;
    if (!plan.enabled && !ai::problem(plan).empty()) { open_auto_setup(game, true); return; } // Its injector is gone, say: it shows what to fix.
    plan.enabled = !plan.enabled;
    if (!ai::save(game.executable, plan)) fail("Could not change Auto Inject");
    app.redraw();
}

// ---- Window ----
const wchar_t* layer_switch_note() {
    if (app.layer_busy) return L"Asking Windows...";
    if (app.windows_layer == LayerState::missing)
        return pending_selection(app.selected) ? L"Run Companion Setup" : L"See Diagnostics";
    if (app.layer_off == (app.windows_layer == LayerState::off)) return nullptr;
    return app.layer_off ? L"Windows: still on" : L"Off in Windows";
}
// The whole layer, for all games.
void draw_layer_switch(const Rect& r, const wchar_t* note) {
    auto& canvas = app.canvas;
    const bool on = app.layer_on(), missing = app.windows_layer == LayerState::missing;
    canvas.fill(r, app.over(r) ? t::surface : t::rail);
    if (!on) canvas.fill(r, t::warning_surface);
    canvas.wear(r, .16F, t::cream);
    canvas.fill({r.x, r.y, r.w, 1}, {t::cream, .55F});
    canvas.fill({r.x, r.y + 3, r.w, 1}, {t::cream, .25F});
    canvas.text(L"OpenXR layer", t::strong, {r.x + 13, r.y + 11, r.w - 20, 20}, t::text);
    canvas.text(missing ? L"Missing" : on ? L"On" : L"Off", t::strong, {r.x + 13, r.y + 35, 62, 20}, !on ? t::warning : t::live);
    if (note) canvas.text(note, t::rail_name, {r.x + 13, r.y + 60, r.w - 16, 14}, t::muted);
    const auto tint = std::exchange(app.tint, t::accent);
    app.switch_control("layer", r.right() - 13, r.y + 45, on, r, [on] { set_layer(!on); }, false);
    app.tint = tint;
}
void open_web_link(const wchar_t* url) {
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(app.window, L"open", url, nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        MessageBoxW(app.window, L"Could not open the link in your browser.", L"Cheeky Companion", MB_ICONWARNING);
}
void open_discord() {
    SHELLEXECUTEINFOW launch{sizeof(launch)};
    launch.fMask = SEE_MASK_FLAG_NO_UI;
    launch.hwnd = app.window;
    launch.lpVerb = L"open";
    launch.lpFile = L"discord://-/channels/747967102895390741/1553219389258465350";
    launch.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&launch))
        open_web_link(L"https://discord.com/channels/747967102895390741/1553219389258465350");
}
void draw_rail_links(const Rect& donate, const Rect& discord) {
    auto& canvas = app.canvas;
    canvas.fill(donate, app.over(donate) ? t::donate_hover : t::donate, t::control_radius);
    canvas.wear(donate, .24F, t::navy);
    canvas.stroke(donate, {t::cream, .26F}, 1, t::control_radius);
    canvas.text(L"Donate", t::strong, donate, t::text, Align::center);
    app.add_hit({donate, "donate", [] { open_web_link(L"https://linktr.ee/clarkcheekykent"); }});

    app.window_canvas.resource_image(IDR_DISCORD_LOGO, discord, app.over(discord) ? 1.F : .8F);
    canvas.wear(discord, .24F, t::navy);
    app.add_hit({discord, "discord", open_discord}, 6);
}
void draw_rail(float height) {
    auto& canvas = app.canvas;
    canvas.fill({0, 0, t::rail_width, height}, t::rail);
    canvas.wear({0, 0, t::rail_width, height}, .16F, t::cream);
    canvas.fill({t::rail_width - 1, 0, 1, height}, {t::cream, .35F});
    constexpr float logo = 92;
    canvas.logo({(t::rail_width - 1 - logo) / 2, 12, logo, logo});
    canvas.text(L"Cheeky", t::brand, {0, 106, t::rail_width - 1, 28}, t::cream, Align::center);
    canvas.text(L"Companion " + wide(CHEEKY_VERSION), t::rail_name, {0, 134, t::rail_width - 1, 14}, t::muted, Align::center);
    constexpr float link_margin = 10, link_gap = 6, footer_gap = 6;
    constexpr float donate_w = t::rail_width - 1 - 2 * link_margin - link_gap - t::control_height;
    const auto* note = layer_switch_note();
    const float links_y = height - t::control_height - link_margin, layer_h = note ? 82.F : 62.F;
    const Rect layer{0, links_y - footer_gap - layer_h, t::rail_width - 1, layer_h};
    const bool uevr = offers_uevr();
    const Rect list{0, t::rail_head, t::rail_width, layer.y - t::rail_head - 58 - (uevr ? t::control_height + 12 : 0)};
    constexpr float row = 84;
    app.rail_scroll_max = std::max(0.F, row * app.games.size() - list.h);
    if (std::exchange(app.reveal_selected_game, false) && list.h >= row) {
        const auto selected = std::ranges::find(app.games, app.selected, &Game::executable);
        if (selected != app.games.end()) {
            const float top = row * static_cast<float>(selected - app.games.begin());
            app.rail_scroll = std::clamp(app.rail_scroll, top + row - list.h, top);
        }
    }
    app.rail_scroll = std::clamp(app.rail_scroll, 0.F, app.rail_scroll_max);
    canvas.push_clip({0, list.y, t::rail_width + 12, list.h});
    for (std::size_t i = 0; i < app.games.size(); ++i) {
        const auto& game = app.games[i];
        const Rect r{0, list.y + row * i - app.rail_scroll, t::rail_width, row};
        if (r.bottom() < list.y || r.y > list.bottom()) continue;
        const bool chosen = game.executable == app.selected, next_chosen = i + 1 < app.games.size() && app.games[i + 1].executable == app.selected;
        if (chosen) {
            const float tip = r.y + row / 2;
            canvas.polygon({D2D1::Point2F(r.right() - 1, tip - 12), D2D1::Point2F(r.right() + 11, tip), D2D1::Point2F(r.right() - 1, tip + 12)}, t::cream);
            canvas.polygon({D2D1::Point2F(r.right() - 3, tip - 10), D2D1::Point2F(r.right() + 8, tip), D2D1::Point2F(r.right() - 3, tip + 10)}, t::maroon);
            canvas.fill(r, t::maroon);
            canvas.fill({r.x, r.y, r.w, 2}, t::cream);
            canvas.fill({r.x, r.y + 4, r.w, 1}, {t::cream, .55F});
            canvas.fill({r.x, r.bottom() - 5, r.w, 1}, {t::cream, .55F});
            canvas.fill({r.x, r.bottom() - 2, r.w, 2}, t::cream);
            canvas.wear(r, .34F, t::navy);
        } else {
            if (app.over(r) && list.contains(app.mouse_x, app.mouse_y)) canvas.fill(r, t::surface);
            canvas.fill({0, r.y, 4, r.h}, game.pid ? t::live : game.enabled ? t::accent : t::switch_off);
            if (!next_chosen) canvas.fill({16, r.bottom() - 1, r.w - 28, 1}, t::line);
        }
        const bool active = chosen || game.enabled || game.pid;
        const auto& icon = app.details[game.executable].icon;
        if (icon) app.draw_icon(icon, {16, r.y + 9, 36, 36}, active ? 1 : .5F);
        else canvas.text(short_code(game.name), t::rail_code, {16, r.y + 14, r.w - 20, 28}, active ? t::text : t::muted);
        canvas.text(game.name, t::rail_name, {16, r.y + 48, r.w - 26, 28}, chosen ? t::cream : t::muted, Align::leading, true);
        const Rect cross{r.w - 32, r.y + 5, 26, 26};
        const bool hovered = app.over(r) && list.contains(app.mouse_x, app.mouse_y), removable = hovered || (chosen && !game.pid);
        if (removable) {
            const bool aimed = hovered && cross.contains(app.mouse_x, app.mouse_y);
            if (aimed) canvas.fill(cross, t::raised_hover, 4);
            const float cx = cross.x + 13, cy = cross.y + 13;
            for (const float side : {-1.F, 1.F}) canvas.line(cx - 4, cy - 4 * side, cx + 4, cy + 4 * side, aimed || chosen ? t::cream : t::muted, 1.6F);
        } else if (game.pid) canvas.circle(r.w - 17, r.y + 20, 4.5F, chosen ? t::text : t::live);
        Rect visible = r;
        visible.y = std::max(r.y, list.y);
        visible.h = std::min(r.bottom(), list.bottom()) - visible.y;
        app.add_hit({visible, "game-" + std::to_string(i), [name = game.executable] { if (app.picker.open) app.picker.cancel(app); if (app.uevr_setup || app.auto_setup) { app.uevr_setup.reset(); app.auto_setup.reset(); app.popup = {}; app.scroll = 0; app.redraw(); } select_game(name); }}, 0);
        if (removable && cross.y >= list.y && cross.bottom() <= list.bottom()) app.add_hit({cross, "", [name = game.executable] { ask_to_remove(name); }}, 0);
    }
    canvas.pop_clip();
    if (uevr) app.button("uevr", {6, layer.y - 56 - t::control_height, t::rail_width - 12, t::control_height + 4}, uevr_label(), false, [] { look_at_uevr(true); });
    app.button("add", {12, layer.y - 48, t::rail_width - 24, t::control_height + 4}, L"+  Add game", false, add_game);
    draw_layer_switch(layer, note);
    draw_rail_links({link_margin, links_y, donate_w, t::control_height},
        {link_margin + donate_w + link_gap, links_y, t::control_height, t::control_height});
}
// The game under the pointer, or the one the keyboard is on.
std::wstring listed_game(const Hit* hit) {
    if (!hit || !hit->id.starts_with("game-")) return {};
    const auto at = static_cast<std::size_t>(std::stoul(hit->id.substr(5)));
    return at < app.games.size() ? app.games[at].executable : std::wstring{};
}
void game_menu() {
    const Hit* under{};
    for (const auto& hit : app.hits) if (hit.id.starts_with("game-") && hit.area.contains(app.mouse_x, app.mouse_y)) under = &hit;
    const auto name = listed_game(under);
    if (name.empty()) return;
    const auto menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"Remove from the list...");
    POINT at{};
    GetCursorPos(&at);
    const bool chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, app.window, nullptr) == 1;
    DestroyMenu(menu);
    if (chosen) ask_to_remove(name);
}
void draw_topbar(float width) {
    auto& canvas = app.canvas;
    const Rect bar{t::rail_width, 0, width - t::rail_width, t::topbar_height};
    canvas.fill(bar, t::background);
    canvas.wear(bar, .09F, t::cream);
    canvas.fill({bar.x, bar.bottom() - 4, bar.w, 1}, {t::cream, .18F});
    canvas.fill({bar.x, bar.bottom() - 1, bar.w, 1}, {t::cream, .4F});
    const auto* game = current_game();
    if (!game || app.uevr_setup || app.auto_setup || app.picker.open) return;
    const bool working = auto_running(game->executable), busy = starting(game->executable) || working;
    const bool uevr = !game->uevr.empty();
    const float segment = uevr ? 30.F : 0.F; // Opens the Auto Inject menu.
    const std::wstring launch_label = game->pid ? L"" : busy ? L"Starting..." : L"Launch " + short_code(game->name);
    const bool pending = game->awaiting_openxr();
    const float x = app.draw_tabs(bar.x + 28,
        bar.w - 48 - (launch_label.empty() ? 0 : canvas.measure(launch_label, t::launch) + 72 + segment));
    float right = bar.right() - 20;
    if (!game->pid) {
        const auto& label = launch_label;
        const float w = canvas.measure(label, t::launch) + (busy ? 36.F : 58.F) + segment;
        const Rect r{right - w, 12, w, 42}, main{r.x, r.y, r.w - segment, r.h}, side{main.right(), r.y, segment, r.h};
        canvas.fill(r, busy ? t::raised : t::accent, t::radius);
        // Only the part under the pointer lights up.
        for (const auto& part : {main, side}) if (part.w > 0 && app.over(part)) {
            canvas.push_clip(part);
            canvas.fill(r, busy ? t::raised_hover : t::accent_hover, t::radius);
            canvas.pop_clip();
        }
        if (!busy) { canvas.wear(r, .2F, t::navy); canvas.stroke(r.inset(3, 3), {t::navy, .55F}, 1, t::radius - 2); }
        const auto ink = busy ? t::muted : t::on_accent;
        if (!busy) canvas.polygon({D2D1::Point2F(r.x + 19, r.y + 14.5F), D2D1::Point2F(r.x + 30, r.y + 21), D2D1::Point2F(r.x + 19, r.y + 27.5F)}, ink);
        canvas.text(label, t::launch, {r.x + (busy ? 18.F : 39.F), r.y, main.w, r.h}, ink);
        app.add_hit({main, "launch", [name = game->executable] {
            const auto* chosen = current_game();
            if (auto_running(name)) return;
            if (chosen && chosen->executable == name && not_ready(*chosen) && !starting(name)) { app.asking = name; app.focus.clear(); app.redraw(); return; }
            if (chosen && chosen->executable == name && !starting(name)) {
                const Game copy = *chosen; // The list can change while a dialog is open.
                if (start_auto_inject(copy)) return;
            }
            launch_game(name);
        }}, t::radius);
        if (uevr && working) { // Stops Auto Inject; the game stays.
            canvas.fill({side.x, r.y + 9, 1, r.h - 18}, {t::line, .55F});
            const float cx = side.x + side.w / 2 - 1, cy = r.y + r.h / 2;
            for (const float d : {-1.F, 1.F}) canvas.line(cx - 4, cy - 4 * d, cx + 4, cy + 4 * d, app.over(side) ? t::text : t::muted, 1.6F);
            app.add_hit({side, "launch-cancel", [] { if (app.auto_run) app.auto_run->cancel->store(true); app.redraw(); }}, t::radius);
        } else if (uevr) {
            canvas.fill({side.x, r.y + 9, 1, r.h - 18}, {busy ? t::line : t::navy, .55F});
            const float cx = side.x + side.w / 2 - 1, cy = r.y + r.h / 2;
            canvas.polygon({D2D1::Point2F(cx - 4.5F, cy - 2.5F), D2D1::Point2F(cx + 4.5F, cy - 2.5F), D2D1::Point2F(cx, cy + 2.5F)}, ink);
            app.add_hit({side, "launch-menu", [side, name = game->executable] {
                const auto* chosen = current_game();
                if (chosen && chosen->executable == name) auto_inject_menu(*chosen, side);
            }}, t::radius);
        }
        right = r.x - 14;
    }
    const bool live = app.status.reachable, silent = game->pid && app.loaded && !live && !app.status.detached;
    const bool steamvr = !live && not_ready(*game);
    // Auto Inject says how far it got, until Cheeky answers in the game.
    const auto* run = app.auto_run && app.auto_run->executable == game->executable && !live ? &*app.auto_run : nullptr;
    const auto stage = run ? run->progress.stage : cheeky::companion::auto_inject::Stage::done;
    const bool run_failed = run && (stage == cheeky::companion::auto_inject::Stage::failed || stage == cheeky::companion::auto_inject::Stage::gave_up);
    const std::wstring label = pending ? L"Setup pending" : run ? auto_word(*run) : live ? L"Live" : silent ? L"Not answering" : steamvr ? L"Not ready" : game->enabled && !app.status.detached && !held_off(*game) ? L"Ready" : L"Off";
    const auto color = pending || run_failed ? t::warning : run ? t::accent : live ? t::live : silent ? t::warning : game->enabled && !app.status.detached && !held_off(*game) ? t::accent : t::muted;
    const float w = canvas.measure(label, t::badge) + 16;
    if (right - w < x) return;
    if (steamvr && !run) {
        const Rect badge{right - w - 10, 20, w + 10, 26};
        canvas.fill(badge, t::alert_surface, 13);
        canvas.stroke(badge, t::alert, 1.5F, 13);
        canvas.text(label, t::badge, badge, t::text, Align::center);
        return;
    }
    canvas.circle(right - w + 4, t::topbar_height / 2, 4, color);
    canvas.text(label, t::badge, {right - w + 14, 20, w, 26}, color);
}
// Over everything else, and the only thing that can be clicked then.
void draw_question(float width, float height) {
    const auto* game = current_game();
    if (!game || game->executable != app.asking || !not_ready(*game)) { app.asking.clear(); return; }
    auto& canvas = app.canvas;
    app.hits.clear();
    canvas.fill({0, 0, width, height}, {0x000000, .6F});
    const auto text = steamvr_text(*game) + L"\n\nLaunch anyway to play without Cheeky.";
    auto actions = steamvr_choices(*game);
    actions.push_back({"ask-launch", L"Launch anyway", false, true, [name = game->executable] { app.asking.clear(); launch_game(name); }});
    actions.push_back({"ask-cancel", L"Cancel", false, true, [] { app.asking.clear(); app.redraw(); }});
    const float w = std::min(width - 40, 680.F), room = w - 56, title_h = canvas.measure_height(cannot_load, t::hero_small, room), text_h = canvas.measure_height(text, t::body, room);
    const float bx = (width - w) / 2, button_y = 52 + title_h + text_h;
    const auto places = place_buttons(actions, bx + 28, button_y, bx + w - 28);
    const float box_h = places.back().bottom() + 26;
    const Rect box{bx, (height - box_h) / 2, w, box_h};
    alert_panel(box);
    canvas.text(cannot_load, t::hero_small, {box.x + 28, box.y + 26, room, title_h + 4}, t::text, Align::leading, true);
    canvas.text(text, t::body, {box.x + 28, box.y + 36 + title_h, room, text_h + 4}, t::text, Align::leading, true);
    for (std::size_t i = 0; i < places.size(); ++i) {
        auto place = places[i]; place.y += box.y;
        app.button(actions[i].id, place, actions[i].label, actions[i].primary, actions[i].click, false, actions[i].enabled);
    }
}
void draw() {
    app.hits.clear();
    refresh_shown();
    app.tint = app.open_page == Page::overview ? t::accent : app.info(app.open_page).color;
    if (!app.window_canvas.begin()) return;
    const float width = app.canvas.width(), height = app.canvas.height();
    app.canvas.fill({0, 0, width, height}, t::background);
    app.canvas.wear({0, 0, width, height}, .09F, t::cream);
    const Rect view = app.viewport = {t::rail_width, t::topbar_height, width - t::rail_width, height - t::topbar_height};
    const float column = std::min(view.w - 56, 1240.F), x = view.x + 28, top = view.y + 24 - app.scroll;
    app.canvas.push_clip(view);
    float bottom = top;
    const auto* selected = current_game();
    if (app.picker.open) bottom = app.picker.draw_page(app, x, top, column, app.games, include_picker_games, browse_game);
    else if (app.uevr_setup) bottom = draw_uevr_setup(x, top, column);
    else if (app.auto_setup) bottom = draw_auto_setup(x, top, column);
    else if (!selected) bottom = draw_welcome(x, top, column);
    else if (app.open_page == Page::diagnostics && (app.loaded || selected->awaiting_openxr())) bottom = draw_diagnostics(*selected, x, top, column);
    else if (!app.loaded) {} // The first read takes a moment.
    else if (app.open_page == Page::overview) bottom = draw_overview(*selected, x, top, column);
    else bottom = app.draw_settings(x, top, column, app.open_page == Page::dlss5 || app.open_page == Page::frame_gen ? draw_file_card : nullptr);
    app.finish_page(bottom);
    if (app.auto_run && app.auto_run->finished && !app.auto_run->progress.reason.empty() && selected && selected->executable == app.auto_run->executable && !app.auto_setup && !app.uevr_setup) {
        // Why Auto Inject stopped, in the place of the usual failure line.
        auto message = narrow(app.auto_run->progress.reason);
        std::swap(message, app.message);
        const bool failed = std::exchange(app.failed, true);
        app.draw_failure(x, view.bottom() - 16, app.settings_width(column));
        app.message = std::move(message); app.failed = failed;
    } else if (!app.uevr_setup && !app.auto_setup) app.draw_failure(x, view.bottom() - 16, app.settings_width(column));
    app.draw_scrollbar();
    app.canvas.pop_clip();
    draw_topbar(width);
    draw_rail(height);
    app.draw_popup();
    if (!app.asking.empty() && !app.picker.open) draw_question(width, height);
    app.window_canvas.end();
}

void receive_update() {
    Update update;
    if (!app.worker->take(update)) return;
    app.games = std::move(update.games);
    app.vulkan_profile = update.vulkan_profile;
    read_layer(); // Other tools can change it too.
    for (const auto& game : app.games) if (game.pid) {
        if (game.executable == app.launching || (!game.store_target.empty() && store_selection(game.store_target) == app.launching)) app.launching.clear();
        if (!game.native_vr && game.uevr.empty() && app.details[game.executable].dlss.vr.original) note_openxr(game.path, game.pid);
    }
    app.redraw();
    inspect_games();
    if (!app.games.empty()) {
        const auto wanted = app.selected.empty() ? last_selected_game() : app.selected;
        for (const auto& [launcher, program] : update.replaced)
            if (wanted == launcher && std::ranges::find(app.games, program, &Game::executable) != app.games.end()) { select_game(program); return; }
        if (app.selected.empty() || (pending_selection(app.selected) && !current_game())) {
            select_game(initial_game_selection(app.games, wanted));
            return;
        }
    }
    if (update.executable != app.selected) return;
    app.files = std::move(update.files);
    app.status = std::move(update.status);
    // The game itself knows better than its files.
    if (auto& details = app.details[app.selected]; app.status.game_dlss == "active" && details.no_dlss()) {
        details.seen_running = true;
        set_dlss_flag(app.selected, L"SeenRunning", true);
    }
    const auto remember = [](Seen now, Seen& last, const wchar_t* name) {
        if (now == Seen::unknown || now == last) return;
        last = now;
        set_dlss_flag(app.selected, name, static_cast<DWORD>(now));
    };
    if (auto& details = app.details[app.selected]; app.status.reachable) {
        remember(app.status.ray_reconstruction, details.ray_reconstruction, L"RayReconstruction");
        remember(app.status.dx11, details.dx11, L"Dx11");
        remember(app.status.hdr, details.hdr, L"Hdr");
    }
    app.note_rates();
    // Values read before the latest edit, or under a moving slider, are old.
    if (update.edits < app.last_edit || !app.dragging.empty()) return;
    if (!update.values.empty()) { app.values = std::move(update.values); app.loaded = true; }
    app.failed = update.failed;
    app.message = std::move(update.message);
    check_setup();
}

LRESULT CALLBACK window_procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    const auto position = [&] { app.mouse_x = GET_X_LPARAM(lparam) / app.window_canvas.scale(); app.mouse_y = GET_Y_LPARAM(lparam) / app.window_canvas.scale(); };
    switch (message) {
    case WM_PAINT: { PAINTSTRUCT paint{}; BeginPaint(window, &paint); draw(); EndPaint(window, &paint); return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: app.popup = {}; app.window_canvas.resize(); app.redraw(); return 0;
    case WM_DPICHANGED: {
        const auto& r = *reinterpret_cast<const RECT*>(lparam);
        app.window_canvas.set_dpi(HIWORD(wparam));
        SetWindowPos(window, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        const int dpi = static_cast<int>(GetDpiForWindow(window));
        reinterpret_cast<MINMAXINFO*>(lparam)->ptMinTrackSize = {MulDiv(980, dpi, 96), MulDiv(600, dpi, 96)};
        return 0;
    }
    case WM_MOUSEMOVE: {
        position();
        if (!app.pointer_inside) { TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0}; TrackMouseEvent(&track); app.pointer_inside = true; }
        if (app.popup.row) app.popup.hover = app.popup_item(app.mouse_x, app.mouse_y);
        else if (!app.dragging.empty()) if (const auto* hit = app.focused_hit(); hit && hit->drag) { const auto drag = hit->drag; drag(app.mouse_x); }
        app.redraw();
        return 0;
    }
    case WM_MOUSELEAVE: app.pointer_inside = false; app.redraw(); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: position(); if (app.auto_setup) app.auto_setup->editing = -1; app.press(app.mouse_x, app.mouse_y); if (!app.dragging.empty()) SetCapture(window); return 0;
    case WM_LBUTTONUP: if (!app.dragging.empty()) ReleaseCapture(); return 0;
    case WM_CAPTURECHANGED: app.dragging.clear(); app.redraw(); return 0;
    case WM_MOUSEWHEEL: {
        if (!app.asking.empty()) return 0;
        app.popup = {};
        const float by = GET_WHEEL_DELTA_WPARAM(wparam) * .8F;
        if (app.mouse_x < t::rail_width) app.rail_scroll = std::clamp(app.rail_scroll - by, 0.F, app.rail_scroll_max);
        else app.scroll = std::clamp(app.scroll - by, 0.F, app.scroll_max);
        app.redraw();
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lparam) != HTCLIENT) break;
        SetCursor(LoadCursorW(nullptr, app.popup.row || app.hit_at(app.mouse_x, app.mouse_y) ? IDC_HAND : IDC_ARROW));
        return TRUE;
    case WM_RBUTTONUP: if (!app.asking.empty()) return 0; position(); app.popup = {}; game_menu(); app.redraw(); return 0;
    case WM_KEYDOWN:
        if (app.picker.open) {
            if (wparam == VK_ESCAPE) { app.picker.cancel(app); return 0; }
            if (app.focus == "picker-search") {
                if (wparam == 'V' && GetKeyState(VK_CONTROL) < 0) { app.picker.paste(app, window); return 0; }
                if (wparam == VK_SPACE) return 0;
            }
        }
        if (!app.asking.empty()) {
            if (wparam == VK_ESCAPE) { app.asking.clear(); app.redraw(); }
            else if (wparam == VK_TAB || wparam == VK_RETURN || wparam == VK_SPACE) app.key_down(wparam, GetKeyState(VK_SHIFT) < 0);
            return 0;
        }
        if (text_key(wparam)) return 0;
        if (wparam == VK_DELETE) if (const auto name = listed_game(app.focused_hit()); !name.empty()) { ask_to_remove(name); return 0; }
        if (app.key_down(wparam, GetKeyState(VK_SHIFT) < 0)) return 0; break;
    case WM_ACTIVATE: // Another tool may have changed the game's files meanwhile.
        if (LOWORD(wparam) != WA_INACTIVE && app.inspector) { search_dlss(false); look_at_uevr(false); }
        break;
    case WM_CHAR:
        if (app.picker.open) app.picker.type(app, static_cast<wchar_t>(wparam));
        else text_char(static_cast<wchar_t>(wparam));
        return 0;
    case WM_KILLFOCUS: app.popup = {}; app.redraw(); return 0;
    case worker_message: if (app.worker) receive_update(); return 0;
    case picker_message: receive_picker(std::unique_ptr<PickerResult>(reinterpret_cast<PickerResult*>(lparam))); return 0;
    case layer_message: layer_result(static_cast<DWORD>(wparam)); return 0;
    case download_message: downloaded(static_cast<NvidiaFileId>(wparam), std::unique_ptr<std::string>(reinterpret_cast<std::string*>(lparam))); return 0;
    case progress_message: app.redraw(); return 0;
    case license_message: app.download_errors[wparam] = wide(*std::unique_ptr<std::string>(reinterpret_cast<std::string*>(lparam))); app.redraw(); return 0;
    case look_message: receive_look(std::unique_ptr<Looked>(reinterpret_cast<Looked*>(lparam))); return 0;
    case update_message: receive_download(std::unique_ptr<Updated>(reinterpret_cast<Updated*>(lparam))); return 0;
    case opencomposite_message: composed(std::unique_ptr<std::string>(reinterpret_cast<std::string*>(lparam))); return 0;
    case native_vr_message: native_vr_changed(std::unique_ptr<NativeVrResult>(reinterpret_cast<NativeVrResult*>(lparam))); return 0;
    case uevr_message: receive_uevr(std::unique_ptr<UevrLook>(reinterpret_cast<UevrLook*>(lparam))); return 0;
    case auto_message: receive_auto(std::unique_ptr<AutoMessage>(reinterpret_cast<AutoMessage*>(lparam))); return 0;
    case launch_message: launch_result(std::unique_ptr<std::wstring>(reinterpret_cast<std::wstring*>(lparam))); return 0;
    case finding_message: receive_finding(std::unique_ptr<Finding>(reinterpret_cast<Finding*>(lparam))); return 0;
    case check_message: receive_check(std::unique_ptr<Checked>(reinterpret_cast<Checked*>(lparam))); return 0;
    case report_message: receive_report(std::unique_ptr<Report>(reinterpret_cast<Report*>(lparam))); return 0;
    case show_message: ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW); SetForegroundWindow(window); return 0;
    case WM_DESTROY: if (app.picker_scan) app.picker_scan->store(true); app.inspector.reset(); app.worker.reset(); PostQuitMessage(0); return 0; // Waits for the last edit to be saved.
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    int count{};
    auto** arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    const bool layer = arguments && count == 3 && !wcscmp(arguments[1], L"--layer"), layer_on = layer && !wcscmp(arguments[2], L"on");
    const bool openvr = arguments && (count == 4 || count == 5) && !wcscmp(arguments[1], L"--openvr");
    const bool store_openvr = arguments && count == 5 && !wcscmp(arguments[1], L"--openvr-store");
    const std::filesystem::path source = (openvr || store_openvr) && wcscmp(arguments[2], L"-") ? arguments[2] : L"", program = openvr ? arguments[3] : L"";
    const std::wstring target = store_openvr ? arguments[3] : L"";
    const bool switching = openvr && count == 5 && !wcscmp(arguments[4], L"switch");
    const auto store_action = store_openvr ? std::ranges::find(store_openvr_actions, std::wstring_view(arguments[4])) : store_openvr_actions.end();
    const bool native = arguments && count == 4 && !wcscmp(arguments[1], L"--native-vr");
    const bool remove = native && !wcscmp(arguments[2], L"remove");
    const bool install = native && !wcscmp(arguments[2], L"install");
    const bool refresh = native && !wcscmp(arguments[2], L"refresh");
    const bool native_batch = arguments && count == 3 && !wcscmp(arguments[1], L"--native-vr");
    const bool remove_all = native_batch && !wcscmp(arguments[2], L"remove-all");
    const bool refresh_all = native_batch && !wcscmp(arguments[2], L"refresh-all");
    const std::filesystem::path native_program = native ? arguments[3] : L"";
    if (arguments) LocalFree(arguments);
    if (remove_all) {
        try { return static_cast<int>(remove_all_native_vr()); } catch (...) { return ERROR_GEN_FAILURE; }
    }
    if (refresh_all) {
        try { return static_cast<int>(refresh_installed_native_vr(companion_directory())); } catch (...) { return ERROR_GEN_FAILURE; }
    }
    if (native) {
        if (!install && !remove && !refresh) return ERROR_INVALID_PARAMETER;
        const auto change = remove ? NativeVrChange::remove : refresh ? NativeVrChange::refresh : NativeVrChange::install;
        try { return static_cast<int>(change_native_vr(native_program, change)); } catch (...) { return ERROR_GEN_FAILURE; }
    }
    if (openvr || store_openvr) {
        try {
            if (!store_openvr) return static_cast<int>(change_openvr(program, source, switching));
            if (store_action == store_openvr_actions.end()) return ERROR_INVALID_PARAMETER;
            const auto change = static_cast<StoreOpenVrChange>(store_action - store_openvr_actions.begin());
            return static_cast<int>(change_openvr_store(target, source, change));
        } catch (...) { return ERROR_GEN_FAILURE; }
    }
    if (layer) { // The administrator's copy of this program changes only this.
        try { return static_cast<int>(set_windows_layer(layer_on)); } catch (...) { return ERROR_GEN_FAILURE; }
    }
    const Handle single(CreateMutexW(nullptr, TRUE, L"Local\\CheekyCompanion"));
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        AllowSetForegroundWindow(ASFW_ANY);
        if (const auto existing = FindWindowW(window_class, nullptr)) PostMessageW(existing, show_message, 0, 0);
        return 0;
    }
    const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSEXW type{sizeof(type)};
    type.style = CS_DBLCLKS; type.lpfnWndProc = window_procedure; type.hInstance = instance; type.lpszClassName = window_class;
    type.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_COMPANION));
    type.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_COMPANION), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    RegisterClassExW(&type);
    const int dpi = static_cast<int>(GetDpiForSystem());
    app.window = CreateWindowExW(0, window_class, L"Cheeky Companion", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
        MulDiv(1320, dpi, 96), MulDiv(860, dpi, 96), nullptr, nullptr, instance, nullptr);
    if (!app.window || !app.window_canvas.initialize(app.window)) {
        MessageBoxW(nullptr, L"Could not start Direct2D.", L"Cheeky Companion", MB_ICONERROR);
        return 1;
    }
    const BOOL dark = TRUE;
    const COLORREF caption = RGB(t::rail >> 16, (t::rail >> 8) & 255, t::rail & 255);
    DwmSetWindowAttribute(app.window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    DwmSetWindowAttribute(app.window, DWMWA_CAPTION_COLOR, &caption, sizeof(caption)); // Windows 11; ignored before.
    load_details();
    read_layer();
    app.inspector = std::make_unique<Inspector>(app.window, finding_message);
    app.worker = std::make_unique<Worker>(app.window, worker_message);
    ShowWindow(app.window, show);
    look_for_update();
    look_at_uevr(false);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return 0;
}
