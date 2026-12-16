// Cheeky Companion: turns Cheeky on for OpenXR games and changes its settings
// from the desktop, live while a game runs. The layout follows Sim-QVFR's
// launcher by Williem3; see THIRD-PARTY.txt.
#include "resources.h"
#include "ui/canvas.hpp"
#include "ui/view.hpp"
#include "inspect.hpp"
#include "worker.hpp"
#include "launch.hpp"
#include "support.hpp"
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

constexpr wchar_t window_class[] = L"CheekyCompanion";
constexpr UINT worker_message = WM_APP + 1, install_message = WM_APP + 2, show_message = WM_APP + 3, launch_message = WM_APP + 4,
    finding_message = WM_APP + 5, check_message = WM_APP + 6, report_message = WM_APP + 7;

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
struct Report { bool issue{}; SupportZip zip; std::string error; };

struct App : View {
    HWND window{};
    Canvas window_canvas;
    std::unique_ptr<Worker> worker;
    std::unique_ptr<Inspector> inspector;
    std::map<std::wstring, Details> details; // By executable name.
    std::vector<Game> games;
    std::wstring selected;
    bool loaded{}, installing{};
    std::filesystem::path nr_path; // The DLSS 5 file the selected game loads; empty: none.
    std::uint64_t last_edit{};
    std::uint64_t launched{}; // Tick count.
    std::wstring launching;   // A game being started.
    std::unique_ptr<Checked> checked; // Null: not known yet.
    std::uint64_t checked_at{};
    bool checking{}, reporting{};
    std::wstring report_error;
    float rail_scroll{}, rail_scroll_max{};

    App() : View(window_canvas) {}
    void redraw() override { InvalidateRect(window, nullptr, FALSE); }
    void set_value(const char* key, double value) override;
    void send(const std::string& command, const std::string& payload = {}) override;
    void go(Page, const wchar_t* heading = L"") override;
    bool nr_found() const override { return !nr_path.empty(); }
    void locate_nr() override;
} app;

// ---- Actions ----
const Game* current_game() {
    for (const auto& game : app.games) if (game.executable == app.selected) return &game;
    return nullptr;
}
void fail(const char* message) { app.message = message; app.failed = true; app.redraw(); }
void check_setup();
void App::go(Page page, const wchar_t* heading) {
    app.open_page = page; app.scroll = 0; app.popup = {}; app.jump = heading;
    app.worker->watch(page == Page::diagnostics); // The numbers cost the game a little, so only while they show.
    check_setup();
    app.redraw();
}
void refresh_shown() {
    const auto found = app.details.find(app.selected);
    if (found == app.details.end()) { app.update_shown({}); return; }
    const auto& details = found->second;
    app.update_shown({details.ray_reconstruction, details.dx11, details.hdr, (details.dlss.parts & dlss_ray_reconstruction) != 0, details.no_dlss(), details.show_all});
}
void search_dlss(bool again) {
    const auto* game = current_game();
    if (!game || game->path.empty()) return;
    auto& details = app.details[game->executable];
    if (details.searching) return;
    details.dlss_path = game->path;
    details.searching = true;
    details.show_all = dlss_flag(game->executable, L"ShowAll");
    if (again) set_dlss_flag(game->executable, L"SeenRunning", false);
    details.seen_running = dlss_flag(game->executable, L"SeenRunning");
    const auto seen = [&](const wchar_t* name) { return static_cast<Seen>(std::min<DWORD>(dlss_number(game->executable, name), static_cast<DWORD>(Seen::yes))); };
    details.ray_reconstruction = seen(L"RayReconstruction");
    details.dx11 = seen(L"Dx11");
    details.hdr = seen(L"Hdr");
    app.inspector->dlss(game->path, again);
    app.redraw();
}
void inspect_games() {
    for (const auto& game : app.games) {
        if (game.path.empty()) continue;
        auto& details = app.details[game.executable];
        if (details.icon_path != game.path) { details.icon_path = game.path; app.inspector->icon(game.path); }
        if (game.executable == app.selected && details.dlss_path != game.path) search_dlss(false);
    }
}
void receive_finding(std::unique_ptr<Finding> finding) {
    auto& details = app.details[finding->executable];
    if (finding->dlss) { details.dlss = *finding->dlss; details.searching = false; }
    else details.icon = std::move(finding->icon);
    app.popup = {}; // Its choices may have changed.
    app.redraw();
}
void set_show_all(const std::wstring& executable, bool on) {
    set_dlss_flag(executable, L"ShowAll", on);
    app.details[executable].show_all = on;
    app.redraw();
}
void select_game(const std::wstring& executable) {
    if (app.selected == executable) return;
    app.selected = executable;
    app.loaded = app.failed = false;
    app.values.clear(); app.rates.clear(); app.status = {}; app.popup = {}; app.scroll = 0;
    app.checked.reset(); app.report_error.clear();
    app.worker->select(executable);
    search_dlss(false); // Quick unless the game's files changed since the last time.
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
    if (!set_opted_in(game.executable, !game.enabled)) { fail("Could not change this game"); return; }
    for (auto& entry : app.games) if (entry.executable == game.executable) entry.enabled = !game.enabled;
    app.worker->refresh();
    app.redraw();
}
std::filesystem::path choose_file(const wchar_t* title, const wchar_t* filter, const std::wstring& name = {}) {
    std::vector<wchar_t> path(32768);
    std::copy(name.begin(), name.end(), path.begin());
    OPENFILENAMEW dialog{sizeof(dialog)};
    dialog.hwndOwner = app.window; dialog.lpstrFilter = filter; dialog.lpstrFile = path.data(); dialog.nMaxFile = static_cast<DWORD>(path.size());
    dialog.lpstrTitle = title; dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY | OFN_EXPLORER;
    return GetOpenFileNameW(&dialog) ? std::filesystem::path(path.data()) : std::filesystem::path{};
}
// Adds a program to the list, or finds it there, and turns it on.
void include_game(const std::filesystem::path& path) {
    const auto name = lower(path.filename().wstring());
    if (!set_opted_in(name, true)) { fail("Could not add this program"); return; }
    remember_path(path);
    const auto listed = std::find_if(app.games.begin(), app.games.end(), [&](const Game& game) { return game.executable == name; });
    if (listed == app.games.end()) app.games.push_back({name, display_name(name), true, 0, path});
    else { listed->enabled = true; listed->path = path; }
    select_game(name);
    inspect_games();
    app.worker->refresh();
}
void add_game() {
    const auto path = choose_file(L"Choose the game's program", L"Programs (*.exe)\0*.exe\0");
    if (path.empty()) return;
    include_game(path);
    if (!other_cheeky(path).empty()) app.go(Page::diagnostics); // It offers to move that installation away.
}
// Windows or Steam can take a moment to answer, so this never waits for them.
bool starting(const std::wstring& executable) { return app.launching == executable && GetTickCount64() - app.launched < 45000; }
void launch_game(const std::wstring& executable) {
    if (starting(executable)) return;
    std::error_code error;
    if (const auto known = known_path(executable); known.empty() || !std::filesystem::exists(known, error)) {
        const auto path = choose_file((L"Where is " + executable + L"?").c_str(), L"Programs (*.exe)\0*.exe\0", executable);
        if (path.empty()) return;
        if (lower(path.filename().wstring()) != executable) { fail("That is a different program. Use Add game for it."); return; }
        remember_path(path);
    }
    app.launching = executable; app.launched = GetTickCount64();
    app.redraw();
    std::thread([executable, window = app.window] {
        const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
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
// Such a copy works, but only in this game.
bool nr_beside_game() {
    const auto* game = current_game();
    return game && !app.nr_path.empty() && app.nr_path.parent_path() == game->path.parent_path();
}
// Copying into Program Files needs an administrator, so a second copy of this
// program does only that (see wWinMain).
void App::locate_nr() {
    if (app.installing) return;
    const auto directory = layer_directory();
    if (directory.empty()) {
        MessageBoxW(app.window, L"Install Cheeky OpenXR Support first. The file goes into its folder.", L"Cheeky Companion", MB_ICONINFORMATION);
        return;
    }
    const auto source = choose_file(L"Locate nvngx_dlssnr.dll", L"DLSS 5 runtime (nvngx_dlssnr.dll)\0nvngx_dlssnr.dll\0DLL files (*.dll)\0*.dll\0", nr_beside_game() ? app.nr_path.wstring() : nr_file);
    if (source.empty()) return;
    if (!is_64_bit_dll(source)) { MessageBoxW(app.window, L"This is not a 64-bit DLL.", L"Cheeky Companion", MB_ICONWARNING); return; }
    if (!signed_by_nvidia(source) && MessageBoxW(app.window,
            L"This file has no valid NVIDIA signature. Every game you enable could load it.\n\nInstall it only if you know where it came from. Install it anyway?",
            L"Cheeky Companion", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
    app.installing = true;
    app.redraw();
    std::thread([source, directory, window = app.window] {
        DWORD result = ERROR_GEN_FAILURE;
        try {
            result = install_nr(source, directory);
            if (result == ERROR_ACCESS_DENIED) {
                const auto program = module_file();
                const auto arguments = L"--install-nr \"" + source.wstring() + L"\"";
                SHELLEXECUTEINFOW run{sizeof(run)};
                run.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC; run.hwnd = window; run.lpVerb = L"runas";
                run.lpFile = program.c_str(); run.lpParameters = arguments.c_str(); run.nShow = SW_HIDE;
                if (!ShellExecuteExW(&run)) result = GetLastError();
                else if (const Handle process(run.hProcess); process) {
                    WaitForSingleObject(process.value, INFINITE);
                    GetExitCodeProcess(process.value, &result);
                }
            }
        } catch (...) {}
        PostMessageW(window, install_message, result, 0);
    }).detach();
}
void installed_nr_result(DWORD result) {
    app.installing = false;
    // A game that looked for the file earlier looks again.
    if (result == ERROR_SUCCESS) for (const auto& game : app.games) if (game.pid) app.worker->command(game.executable, "retry_nr");
    app.worker->refresh();
    app.redraw();
    if (result == ERROR_SUCCESS || result == ERROR_CANCELLED) return;
    const bool in_use = result == ERROR_SHARING_VIOLATION || result == ERROR_ACCESS_DENIED || result == ERROR_USER_MAPPED_FILE ||
        result == ERROR_UNABLE_TO_REMOVE_REPLACED;
    const auto text = in_use ? std::wstring(L"The file is in use. Close your VR games and try again.")
        : L"Could not copy the file (error " + std::to_wstring(result) + L").";
    MessageBoxW(app.window, text.c_str(), L"Cheeky Companion", MB_ICONWARNING);
}



// ---- Pages ----
float draw_nr_card(float x, float y, float width) {
    const bool found = !app.nr_path.empty(), beside_game = nr_beside_game();
    const std::wstring label = app.installing ? L"Installing..." : beside_game ? L"Use in all games..." : found ? L"Replace..." : L"Locate nvngx_dlssnr.dll...";
    const float button_w = app.button_width(label), room = width - button_w - 60;
    const std::wstring help = beside_game ? L"Next to this game's program, so only this game uses it." : found ? L"In Cheeky's folder, so every OpenXR game you turn on can use it."
        : L"Choose your copy of NVIDIA's file. Cheeky copies it to its own folder for every OpenXR game.";
    const float help_h = app.canvas.measure_height(help, t::detail, room);
    const float height = std::max(76.F, help_h + (found ? app.canvas.measure_height(app.nr_path.wstring(), t::detail, room) + 4 : 0) + 54);
    app.panel({x, y, width, height}, found ? t::live_surface : t::warning_surface);
    app.canvas.text(found ? L"DLSS 5 file found" : L"DLSS 5 file not found", t::strong, {x + 20, y + 14, room, 22}, found ? t::live : t::warning);
    if (found) app.canvas.text(app.nr_path.wstring(), t::detail, {x + 20, y + 42 + help_h, room, height}, t::muted, Align::leading, true);
    app.canvas.text(help, t::detail, {x + 20, y + 38, room, height}, t::text, Align::leading, true);
    app.button("nr-locate", {x + width - button_w - 20, y + (height - t::control_height) / 2, button_w, t::control_height}, label, !found, [] { app.locate_nr(); }, true);
    return y + height + 14;
}

// What to do next, or what is going on.
float draw_hint(const Game& game, float x, float y, float width) {
    const bool live = app.status.reachable;
    const std::wstring text = live ? L"Live. Changes reach the game as you make them."
        : game.pid ? L"The game is running, but Cheeky in it is not answering yet."
        : starting(game.executable) ? L"Starting the game. This can take a minute."
        : game.enabled ? L"You're set. Press Launch, or start the game as usual. Changes save as you make them."
        : L"Cheeky is off for this game. Turn it on at the left, then press Launch.";
    const auto color = live ? t::live : game.pid ? t::warning : game.enabled ? t::accent : t::disabled;
    const float height = app.canvas.measure_height(text, t::body, width - 40) + 24;
    app.panel({x, y, width, height});
    app.canvas.fill({x, y, 5, height}, color, 2);
    app.canvas.text(text, t::body, {x + 22, y + 12, width - 40, height}, t::text, Align::leading, true);
    return y + height + 18;
}
std::wstring dlss_summary(const Game& game, const Details& details) {
    if (game.path.empty()) return L"Start the game once so Cheeky knows its folder.";
    if (details.searching && details.dlss.state == GameDlss::unknown) return L"Looking in the game's folder...";
    if (details.dlss.state == GameDlss::unknown) return L"Could not search the game's folder.";
    if (details.dlss.state == GameDlss::none) return details.seen_running ? L"In use when the game last ran." : L"No DLSS files in the game's folder.";
    std::wstring parts;
    for (const auto& [part, name] : {std::pair{dlss_upscaling, L"upscaling"}, {dlss_frame_generation, L"frame generation"}, {dlss_ray_reconstruction, L"ray reconstruction"}})
        if (details.dlss.parts & part) parts += (parts.empty() ? L"" : L", ") + std::wstring(name);
    return L"Found: " + (parts.empty() ? std::wstring(L"Streamline") : parts) + L".";
}
// Says what is left out in a game without DLSS, and brings it back on request.
float draw_dlss_note(const Game& game, float x, float y, float width) {
    const auto& details = app.details[game.executable];
    if (!details.no_dlss()) return y;
    const std::wstring text = details.show_all ? L"Options that need the game's own DLSS are shown anyway. They do nothing unless the game runs DLSS."
        : L"Showing Universal DLSS 5 and optical-flow Frame Gen, which work without it.";
    const float text_h = app.canvas.measure_height(text, t::detail, width - 40), at = y + 52 + text_h;
    app.panel({x, y, width, 100 + text_h}, t::warning_surface);
    app.canvas.text(L"No DLSS found in this game", t::strong, {x + 20, y + 12, width - 40, 22}, t::warning);
    app.canvas.text(text, t::detail, {x + 20, y + 36, width - 40, text_h + 4}, t::text, Align::leading, true);
    app.canvas.line(x + 20, at, x + width - 20, at, t::line, 1);
    app.canvas.text(L"Show game-DLSS options anyway", t::strong, {x + 20, at + 12, width - 100, 24}, t::text);
    app.tint = t::accent;
    app.switch_control("show-all", x + width - 20, at + 24, details.show_all, {x, at, width, 48},
        [name = game.executable, on = !details.show_all] { set_show_all(name, on); });
    return y + 118 + text_h;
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
    const std::wstring help = game.pid ? (game.enabled ? L"Running now with Cheeky." : L"Running now. Cheeky stays off from the next start.")
        : game.enabled ? L"Cheeky starts with this game." : L"Turn on to use Cheeky in this game.";
    const std::wstring dlss = dlss_summary(game, details), rescan = L"Rescan";
    const float rescan_w = game.path.empty() ? 0 : app.button_width(rescan), dlss_room = room - (rescan_w > 0 ? rescan_w + 12 : 0);
    const float help_h = canvas.measure_height(help, t::detail, room - 60), switch_h = 52 + help_h, chart_h = 84,
        dlss_h = 52 + std::max(17.F, canvas.measure_height(dlss, t::detail, dlss_room));
    const bool measured = !app.rates.empty();
    const std::wstring empty = L"Play with Cheeky on and the frame rate shows up here.";
    const float rates_h = measured ? 104 + chart_h : 62 + canvas.measure_height(empty, t::detail, room);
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
    canvas.text(game.executable, t::detail, {x + pad, y + 83 + name_h, room, 18}, t::cream);
    app.badge_finish(all);
    app.draw_icon(details.icon, icon, 1); // Over the wear, so it stays clean.
    float at = y + hero;
    canvas.text(L"Cheeky in this game", t::strong, {x + pad, at + 15, room - 60, 22}, t::text);
    canvas.text(help, t::detail, {x + pad, at + 38, room - 60, help_h + 2}, t::muted, Align::leading, true);
    app.switch_control("enable", x + width - pad, at + 8 + switch_h / 2, game.enabled, {x, at, width, switch_h}, [game] { toggle_game(game); });
    at += switch_h;
    canvas.line(x + pad, at, x + width - pad, at, t::line, 1);
    canvas.text(L"Game's DLSS", t::strong, {x + pad, at + 10, dlss_room, 22}, t::text);
    canvas.text(dlss, t::detail, {x + pad, at + 33, dlss_room, dlss_h}, t::muted, Align::leading, true);
    if (rescan_w > 0) app.button("rescan", {x + width - pad - rescan_w, at + 12, rescan_w, t::control_height}, rescan, false, [] { search_dlss(true); }, true);
    at += dlss_h + 8;
    app.rule(x + pad, at, room, t::cream);
    canvas.text(L"Frame rate", t::section, {x + pad, at + 16, room, 18}, t::text);
    if (measured) {
        const auto stat = [&](float sx, const wchar_t* label, double fps, std::uint32_t color) {
            const float w = canvas.text(format(L"%.0f", fps), t::number, {sx, at + 38, room / 2, 36}, color);
            canvas.text(label, t::detail, {sx + w + 8, at + 46, room / 2 - w, 24}, t::muted);
        };
        stat(x + pad, L"game", app.rates.back().first, t::accent);
        if (app.rates.back().second > 0) stat(x + pad + room / 2, L"headset", app.rates.back().second, t::frame_gen);
        app.draw_rates({x + pad, at + 84, room, chart_h - 8});
    } else canvas.text(empty, t::detail, {x + pad, at + 40, room, 60}, t::muted, Align::leading, true);
    return card.bottom();
}

float draw_focus_card(float x, float y, float width) {
    const auto f = app.focus_area(Page::upscaling);
    const Rect card{x, y, width, 166};
    const bool hot = app.over(card);
    app.panel(card, hot ? t::raised : t::surface);
    app.draw_eye({x + 18, y + 18, 136, 130}, f, !app.game_dlss || is_on(app.shown, "Enabled") ? t::upscaling : t::muted);
    const float at = x + 172, room = width - 190;
    const auto* title = app.canvas.measure(L"Focus area", t::section) <= room ? L"Focus area" : L"Focus";
    app.canvas.text(title, t::section, {at, y + 20, room, 18}, t::text);
    app.canvas.text(percent(f.w * f.h), t::number, {at, y + 46, room, 36}, t::accent);
    app.canvas.text(f.follows ? L"of the image, following your eyes" : L"of the image, in a fixed place", t::detail, {at, y + 86, room, 52}, t::muted, Align::leading, true);
    app.add_hit({card, "focus-card", [] { app.go(Page::upscaling, L"Focus area"); }, {}, {}, true}, t::radius);
    return card.bottom();
}

// ---- Diagnostics ----
SetupCheck setup_of(const Game& game) { return {game.executable, game.path, app.nr_path, game.enabled, game.pid != 0, is_on(app.values, "NrEnabled")}; }
// Looks again when something about the game changes, and every few seconds while the page is open.
void check_setup() {
    const auto* game = current_game();
    if (app.open_page != Page::diagnostics || !game || !app.loaded || app.checking) return;
    auto wanted = setup_of(*game);
    if (app.checked && app.checked->setup == wanted && GetTickCount64() - app.checked_at < 5000) return;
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
    if (report->issue) ShellExecuteW(app.window, L"open", cheeky::foveated_dlss::support_issue_url(report->zip.file, report->zip.summary, CheekyRuntimeHost::openxr_layer).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}
void repair(const Problem& problem) {
    const auto* game = current_game();
    if (!game) return;
    switch (problem.fix) {
    case Fix::turn_on: if (!game->enabled) toggle_game(*game); break;
    case Fix::locate_nr: app.locate_nr(); break;
    case Fix::use_program: include_game(problem.files.front()); return;
    case Fix::move_files: {
        if (game->pid) { MessageBoxW(app.window, L"Close the game first.", L"Cheeky Companion", MB_ICONINFORMATION); return; }
        std::wstring list;
        for (const auto& file : problem.files) list += L"\n" + file.wstring();
        if (MessageBoxW(app.window, (L"Move these to a backup folder beside the game?\n" + list +
                L"\n\nNothing is deleted. To undo it, move them back from the folder \"Cheeky backup\".").c_str(), L"Cheeky Companion", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
        std::filesystem::path backup;
        if (const auto failed = move_to_backup(problem.files, backup); !failed.empty()) MessageBoxW(app.window, failed.c_str(), L"Cheeky Companion", MB_ICONWARNING);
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
    if (std::none_of(all.begin(), all.end(), [](const Problem& problem) { return !problem.harmless; })) {
        app.panel({x, y, width, 48}, t::live_surface);
        canvas.text(L"No problems found", t::strong, {x + 20, y, room, 48}, t::live);
        y += 58;
    }
    for (std::size_t i = 0; i < all.size(); ++i) {
        const auto& problem = all[i];
        const wchar_t* label = problem.fix == Fix::turn_on ? L"Turn on" : problem.fix == Fix::use_program ? L"Use that program" : problem.fix == Fix::move_files ? L"Move to backup..."
            : problem.fix == Fix::locate_nr ? L"Locate nvngx_dlssnr.dll..." : nullptr;
        const float title_h = canvas.measure_height(problem.title, t::strong, room), text_h = canvas.measure_height(problem.text, t::detail, room),
            height = 12 + title_h + 4 + text_h + (label ? t::control_height + 12 : 0) + 16;
        app.panel({x, y, width, height}, problem.harmless ? t::surface : t::warning_surface);
        canvas.text(problem.title, t::strong, {x + 20, y + 12, room, title_h + 2}, problem.harmless ? t::text : t::warning, Align::leading, true);
        canvas.text(problem.text, t::detail, {x + 20, y + 16 + title_h, room, text_h + 4}, problem.harmless ? t::muted : t::text, Align::leading, true);
        if (label) app.button("repair-" + std::to_string(i), {x + 20, y + height - 14 - t::control_height, app.button_width(label), t::control_height}, label, !problem.harmless,
            [problem] { repair(problem); }, true);
        y += height + 10;
    }
    return y + 8;
}
struct Entry { const char* id; std::wstring label; bool primary, enabled; std::function<void()> click; };
float draw_help(const Game& game, float x, float y, float width) {
    auto& canvas = app.canvas;
    y = app.draw_title(L"Get help", x, y, width);
    const bool failed = !app.report_error.empty();
    const std::wstring text = app.reporting ? (app.status.reachable ? L"Collecting logs, settings and pictures of both eyes. This takes a few seconds." : L"Collecting logs, settings and crash reports...")
        : failed ? L"Could not create the ZIP: " + app.report_error
        : L"The ZIP holds Cheeky's logs, this game's settings and recent crashes" + std::wstring(app.status.reachable ? L", and pictures of both eyes" : L"") + L". Look through it before you share it.";
    const float room = width - 40, text_h = canvas.measure_height(text, t::detail, room);
    const Entry entries[]{{"report", app.reporting ? L"Creating..." : L"Create support ZIP", true, !app.reporting, [] { create_report(false); }},
        {"report-issue", L"Report an issue...", false, !app.reporting, [] { create_report(true); }},
        {"folder", L"Open settings folder", false, true, [file = settings_file(game.executable)] { show_in_folder(file); }},
        {"logs", L"Open logs folder", false, true, [file = config_directory(game.executable) / L"CheekyFoveatedDLSS-OpenXR.log"] { show_in_folder(file); }}};
    std::vector<Rect> places;
    float bx = x + 20, by = y + 28 + text_h;
    for (const auto& entry : entries) {
        const float w = app.button_width(entry.label);
        if (bx > x + 20 && bx + w > x + width - 20) { bx = x + 20; by += t::control_height + 10; }
        places.push_back({bx, by, w, t::control_height});
        bx += w + 10;
    }
    app.panel({x, y, width, by + t::control_height + 18 - y});
    canvas.text(text, t::detail, {x + 20, y + 14, room, text_h + 4}, failed ? t::danger : t::muted, Align::leading, true);
    for (std::size_t i = 0; i < places.size(); ++i) app.button(entries[i].id, places[i], entries[i].label, entries[i].primary, entries[i].click, true, entries[i].enabled);
    return by + t::control_height + 36;
}

float draw_diagnostics(const Game& game, float x, float y, float width) {
    const auto& page = app.info(Page::diagnostics);
    y = app.draw_header(page, x, y, width) + 4;
    const bool side_by_side = width >= 960;
    const float right_w = side_by_side ? 372.F : width, left_w = side_by_side ? width - right_w - 24 : width;
    float left = app.draw_dashboard(game.pid != 0, x, y, left_w);
    app.tint = page.color;
    left = app.draw_rows(page.rows(), nullptr, page.color, x, left, left_w);
    app.jump.clear();
    const float right_x = side_by_side ? x + left_w + 24 : x;
    float right = draw_problems(right_x, side_by_side ? y : left + 8, right_w);
    right = draw_help(game, right_x, right, right_w);
    right = app.draw_restore(right_x, right, right_w);
    return std::max(left, right) - 18;
}
float draw_overview(const Game& game, float x, float y, float width) {
    const bool side_by_side = width >= 720;
    const float left = side_by_side ? std::min(330.F, width * .36F) : width;
    float bottom = draw_game(game, x, y, left);
    if (side_by_side) bottom = draw_focus_card(x, bottom + 16, left);
    const float right_x = side_by_side ? x + left + 24 : x, right_w = side_by_side ? width - left - 24 : width;
    float at = draw_hint(game, right_x, side_by_side ? y : bottom + 20, right_w);
    at = draw_dlss_note(game, right_x, at, right_w);
    for (const auto page : {Page::upscaling, Page::frame_gen, Page::dlss5, Page::headset})
        if (page != Page::upscaling || app.game_dlss) at = app.draw_section(page, right_x, at, right_w);
    return std::max(bottom, at - 10);
}
float draw_welcome(float x, float y, float width) {
    const Rect card{x, y, std::min(width, 720.F), 250};
    app.badge(card, t::maroon);
    if (card.w >= 660) app.canvas.logo({card.right() - 226, y + 25, 200, 200});
    app.canvas.text(L"Add your first game", t::hero, {x + 30, y + 30, card.w - 60, 40}, t::text);
    app.canvas.text(L"Choose an OpenXR game's program file. Cheeky then starts with that game, with no files in its folder. "
        L"Do not add a game that already uses Cheeky's dxgi.dll, the ReShade add-on or the UEVR plugin.",
        t::body, {x + 30, y + 80, std::min(card.w - 60, 400.F), 100}, t::text, Align::leading, true);
    app.badge_finish(card);
    app.button("first", {x + 30, y + 190, 150, t::control_height + 4}, L"Add a game...", true, add_game, true);
    return card.bottom();
}

// ---- Window ----
void draw_rail(float height) {
    auto& canvas = app.canvas;
    canvas.fill({0, 0, t::rail_width, height}, t::rail);
    canvas.wear({0, 0, t::rail_width, height}, .16F, t::cream);
    canvas.fill({t::rail_width - 1, 0, 1, height}, {t::cream, .35F});
    constexpr float logo = 92;
    canvas.logo({(t::rail_width - 1 - logo) / 2, 12, logo, logo});
    canvas.text(L"Cheeky", t::brand, {0, 106, t::rail_width - 1, 28}, t::cream, Align::center);
    canvas.text(L"Companion " + wide(CHEEKY_VERSION), t::rail_name, {0, 134, t::rail_width - 1, 14}, t::muted, Align::center);
    const Rect list{0, t::rail_head, t::rail_width, height - t::rail_head - 62};
    constexpr float row = 84;
    app.rail_scroll_max = std::max(0.F, row * app.games.size() - list.h);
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
        if (game.pid) canvas.circle(r.w - 17, r.y + 20, 4.5F, chosen ? t::text : t::live);
        Rect visible = r;
        visible.y = std::max(r.y, list.y);
        visible.h = std::min(r.bottom(), list.bottom()) - visible.y;
        app.add_hit({visible, "game-" + std::to_string(i), [name = game.executable] { select_game(name); }}, 0);
    }
    canvas.pop_clip();
    app.button("add", {12, height - 50, t::rail_width - 24, t::control_height + 4}, L"+  Add game", false, add_game);
}
void draw_topbar(float width) {
    auto& canvas = app.canvas;
    const Rect bar{t::rail_width, 0, width - t::rail_width, t::topbar_height};
    canvas.fill(bar, t::background);
    canvas.wear(bar, .09F, t::cream);
    canvas.fill({bar.x, bar.bottom() - 4, bar.w, 1}, {t::cream, .18F});
    canvas.fill({bar.x, bar.bottom() - 1, bar.w, 1}, {t::cream, .4F});
    const auto* game = current_game();
    if (!game) return;
    const bool busy = starting(game->executable);
    const std::wstring launch_label = game->pid ? L"" : busy ? L"Starting..." : L"Launch " + short_code(game->name);
    // In a narrow window the tabs move together, then lose their marks.
    float names{};
    for (const auto& listed : pages) names += canvas.measure(app.info(listed.page).name, t::tab);
    const float tabs_room = bar.w - 48 - (launch_label.empty() ? 0 : canvas.measure(launch_label, t::launch) + 72), count = static_cast<float>(std::size(pages));
    const bool marks = names + count * (19 + 14) <= tabs_room;
    const float before = marks ? 19.F : 0.F, between = std::clamp((tabs_room - names) / count - before, 10.F, 24.F);
    float x = bar.x + 28;
    for (const auto& listed : pages) {
        const auto& page = app.info(listed.page);
        const float w = canvas.measure(page.name, t::tab) + before;
        const Rect r{x - between / 3, 14, w + between * 2 / 3, 38};
        const bool chosen = app.open_page == page.page;
        if (marks) app.mark(page.page, x + 6, r.y + r.h / 2, 11, page.color, t::background);
        canvas.text(page.name, t::tab, {x + before, r.y, w, r.h}, chosen || app.over(r) ? t::text : t::muted);
        if (chosen) canvas.fill({x, t::topbar_height - 4, w, 4}, page.color);
        app.add_hit({r, "tab-" + std::to_string(static_cast<int>(page.page)), [to = page.page] { app.go(to); }});
        x += w + between;
    }
    float right = bar.right() - 20;
    if (!game->pid) {
        const auto& label = launch_label;
        const float w = canvas.measure(label, t::launch) + (busy ? 36.F : 58.F);
        const Rect r{right - w, 12, w, 42};
        canvas.fill(r, busy ? t::raised : app.over(r) ? t::accent_hover : t::accent, t::radius);
        if (!busy) { canvas.wear(r, .2F, t::navy); canvas.stroke(r.inset(3, 3), {t::navy, .55F}, 1, t::radius - 2); }
        const auto ink = busy ? t::muted : t::on_accent;
        if (!busy) canvas.polygon({D2D1::Point2F(r.x + 19, r.y + 14.5F), D2D1::Point2F(r.x + 30, r.y + 21), D2D1::Point2F(r.x + 19, r.y + 27.5F)}, ink);
        canvas.text(label, t::launch, {r.x + (busy ? 18.F : 39.F), r.y, w, r.h}, ink);
        app.add_hit({r, "launch", [name = game->executable] { launch_game(name); }}, t::radius);
        right = r.x - 14;
    }
    const bool live = app.status.reachable, silent = game->pid && app.loaded && !live;
    const std::wstring label = live ? L"Live" : silent ? L"Not answering" : game->enabled ? L"Ready" : L"Off";
    const auto color = live ? t::live : silent ? t::warning : game->enabled ? t::accent : t::muted;
    const float w = canvas.measure(label, t::badge) + 16;
    if (right - w < x) return;
    canvas.circle(right - w + 4, t::topbar_height / 2, 4, color);
    canvas.text(label, t::badge, {right - w + 14, 20, w, 26}, color);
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
    const float column = std::min(view.w - 56, 1240.F), preview_w = column >= 860 && app.loaded && app.open_page != Page::overview && app.open_page != Page::diagnostics ? 300.F : 0.F,
        page_width = preview_w > 0 ? column - preview_w - 24 : std::min(column, 820.F), x = view.x + 28, top = view.y + 24 - app.scroll;
    app.canvas.push_clip(view);
    float bottom = top;
    const auto* selected = current_game();
    if (!selected) bottom = draw_welcome(x, top, column);
    else if (!app.loaded) {} // The first read takes a moment; a failure is shown below.
    else if (app.open_page == Page::overview) bottom = draw_overview(*selected, x, top, column);
    else if (app.open_page == Page::diagnostics) bottom = draw_diagnostics(*selected, x, top, column);
    else {
        const auto& page = app.info(app.open_page);
        bottom = app.draw_header(page, x, top, page_width);
        if (app.open_page == Page::dlss5) bottom = draw_nr_card(x, bottom, page_width);
        const auto* beside = app.view_toggle(page);
        // Stays while the rows scroll.
        if (preview_w <= 0 || !app.draw_preview(app.open_page, x + page_width + 24, view.y + 24, preview_w, view.h - 40, beside)) beside = nullptr;
        bottom = app.draw_rows(page.rows(), beside, page.color, x, bottom, page_width);
        bottom = app.draw_reset(page, x, bottom, page_width);
        app.jump.clear();
    }
    app.scroll_max = std::max(0.F, bottom + app.scroll + 24 - view.bottom());
    if (app.scroll > app.scroll_max) { app.scroll = app.scroll_max; app.redraw(); }
    app.draw_failure(x, view.bottom() - 16, page_width);
    if (app.scroll_max > 0) {
        const float thumb = std::max(36.F, view.h * view.h / (view.h + app.scroll_max));
        app.canvas.fill({view.right() - 8, view.y + (view.h - thumb) * app.scroll / app.scroll_max, 4, thumb}, t::switch_off, 2);
    }
    app.canvas.pop_clip();
    draw_topbar(width);
    draw_rail(height);
    app.draw_popup();
    app.window_canvas.end();
}

void receive_update() {
    Update update;
    if (!app.worker->take(update)) return;
    app.games = std::move(update.games);
    for (const auto& game : app.games) if (game.pid && game.executable == app.launching) app.launching.clear();
    app.redraw();
    inspect_games();
    if (app.selected.empty() && !app.games.empty()) { select_game(app.games.front().executable); return; }
    if (update.executable != app.selected) return;
    app.nr_path = std::move(update.nr_path);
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
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: position(); app.press(app.mouse_x, app.mouse_y); if (!app.dragging.empty()) SetCapture(window); return 0;
    case WM_LBUTTONUP: if (!app.dragging.empty()) ReleaseCapture(); return 0;
    case WM_CAPTURECHANGED: app.dragging.clear(); app.redraw(); return 0;
    case WM_MOUSEWHEEL: {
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
    case WM_KEYDOWN: if (app.key_down(wparam)) return 0; break;
    case WM_KILLFOCUS: app.popup = {}; app.redraw(); return 0;
    case worker_message: if (app.worker) receive_update(); return 0;
    case install_message: installed_nr_result(static_cast<DWORD>(wparam)); return 0;
    case launch_message: launch_result(std::unique_ptr<std::wstring>(reinterpret_cast<std::wstring*>(lparam))); return 0;
    case finding_message: receive_finding(std::unique_ptr<Finding>(reinterpret_cast<Finding*>(lparam))); return 0;
    case check_message: receive_check(std::unique_ptr<Checked>(reinterpret_cast<Checked*>(lparam))); return 0;
    case report_message: receive_report(std::unique_ptr<Report>(reinterpret_cast<Report*>(lparam))); return 0;
    case show_message: ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW); SetForegroundWindow(window); return 0;
    case WM_DESTROY: app.inspector.reset(); app.worker.reset(); PostQuitMessage(0); return 0; // Waits for the last edit to be saved.
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    int count{};
    auto** arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    const bool install = arguments && count == 3 && !wcscmp(arguments[1], L"--install-nr");
    const std::filesystem::path source = install ? arguments[2] : L"";
    if (arguments) LocalFree(arguments);
    // The target is found here, never passed in: the administrator's copy of
    // this program writes one fixed file into the installed layer's folder.
    if (install) {
        try { return static_cast<int>(install_nr(source, layer_directory())); } catch (...) { return ERROR_GEN_FAILURE; }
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
    app.inspector = std::make_unique<Inspector>(app.window, finding_message);
    app.worker = std::make_unique<Worker>(app.window, worker_message);
    ShowWindow(app.window, show);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return 0;
}
