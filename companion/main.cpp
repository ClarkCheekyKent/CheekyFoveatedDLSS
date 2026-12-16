// Cheeky Companion: turns Cheeky on for OpenXR games and changes its settings
// from the desktop, live while a game runs. The layout follows Sim-QVFR's
// launcher by Williem3; see THIRD-PARTY.txt.
#include "resources.h"
#include "ui/canvas.hpp"
#include "inspect.hpp"
#include "worker.hpp"
#include "launch.hpp"
#include "support.hpp"
#include "../uevr/support_bundle.hpp"
#include <cmath>
#include <commdlg.h>
#include <deque>
#include <dwmapi.h>
#include <functional>
#include <memory>
#include <set>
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

enum class Page { overview, upscaling, frame_gen, dlss5, headset, diagnostics };
struct PageInfo {
    Page page;
    const wchar_t* name;
    const wchar_t* summary;
    std::uint32_t color, block; // Light ink, and the printed block behind its title.
    const std::vector<Row>& (*rows)();
    const char* key; // Turns the whole section on; null when nothing does.
};
const PageInfo pages[]{{Page::overview, L"Overview", L"", t::accent, t::maroon, nullptr, nullptr},
    {Page::upscaling, L"Upscaling", L"Full quality where you look, less work around it", t::upscaling, t::upscaling_block, rows::upscaling, "Enabled"},
    {Page::frame_gen, L"Frame Gen", L"Extra frames between the game's own", t::frame_gen, t::frame_gen_block, rows::frame_gen, "FgEnabled"},
    {Page::dlss5, L"DLSS 5", L"Neural rendering for the headset image", t::dlss5, t::dlss5_block, rows::dlss5, "NrEnabled"},
    {Page::headset, L"Headset", L"Where the focus area sits, and eye tracking", t::headset, t::headset_block, rows::headset, nullptr},
    {Page::diagnostics, L"Diagnostics", L"How the game runs, and what to do when it doesn't", t::diagnostics, t::diagnostics_block, rows::diagnostics, nullptr}};
// What is left of Upscaling in a game without DLSS.
const PageInfo focus_page{Page::upscaling, L"Focus area", L"Where Cheeky works at full quality", t::upscaling, t::upscaling_block, rows::upscaling, nullptr};

// Something that reacts to the pointer or keyboard, recorded as it is drawn.
struct Hit {
    Rect area;
    std::string id; // Empty: not a stop for the keyboard.
    std::function<void()> click;
    std::function<void(float)> drag; // Pointer x; used by sliders instead of click.
    std::function<void(int)> adjust; // Arrow keys: -1 or 1.
    bool scrolls{};
};
struct Popup {
    const Row* row{};
    std::vector<Option> options;
    Rect anchor;
    int hover{-1};
};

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

struct App {
    HWND window{};
    Canvas canvas;
    std::unique_ptr<Worker> worker;
    std::unique_ptr<Inspector> inspector;
    std::map<std::wstring, Details> details; // By executable name.
    std::vector<Game> games;
    std::wstring selected;
    Status status;
    Values values, shown; // As saved, and as Cheeky applies them in this game.
    bool game_dlss{true};  // Offer what needs the game's own DLSS.
    std::string message;
    bool failed{}, loaded{}, installing{};
    std::filesystem::path nr_path; // The DLSS 5 file the selected game loads; empty: none.
    std::uint64_t last_edit{};
    std::deque<std::pair<float, float>> rates; // Game and headset FPS, one a second.
    std::uint64_t last_rate{}, launched{};     // Tick counts.
    std::wstring launching, jump;              // A game being started; a heading to scroll to.
    std::set<std::string> folds;               // The open ones.
    std::string pressed;                       // The button pressed last, which says so for a moment.
    std::uint64_t pressed_at{};
    std::unique_ptr<Checked> checked; // Null: not known yet.
    std::uint64_t checked_at{};
    bool checking{}, reporting{};
    std::wstring report_error;
    Page page{Page::overview};
    std::uint32_t tint{t::accent}; // Controls take the color of the page they are on.
    float scroll{}, scroll_max{}, rail_scroll{}, rail_scroll_max{};
    std::vector<Hit> hits;
    std::string focus, dragging;
    bool keyboard{}, pointer_inside{};
    float x{}, y{};
    Popup popup;
} app;
const PageInfo& info(Page page) { return page == Page::upscaling && !app.game_dlss ? focus_page : pages[static_cast<int>(page)]; }

// ---- Text ----
std::wstring wide(std::string_view text) {
    const auto size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}
std::wstring format(const wchar_t* pattern, double value) { wchar_t text[64]{}; swprintf_s(text, pattern, value); return text; }
std::wstring percent(double value) { return format(L"%.0f%%", value * 100); }
std::wstring slider_text(const Row& row, double value) {
    switch (row.unit) {
    case Unit::percent: return format(row.step < .01F ? L"%.1f%%" : L"%.0f%%", value * 100);
    case Unit::times: return format(L"%.2fx", value);
    case Unit::milliseconds: return format(L"%.0f ms", value);
    case Unit::degrees: return format(L"%.0f\u00B0", value);
    case Unit::pixels: return format(L"%.0f px", value);
    default: return std::abs(value) < .005 ? L"0" : format(L"%+.2f", value);
    }
}
std::wstring option_text(std::span<const Option> options, double value) {
    for (const auto& option : options) if (option.value == value) return option.label;
    return format(L"%.0f", value);
}

// ---- Actions ----
const Game* current_game() {
    for (const auto& game : app.games) if (game.executable == app.selected) return &game;
    return nullptr;
}
void redraw() { InvalidateRect(app.window, nullptr, FALSE); }
void fail(const char* message) { app.message = message; app.failed = true; redraw(); }
void check_setup();
void go(Page page, const wchar_t* heading = L"") {
    app.page = page; app.scroll = 0; app.popup = {}; app.jump = heading;
    app.worker->watch(page == Page::diagnostics); // The numbers cost the game a little, so only while they show.
    check_setup();
    redraw();
}
void update_shown() {
    const auto found = app.details.find(app.selected);
    app.game_dlss = found == app.details.end() || !found->second.no_dlss() || found->second.show_all;
    app.shown = app.game_dlss ? app.values : without_game_dlss(app.values);
    if (found == app.details.end()) return;
    const auto& details = found->second;
    auto& shown = app.shown;
    const auto rr = details.ray_reconstruction;
    shown[fact::live] = app.status.reachable;
    shown[fact::sr] = rr != Seen::yes;
    shown[fact::rr] = rr == Seen::yes || (rr == Seen::unknown && (details.dlss.parts & dlss_ray_reconstruction));
    shown[fact::dx11] = details.dx11 == Seen::yes;
    shown[fact::hdr] = details.hdr == Seen::yes;
    shown[fact::no_dlss] = details.no_dlss();
    shown[fact::quad] = app.status.quad;
    shown[fact::quad_fg] = app.status.quad_fg;
    shown[fact::full_crop] = app.status.full_crop;
    for (const auto& view : app.status.views) shown[fact::view(view.number)] = view.role;
    for (const auto& fold : app.folds) shown[fold] = 1;
    // The outer views cannot use DLSS-G, so Cheeky runs this instead (src/fg_capture.cpp).
    if (app.status.quad_fg && app.game_dlss && method_of(shown, "FgPeripheralMethod") == cheeky_fg_dlss) shown["FgPeripheralMethod"] = cheeky_fg_dlss_vectors_bidirectional;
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
    redraw();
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
    redraw();
}
void set_show_all(const std::wstring& executable, bool on) {
    set_dlss_flag(executable, L"ShowAll", on);
    app.details[executable].show_all = on;
    redraw();
}
void select_game(const std::wstring& executable) {
    if (app.selected == executable) return;
    app.selected = executable;
    app.loaded = app.failed = false;
    app.values.clear(); app.rates.clear(); app.status = {}; app.popup = {}; app.scroll = 0;
    app.checked.reset(); app.report_error.clear();
    app.worker->select(executable);
    search_dlss(false); // Quick unless the game's files changed since the last time.
    redraw();
}
void set_value(const char* key, double value) {
    if (!app.loaded || value_of(app.values, key) == value) return;
    app.values[key] = value;
    update_shown();
    char text[32]{};
    sprintf_s(text, "%.5g", value);
    app.last_edit = app.worker->edit(app.selected, key, text);
    redraw();
}
void send(const std::string& command, const std::string& payload = {}) { app.last_edit = app.worker->command(app.selected, command, payload); redraw(); }
void set_row(const Row& row, double value) {
    if (row.view) { // A role, which belongs to one view of the running game.
        for (auto& view : app.status.views) {
            if (view.number != row.view || view.role == static_cast<int>(value)) continue;
            view.role = static_cast<int>(value);
            send("quad_assign", app.status.quad_session + ' ' + std::to_string(view.number) + ' ' + std::to_string(view.role) + ' ' + view.id + ' ' + view.generation);
        }
        return;
    }
    if (!row.write) { set_value(row.key, value); return; }
    const auto before = app.shown;
    auto after = before;
    row.write(after, static_cast<int>(value));
    for (const auto& [key, changed] : after) if (value_of(before, key) != changed) set_value(key.c_str(), changed);
}
bool just_pressed(const std::string& id, std::uint64_t within = 2000) { return app.pressed == id && GetTickCount64() - app.pressed_at < within; }
void note_press(const std::string& id) { app.pressed = id; app.pressed_at = GetTickCount64(); redraw(); }
void toggle_game(const Game& game) {
    if (!set_opted_in(game.executable, !game.enabled)) { fail("Could not change this game"); return; }
    for (auto& entry : app.games) if (entry.executable == game.executable) entry.enabled = !game.enabled;
    app.worker->refresh();
    redraw();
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
    if (!other_cheeky(path).empty()) go(Page::diagnostics); // It offers to move that installation away.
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
    redraw();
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
    redraw();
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
void locate_nr() {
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
    redraw();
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
    redraw();
    if (result == ERROR_SUCCESS || result == ERROR_CANCELLED) return;
    const bool in_use = result == ERROR_SHARING_VIOLATION || result == ERROR_ACCESS_DENIED || result == ERROR_USER_MAPPED_FILE ||
        result == ERROR_UNABLE_TO_REMOVE_REPLACED;
    const auto text = in_use ? std::wstring(L"The file is in use. Close your VR games and try again.")
        : L"Could not copy the file (error " + std::to_wstring(result) + L").";
    MessageBoxW(app.window, text.c_str(), L"Cheeky Companion", MB_ICONWARNING);
}

// ---- Controls ----
bool over(const Rect& r) { return app.pointer_inside && !app.popup.row && app.dragging.empty() && r.contains(app.x, app.y); }
bool has_focus(const std::string& id) { return app.keyboard && !app.popup.row && !id.empty() && app.focus == id; }
void focus_ring(const Rect& r, float radius) { app.canvas.stroke(r.inset(-3, -3), t::text, 2, radius + 3); }
void add_hit(Hit hit, float radius = t::control_radius) {
    if (has_focus(hit.id)) focus_ring(hit.area, radius);
    app.hits.push_back(std::move(hit));
}
float button_width(const std::wstring& label) { return app.canvas.measure(label, t::strong) + 32; }
void button(const std::string& id, const Rect& r, const std::wstring& label, bool primary, std::function<void()> click, bool scrolls = false, bool enabled = true) {
    if (!enabled) {
        app.canvas.stroke(r, t::raised, 1, t::control_radius);
        app.canvas.text(label, t::strong, r, t::disabled, Align::center);
        return;
    }
    const bool hot = over(r);
    app.canvas.fill(r, primary ? (hot ? t::accent_hover : t::accent) : (hot ? t::raised_hover : t::raised), t::control_radius);
    app.canvas.text(label, t::strong, r, primary ? t::on_accent : t::text, Align::center);
    add_hit({r, id, std::move(click), {}, {}, scrolls});
}
void switch_control(const std::string& id, float right, float middle, bool on, const Rect& area, std::function<void()> click) {
    const Rect track{right - t::switch_width, middle - t::switch_height / 2, t::switch_width, t::switch_height};
    app.canvas.fill(track, on ? app.tint : t::switch_off, t::switch_height / 2);
    app.canvas.circle(on ? track.right() - 12 : track.x + 12, middle, 8.5F, on ? t::on_accent : t::knob);
    if (has_focus(id)) focus_ring(track, t::switch_height / 2);
    app.hits.push_back({area, id, std::move(click), {}, {}, true});
}
void chevron(float x, float y, std::uint32_t color, bool down) {
    if (down) { app.canvas.line(x - 4, y - 2, x, y + 2, color, 1.6F); app.canvas.line(x, y + 2, x + 4, y - 2, color, 1.6F); }
    else { app.canvas.line(x - 2, y - 4.5F, x + 2.5F, y, color, 1.8F); app.canvas.line(x + 2.5F, y, x - 2, y + 4.5F, color, 1.8F); }
}

// Each section's mark, also used where the section is summed up.
void mark(Page page, float cx, float cy, float size, std::uint32_t color, std::uint32_t behind) {
    auto& canvas = app.canvas;
    const float r = size / 2;
    const auto at = [&](float dx, float dy) { return D2D1::Point2F(cx + dx * r, cy + dy * r); };
    switch (page) {
    case Page::overview: canvas.ring(cx, cy, r - 1, color, 2); canvas.circle(cx, cy, r * .4F, color); break;
    case Page::upscaling: canvas.polygon({at(0, -1.1F), at(1.1F, 0), at(0, 1.1F), at(-1.1F, 0)}, color); break;
    case Page::frame_gen: canvas.polygon({at(-1, -1), at(.15F, 0), at(-1, 1)}, color); canvas.polygon({at(0, -1), at(1.15F, 0), at(0, 1)}, color); break;
    case Page::dlss5:
        canvas.polygon({at(0, -1.25F), at(.32F, -.32F), at(1.25F, 0), at(.32F, .32F), at(0, 1.25F), at(-.32F, .32F), at(-1.25F, 0), at(-.32F, -.32F)}, color);
        break;
    case Page::headset:
        canvas.fill({cx - r * 1.2F, cy - r * .75F, size * 1.2F, size * .75F}, color, r * .4F);
        canvas.polygon({at(-.3F, .8F), at(0, .25F), at(.3F, .8F)}, behind);
        break;
    case Page::diagnostics: // Three bars, as in a chart.
        canvas.fill({cx - r * 1.1F, cy + r * .1F, r * .56F, r * .9F}, color);
        canvas.fill({cx - r * .28F, cy - r * .9F, r * .56F, r * 1.9F}, color);
        canvas.fill({cx + r * .54F, cy - r * .35F, r * .56F, r * 1.35F}, color);
        break;
    }
}
void sparkle(float cx, float cy, float r, Color color) {
    const auto at = [&](float dx, float dy) { return D2D1::Point2F(cx + dx * r, cy + dy * r); };
    app.canvas.polygon({at(0, -1), at(.2F, -.2F), at(1, 0), at(.2F, .2F), at(0, 1), at(-.2F, .2F), at(-1, 0), at(-.2F, -.2F)}, color);
}
// The logo's checkered sparkle: a plus of small squares.
void pixels(float cx, float cy, float s, Color color) {
    for (const auto& [x, y] : {std::pair{0, -1}, {-1, 0}, {1, 0}, {0, 1}}) app.canvas.fill({cx + (x - .5F) * s, cy + (y - .5F) * s, s, s}, color);
}
// A printed block with the logo's double ring as its border, worn at the end.
void badge(const Rect& r, std::uint32_t color) {
    app.canvas.fill(r, color, t::radius);
}
void badge_finish(const Rect& r) {
    app.canvas.stroke(r, t::cream, 2, t::radius);
    app.canvas.stroke(r.inset(5, 5), {t::cream, .55F}, 1, t::radius - 3);
    app.canvas.wear(r, .34F, t::navy);
}
void draw_icon(const std::shared_ptr<const Picture>& icon, const Rect& r, float alpha) {
    if (!icon) return;
    app.canvas.picture(icon, r, alpha, 5);
    app.canvas.stroke(r, {t::cream, .4F * alpha}, 1, 5);
}
// An ordinary card: thin double outline and a little grain.
void panel(const Rect& r, std::uint32_t color = t::surface) {
    app.canvas.fill(r, color, t::radius);
    app.canvas.wear(r, .05F, t::cream);
    app.canvas.stroke(r, {t::cream, .26F}, 1, t::radius);
    app.canvas.stroke(r.inset(3, 3), {t::cream, .1F}, 1, t::radius - 2);
}

// ---- Focus area ----
struct Focus { float w{1}, h{1}, x{.5F}, y{.5F}, round{}, soft{}; bool follows{}; }; // Shares of one eye's image.
Focus focus_area(Page page) {
    const auto v = [](const char* key) { return static_cast<float>(value_of(app.shown, key)); };
    if (is_on(app.shown, page == Page::frame_gen ? fact::quad_fg : fact::quad)) return {}; // Each view is treated as a whole.
    if ((page == Page::frame_gen && !is_on(app.shown, "FgFoveated")) || (page == Page::dlss5 && !is_on(app.shown, "NrFoveated"))) return {};
    const bool own_fg = page == Page::frame_gen && !is_on(app.shown, "FgMatchSrRegion"), own_nr = page == Page::dlss5 && !is_on(app.shown, "NrUseSrFoveation");
    Focus f{v("Width"), v("Height"), .5F, .5F, v("Roundness"), v("TransitionWidth"), value_of(app.shown, "CenterMode") != 0};
    if (own_fg) { f.w = v("FgWidth"); f.h = v("FgHeight"); f.round = 0; f.soft = v("FgFeather"); }
    if (own_nr) { f.w = v("NrWidth"); f.h = v("NrHeight"); f.round = v("NrRoundness"); f.soft = v("NrTransitionWidth"); }
    // As in calculate_foveation_geometry: an offset moves the area within the room it leaves.
    if (!f.follows) f.y += (1 - f.h) / 2 * v(is_on(app.shown, "AutoStereoAlignment") ? "AlignedHeightOffset" : "HeightOffset");
    if (own_fg) { f.x += v("FgXOffset"); f.y += v("FgYOffset"); }
    f.x = std::clamp(f.x, f.w / 2, 1 - f.w / 2);
    f.y = std::clamp(f.y, f.h / 2, 1 - f.h / 2);
    return f;
}
void draw_eye(const Rect& eye, const Focus& f, std::uint32_t color) {
    auto& canvas = app.canvas;
    canvas.fill(eye, t::rail, t::radius);
    const Rect area{eye.x + eye.w * (f.x - f.w / 2), eye.y + eye.h * (f.y - f.h / 2), eye.w * f.w, eye.h * f.h};
    const float shorter = std::min(area.w, area.h), radius = std::max(3.F, shorter / 2 * f.round);
    // Dots stand for detail: far apart outside the focus area, close together inside.
    const auto dots = [&](const Rect& r, float step, float size, Color c) {
        for (float y = r.y + step / 2; y < r.bottom() - 1; y += step)
            for (float x = r.x + step / 2; x < r.right() - 1; x += step) canvas.fill({x - size / 2, y - size / 2, size, size}, c);
    };
    dots(eye, 17, 5, {t::muted, .32F});
    canvas.fill(area, t::rail, radius);
    canvas.fill(area, {color, .2F}, radius);
    dots(area.inset(radius * .3F, radius * .3F), 8.5F, 3.4F, {color, .75F});
    canvas.stroke(area, color, 2, radius);
    if (const float soft = std::min(f.soft * shorter, shorter * .45F); soft > 3) canvas.stroke(area.inset(soft, soft), {color, .45F}, 1, std::max(2.F, radius - soft));
}
// The page's toggle that belongs with the picture, if it is on offer.
const Row* view_toggle(const PageInfo& page) {
    if (page.page == Page::overview) return nullptr;
    for (const auto& row : page.rows()) if (row.with_view && is_shown(row, app.shown, app.game_dlss)) return &row;
    return nullptr;
}
// Returns whether `toggle` fits into `room` under the picture; if not, it is
// left out and stays with the other rows.
bool draw_preview(Page page, float x, float y, float width, float room, const Row* toggle) {
    const auto f = focus_area(page);
    const auto color = info(page).color;
    const bool whole = f.w >= .995F && f.h >= .995F;
    const std::wstring note = is_on(app.shown, page == Page::frame_gen ? fact::quad_fg : fact::quad) ? L"This game draws its focus area as a view of its own, and Cheeky works on all of it." : whole ? L"The whole image is treated the same." : f.follows ? L"Moves with your eyes. Shown looking straight ahead." : L"Stays in this place in both eyes.";
    const float eye = width - 40, eye_h = eye * .96F, note_h = app.canvas.measure_height(note, t::detail, eye), help_w = eye - t::switch_width - 16;
    const float toggle_h = toggle ? app.canvas.measure_height(toggle->help, t::detail, help_w) + 46 : 0;
    float height = 144 + eye_h + note_h;
    if (height + toggle_h > room) toggle = nullptr;
    if (toggle) height += toggle_h;
    panel({x, y, width, height});
    mark(page, x + 27, y + 28, 11, color, t::surface);
    app.canvas.text(L"One eye's view", t::section, {x + 42, y + 18, eye, 20}, t::text);
    draw_eye({x + 20, y + 52, eye, eye_h}, f, color);
    const float at = y + 52 + eye_h + 12;
    const auto share = percent(f.w * f.h);
    const float number = app.canvas.text(share, t::number, {x + 20, at, eye, 40}, color);
    app.canvas.text(L"of the image is in the focus area", t::detail, {x + 30 + number, at + 4, eye - number - 10, 36}, t::muted, Align::leading, true);
    app.canvas.text(note, t::detail, {x + 20, at + 50, eye, note_h + 4}, t::muted, Align::leading, true);
    if (!toggle) return false;
    const Rect row{x, y + height - toggle_h - 4, width, toggle_h};
    app.canvas.line(x + 20, row.y, row.right() - 20, row.y, t::line, 1);
    app.canvas.text(toggle->label, t::strong, {x + 20, row.y + 10, help_w, 24}, t::text);
    app.canvas.text(toggle->help, t::detail, {x + 20, row.y + 34, help_w, toggle_h - 34}, t::muted, Align::leading, true);
    switch_control(toggle->key, row.right() - 20, row.y + toggle_h / 2, is_on(app.shown, toggle->key), row, [toggle] { set_row(*toggle, !is_on(app.shown, toggle->key)); });
    return true;
}

void step_choice(const Row& row, int direction) {
    const auto options = offered(row, app.shown, app.game_dlss);
    const auto count = static_cast<std::ptrdiff_t>(options.size());
    for (std::ptrdiff_t i = 0; i < count; ++i) {
        if (options[i].value != row_value(row, app.shown)) continue;
        if (i + direction >= 0 && i + direction < count) set_row(row, options[i + direction].value);
        return;
    }
}
// Few short options are shown side by side, others in a list. 0: a list.
float segment_width(std::span<const Option> options) {
    if (options.size() > 4) return 0;
    float width{};
    for (const auto& option : options) width = std::max(width, app.canvas.measure(option.label, t::value) + 24);
    return width * options.size() <= 350 ? width : 0;
}
void draw_choice(const Row& row, float right, float middle) {
    const double value = row_value(row, app.shown);
    const auto options = offered(row, app.shown, app.game_dlss);
    if (const float each = segment_width(options); each > 0) {
        const float width = each * options.size();
        const Rect track{right - width, middle - t::control_height / 2, width, t::control_height};
        app.canvas.fill(track, t::raised, t::control_radius);
        // The keyboard stops here once; the pointer reaches the parts, added later.
        add_hit({track, row.key, {}, {}, [&row](int d) { step_choice(row, d); }, true});
        for (std::size_t i = 0; i < options.size(); ++i) {
            const Rect part{track.x + each * i, track.y, each, track.h};
            const bool chosen = options[i].value == value;
            if (chosen) app.canvas.fill(part.inset(3, 3), app.tint, t::control_radius - 2);
            else if (over(part)) app.canvas.fill(part.inset(3, 3), t::raised_hover, t::control_radius - 2);
            app.canvas.text(options[i].label, t::value, part, chosen ? t::on_accent : t::text, Align::center);
            app.hits.push_back({part, {}, [&row, to = options[i].value] { app.focus = row.key; set_row(row, to); }, {}, {}, true});
        }
        return;
    }
    const Rect box{right - 280, middle - t::control_height / 2, 280, t::control_height};
    app.canvas.fill(box, over(box) ? t::raised_hover : t::raised, t::control_radius);
    app.canvas.text(option_text(options, value), t::value, {box.x + 12, box.y, box.w - 40, box.h}, t::text);
    chevron(box.right() - 17, middle, t::muted, true);
    add_hit({box, row.key, [&row, box, options] { app.popup = {&row, options, box, -1}; redraw(); }, {}, [&row](int d) { step_choice(row, d); }, true});
}
void draw_slider(const Row& row, float right, float middle) {
    const double value = value_of(app.shown, row.key);
    const Rect track{right - 280, middle - 2, 206, 4};
    const float share = std::clamp(static_cast<float>(value - row.low) / (row.high - row.low), 0.F, 1.F), knob = track.x + track.w * share;
    const Rect area{track.x - 10, middle - 17, track.w + 20, 34};
    const auto to_step = [&row](double v) { return std::clamp<double>(std::round(v / row.step) * row.step, row.low, row.high); };
    // Offsets grow from zero, everything else from the left.
    const float origin = row.low < 0 ? track.x + track.w * -row.low / (row.high - row.low) : track.x;
    app.canvas.fill(track, t::switch_off, 2);
    app.canvas.fill({std::min(origin, knob), track.y, std::abs(knob - origin), track.h}, app.tint, 2);
    app.canvas.circle(knob, middle, app.dragging == row.key || over(area) ? 9.F : 8.F, app.tint);
    app.canvas.circle(knob, middle, 3, t::on_accent);
    app.canvas.text(slider_text(row, value), t::value, {right - 62, middle - 12, 62, 24}, t::text, Align::trailing);
    add_hit({area, row.key, {},
        [&row, track, to_step](float x) { set_value(row.key, to_step(row.low + (row.high - row.low) * std::clamp((x - track.x) / track.w, 0.F, 1.F))); },
        [&row, to_step](int d) { set_value(row.key, to_step(value_of(app.shown, row.key) + d * row.step)); }, true});
}

// ---- Pages ----
void rule(float x, float y, float width, Color color) {
    app.canvas.fill({x, y - 2, width, 2}, color);
    app.canvas.fill({x, y + 2, width, 1}, {color.rgb, color.alpha * .5F});
}
std::wstring row_help(const Row& row) {
    std::wstring help = row.help;
    if (row.kind == RowKind::button && !app.status.reachable) help += (help.empty() ? L"" : L" ") + std::wstring(L"Needs the game running.");
    return help;
}
std::wstring row_text(const Row& row) {
    if (!row.options.empty()) return option_text(row.options, row_value(row, app.shown));
    const std::string_view key = row.key;
    std::string text = key == "@quad_status" ? app.status.quad_state : key == "@calibration" ? app.status.calibration : std::string{};
    for (const auto& view : app.status.views) if (view.number == row.view) text = view.name;
    return text.empty() ? L"Not known yet" : wide(text);
}
void draw_row_button(const Row& row, float right, float middle) {
    const std::string id = row.key;
    const std::wstring label = row.button;
    const float w = button_width(label);
    button(id, {right - w, middle - t::control_height / 2, w, t::control_height}, just_pressed(id) ? L"Done" : label, false,
        [id] { send(id.substr(0, id.find('#'))); note_press(id); }, true, app.status.reachable);
}
// `elsewhere`: a row that is drawn in another place.
float draw_rows(const std::vector<Row>& rows, const Row* elsewhere, std::uint32_t color, float x, float y, float width) {
    constexpr float pad = 20;
    const auto text_room = [&](const Row& row) {
        return width - pad * 2 - (row.kind == RowKind::note || row.kind == RowKind::fold ? 0 : row.kind == RowKind::toggle ? t::switch_width + 24
            : row.kind == RowKind::button ? button_width(row.button) + 24 : 354);
    };
    for (std::size_t i = 0; i < rows.size();) {
        const Row* heading = rows[i].kind == RowKind::heading ? &rows[i++] : nullptr;
        // Rows up to the next heading share one card, so measure them first.
        struct Placed { const Row* row; float height; };
        std::vector<Placed> placed;
        float total{};
        for (; i < rows.size() && rows[i].kind != RowKind::heading; ++i) {
            const auto& row = rows[i];
            if (&row == elsewhere || !is_shown(row, app.shown, app.game_dlss)) continue;
            const auto help = row_help(row);
            const float height = row.kind == RowKind::note ? app.canvas.measure_height(row.label, t::detail, text_room(row)) + 24
                : !help.empty() ? app.canvas.measure_height(help, t::detail, text_room(row)) + 46
                : row.kind == RowKind::info ? std::max(44.F, app.canvas.measure_height(row_text(row), t::value, 330) + 24) : row.kind == RowKind::fold ? 46.F : 54.F;
            placed.push_back({&row, height});
            total += height;
        }
        if (placed.empty()) continue;
        if (heading && std::wstring_view(heading->label) != info(app.page).name) { // The title says it already.
            if (app.jump == heading->label) { app.scroll += y - t::topbar_height - 12; app.jump.clear(); redraw(); }
            sparkle(x + 7, y + 22, 8, t::cream);
            const float label = app.canvas.text(heading->label, t::section, {x + 22, y + 12, width, 20}, t::text);
            rule(x + label + 34, y + 22, width - label - 34, color);
            y += 42;
        }
        panel({x, y, width, total});
        for (const auto& [placed_row, height] : placed) {
            const auto& row = *placed_row;
            const float middle = y + height / 2, right = x + width - pad, room = text_room(row);
            if (&row != placed.front().row) app.canvas.line(x + pad, y, right, y, t::line, 1);
            if (row.kind == RowKind::note) app.canvas.text(row.label, t::detail, {x + pad, y + 12, room, height}, t::muted, Align::leading, true);
            else if (row.kind == RowKind::fold) {
                const Rect line{x, y, width, height};
                const bool open = app.folds.contains(row.key), hot = over(line);
                chevron(x + pad + 5, middle, hot ? t::text : color, open);
                app.canvas.text(row.label, t::strong, {x + pad + 20, middle - 12, room, 24}, hot ? t::text : color);
                add_hit({line, row.key, [&row] { if (!app.folds.erase(row.key)) app.folds.insert(row.key); redraw(); }, {}, {}, true});
            } else {
                const auto help = row_help(row);
                app.canvas.text(row.label, t::strong, {x + pad, !help.empty() ? y + 10 : middle - 12, room, 24}, t::text);
                if (!help.empty()) app.canvas.text(help, t::detail, {x + pad, y + 34, room, height - 34}, t::muted, Align::leading, true);
                if (row.kind == RowKind::toggle)
                    switch_control(row.key, right, middle, row_value(row, app.shown) != 0, {x, y, width, height}, [&row] { set_row(row, row_value(row, app.shown) == 0); });
                else if (row.kind == RowKind::info) {
                    const auto text = row_text(row);
                    const float text_h = app.canvas.measure_height(text, t::value, 330);
                    app.canvas.text(text, t::value, {right - 330, middle - text_h / 2, 330, text_h + 2}, t::muted, Align::trailing, true);
                } else if (row.kind == RowKind::button) draw_row_button(row, right, middle);
                else if (row.kind == RowKind::slider) draw_slider(row, right, middle);
                else draw_choice(row, right, middle);
            }
            y += height;
        }
        y += 14;
    }
    return y;
}
// The second press does it: a page can hold a lot of tuning.
float draw_reset(const PageInfo& page, float x, float y, float width) {
    const bool sure = just_pressed("reset", 5000);
    const std::wstring label = sure ? L"Press again to reset" : just_pressed("reset-done") ? L"Done" : L"Reset this page";
    const float w = button_width(label);
    if (sure) app.canvas.text(std::wstring(L"Puts everything on ") + page.name + L" back to its default.", t::detail, {x, y + 8, width - w - 16, 20}, t::warning);
    button("reset", {x + width - w, y, w, t::control_height}, label, sure, [which = page.page, sure] {
        if (!sure) { note_press("reset"); return; }
        send(which == Page::upscaling ? "defaults_sr" : which == Page::frame_gen ? "defaults_fg" : which == Page::dlss5 ? "defaults_nr" : "defaults_gaze");
        note_press("reset-done");
    }, true);
    return y + t::control_height + 10;
}
float draw_nr_card(float x, float y, float width) {
    const bool found = !app.nr_path.empty(), beside_game = nr_beside_game();
    const std::wstring label = app.installing ? L"Installing..." : beside_game ? L"Use in all games..." : found ? L"Replace..." : L"Locate nvngx_dlssnr.dll...";
    const float button_w = button_width(label), room = width - button_w - 60;
    const std::wstring help = beside_game ? L"Next to this game's program, so only this game uses it." : found ? L"In Cheeky's folder, so every OpenXR game you turn on can use it."
        : L"Choose your copy of NVIDIA's file. Cheeky copies it to its own folder for every OpenXR game.";
    const float help_h = app.canvas.measure_height(help, t::detail, room);
    const float height = std::max(76.F, help_h + (found ? app.canvas.measure_height(app.nr_path.wstring(), t::detail, room) + 4 : 0) + 54);
    panel({x, y, width, height}, found ? t::live_surface : t::warning_surface);
    app.canvas.text(found ? L"DLSS 5 file found" : L"DLSS 5 file not found", t::strong, {x + 20, y + 14, room, 22}, found ? t::live : t::warning);
    if (found) app.canvas.text(app.nr_path.wstring(), t::detail, {x + 20, y + 42 + help_h, room, height}, t::muted, Align::leading, true);
    app.canvas.text(help, t::detail, {x + 20, y + 38, room, height}, t::text, Align::leading, true);
    button("nr-locate", {x + width - button_w - 20, y + (height - t::control_height) / 2, button_w, t::control_height}, label, !found, locate_nr, true);
    return y + height + 14;
}

float draw_header(const PageInfo& page, float x, float y, float width) {
    const Rect card{x, y, width, 104};
    badge(card, page.block);
    sparkle(card.right() - 62, y + 44, 19, t::cream);
    pixels(card.right() - 32, y + 72, 5, t::cream);
    mark(page.page, x + 33, y + 39, 14, t::cream, page.block);
    app.canvas.text(page.name, t::hero, {x + 52, y + 20, width - 150, 38}, t::text);
    app.canvas.text(page.summary, t::strong, {x + 24, y + 63, width - 120, 22}, t::text);
    badge_finish(card);
    return card.bottom() + 14;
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
    panel({x, y, width, height});
    app.canvas.fill({x, y, 5, height}, color, 2);
    app.canvas.text(text, t::body, {x + 22, y + 12, width - 40, height}, t::text, Align::leading, true);
    return y + height + 18;
}
// The last minute: the game's frames solid, frames added for the headset above them.
void draw_rates(const Rect& r) {
    constexpr std::size_t count = 60;
    float top = 30;
    for (const auto& [game, headset] : app.rates) top = std::max({top, game, headset});
    const float step = r.w / count;
    for (std::size_t i = 0; i < app.rates.size(); ++i) {
        const auto& [game, headset] = app.rates[i];
        const float x = r.x + step * (count - app.rates.size() + i), game_h = r.h * game / top, headset_h = r.h * std::max(game, headset) / top;
        if (headset_h > game_h + .5F) app.canvas.fill({x, r.bottom() - headset_h, step - 1, headset_h - game_h}, {t::frame_gen, .75F});
        app.canvas.fill({x, r.bottom() - game_h, step - 1, game_h}, t::accent);
    }
    app.canvas.fill({r.x, r.bottom(), r.w, 2}, t::line);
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
    panel({x, y, width, 100 + text_h}, t::warning_surface);
    app.canvas.text(L"No DLSS found in this game", t::strong, {x + 20, y + 12, width - 40, 22}, t::warning);
    app.canvas.text(text, t::detail, {x + 20, y + 36, width - 40, text_h + 4}, t::text, Align::leading, true);
    app.canvas.line(x + 20, at, x + width - 20, at, t::line, 1);
    app.canvas.text(L"Show game-DLSS options anyway", t::strong, {x + 20, at + 12, width - 100, 24}, t::text);
    app.tint = t::accent;
    switch_control("show-all", x + width - 20, at + 24, details.show_all, {x, at, width, 48},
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
    const float rescan_w = game.path.empty() ? 0 : button_width(rescan), dlss_room = room - (rescan_w > 0 ? rescan_w + 12 : 0);
    const float help_h = canvas.measure_height(help, t::detail, room - 60), switch_h = 52 + help_h, chart_h = 84,
        dlss_h = 52 + std::max(17.F, canvas.measure_height(dlss, t::detail, dlss_room));
    const bool measured = !app.rates.empty();
    const std::wstring empty = L"Play with Cheeky on and the frame rate shows up here.";
    const float rates_h = measured ? 104 + chart_h : 62 + canvas.measure_height(empty, t::detail, room);
    const Rect card{x, y, width, hero + switch_h + dlss_h + rates_h + 20};
    panel(card);
    // The game's icon on a green band, its name on a maroon one below.
    const Rect sky{x, y, width, 66}, all{x, y, width, hero};
    badge(all, t::maroon);
    canvas.fill({x, y, width, sky.h}, t::frame_gen_block, t::radius);
    canvas.fill({x, y + 20, width, sky.h - 20}, t::frame_gen_block);
    sparkle(x + width - pad - 92, y + 28, 10, t::cream);
    pixels(x + width - pad - 70, y + 42, 3, t::cream);
    canvas.fill({x, sky.bottom() - 1, width, 2}, t::cream);
    canvas.text(L"Selected game", t::section, {x + pad, y + 34, room, 18}, t::text);
    const Rect icon{x + width - pad - 46, y + 11, 46, 46};
    canvas.text(game.name, title, {x + pad, y + 79, room, name_h + 2}, t::text, Align::leading, true);
    canvas.text(game.executable, t::detail, {x + pad, y + 83 + name_h, room, 18}, t::cream);
    badge_finish(all);
    draw_icon(details.icon, icon, 1); // Over the wear, so it stays clean.
    float at = y + hero;
    canvas.text(L"Cheeky in this game", t::strong, {x + pad, at + 15, room - 60, 22}, t::text);
    canvas.text(help, t::detail, {x + pad, at + 38, room - 60, help_h + 2}, t::muted, Align::leading, true);
    switch_control("enable", x + width - pad, at + 8 + switch_h / 2, game.enabled, {x, at, width, switch_h}, [game] { toggle_game(game); });
    at += switch_h;
    canvas.line(x + pad, at, x + width - pad, at, t::line, 1);
    canvas.text(L"Game's DLSS", t::strong, {x + pad, at + 10, dlss_room, 22}, t::text);
    canvas.text(dlss, t::detail, {x + pad, at + 33, dlss_room, dlss_h}, t::muted, Align::leading, true);
    if (rescan_w > 0) button("rescan", {x + width - pad - rescan_w, at + 12, rescan_w, t::control_height}, rescan, false, [] { search_dlss(true); }, true);
    at += dlss_h + 8;
    rule(x + pad, at, room, t::cream);
    canvas.text(L"Frame rate", t::section, {x + pad, at + 16, room, 18}, t::text);
    if (measured) {
        const auto stat = [&](float sx, const wchar_t* label, double fps, std::uint32_t color) {
            const float w = canvas.text(format(L"%.0f", fps), t::number, {sx, at + 38, room / 2, 36}, color);
            canvas.text(label, t::detail, {sx + w + 8, at + 46, room / 2 - w, 24}, t::muted);
        };
        stat(x + pad, L"game", app.rates.back().first, t::accent);
        if (app.rates.back().second > 0) stat(x + pad + room / 2, L"headset", app.rates.back().second, t::frame_gen);
        draw_rates({x + pad, at + 84, room, chart_h - 8});
    } else canvas.text(empty, t::detail, {x + pad, at + 40, room, 60}, t::muted, Align::leading, true);
    return card.bottom();
}

float draw_focus_card(float x, float y, float width) {
    const auto f = focus_area(Page::upscaling);
    const Rect card{x, y, width, 166};
    const bool hot = over(card);
    panel(card, hot ? t::raised : t::surface);
    draw_eye({x + 18, y + 18, 136, 130}, f, !app.game_dlss || is_on(app.shown, "Enabled") ? t::upscaling : t::muted);
    const float at = x + 172, room = width - 190;
    const auto* title = app.canvas.measure(L"Focus area", t::section) <= room ? L"Focus area" : L"Focus";
    app.canvas.text(title, t::section, {at, y + 20, room, 18}, t::text);
    app.canvas.text(percent(f.w * f.h), t::number, {at, y + 46, room, 36}, t::accent);
    app.canvas.text(f.follows ? L"of the image, following your eyes" : L"of the image, in a fixed place", t::detail, {at, y + 86, room, 52}, t::muted, Align::leading, true);
    add_hit({card, "focus-card", [] { go(Page::upscaling, L"Focus area"); }, {}, {}, true}, t::radius);
    return card.bottom();
}

struct Tile { const wchar_t* title; std::wstring text; const wchar_t* heading; bool warning{}; std::function<void()> click{}; };
std::vector<Tile> tiles(Page page) {
    const auto& v = app.shown;
    const auto chosen = [&](const char* key, std::span<const Option> options) { return option_text(options, value_of(v, key)); };
    switch (page) {
    case Page::upscaling:
        return {{L"Focus area", percent(value_of(v, "Width")) + L" wide, " + percent(value_of(v, "Height")) + L" high", L"Focus area"},
            {L"Center", L"Preset: " + (is_on(v, fact::sr) ? chosen("CenterPreset", choices::center_preset) : chosen("RrCenterPreset", choices::rr_preset)) + L"\nSupersampling " + format(L"%.2fx", value_of(v, "CenterSupersampling")), L"Quality"},
            {L"Periphery", is_on(v, "PeripheralDlaa") ? L"DLSS at " + percent(value_of(v, "PeripheralDlaaScale")) + L"\nPreset: " +
                    (is_on(v, fact::sr) ? chosen("PeripheralDlaaPreset", choices::periphery_preset) : chosen("RrPeripheralPreset", choices::rr_preset))
                : std::wstring(L"Not upscaled with DLSS"), L"Quality"}};
    case Page::frame_gen: {
        const auto method = [&](const char* key) {
            const auto number = method_of(v, key);
            return option_text(choices::fg_periphery_type, parts::fg_type(number)) +
                (cheeky_fg_shader(number) ? L": " + lower(option_text(choices::fg_interpolation, parts::fg_interpolation(number))) : std::wstring{});
        };
        const auto scale = [&](const char* key) { return L"\nScale " + format(L"%.0f%%", value_of(v, key)); };
        return {{L"Multiplier", is_on(v, "FgAutoMultiplier") ? L"Automatic, 2x to 4x" : chosen("FgMultiplier", choices::multiplier), L""},
            {L"Center", method("FgCenterMethod") + scale("FgResolutionPercent"), L"Center"},
            {L"Periphery", shown::fg_foveated(v) ? method("FgPeripheralMethod") + scale("FgPeripheralPercent") : std::wstring(L"Same as the center"), L"Periphery"}};
    }
    case Page::dlss5: return {
        !app.nr_path.empty() ? Tile{L"Applied to", chosen("NrProcessingOrder", choices::nr_location), L""}
            : Tile{L"File needed", L"Choose your copy of nvngx_dlssnr.dll", L"", true, locate_nr},
        {L"Look", chosen("NrStyle", choices::nr_style) + L" style\nIntensity " + percent(value_of(v, "NrIntensity")), L"Look"},
        {L"Speed", L"Working scale " + percent(value_of(v, "NrWorkingScale")) + (is_on(v, "NrFoveated") ? L"\nOnly where you look" : L"\nWhole image"), L"Speed"}};
    default: return {
        {L"Focus follows", value_of(v, "CenterMode") != 0 ? chosen("CenterMode", choices::center_mode) + L"\nSmoothing " + format(L"%.0f ms", value_of(v, "GazeSmoothingMs"))
            : std::wstring(L"Nothing, it stays in place"), L""},
        {L"Eye alignment", is_on(v, "AutoStereoAlignment") ? L"Automatic" : L"Set by hand", L""},
        {L"Performance overlay", chosen("PerformanceOverlay", choices::overlay), L"", false, [] { go(Page::diagnostics, L"Performance overlay"); }}};
    }
}
float draw_section(Page page, float x, float y, float width) {
    auto& canvas = app.canvas;
    const auto& section = info(page);
    const bool on = !section.key || is_on(app.shown, section.key);
    mark(page, x + 8, y + 12, 12, section.color, t::background);
    const float label = canvas.text(section.name, t::section, {x + 24, y + 2, width, 20}, t::text);
    float line_end = x + width;
    if (section.key) {
        // A running game says what it is really doing.
        const auto& live = page == Page::frame_gen ? app.status.frame_gen : page == Page::dlss5 ? app.status.dlss5 : std::string{};
        const std::wstring state = !on ? L"Off" : app.status.reachable && !live.empty() ? wide(live) : L"On";
        const float state_w = std::min(canvas.measure(state, t::badge), width * .5F);
        const Rect area{x + width - t::switch_width - state_w - 16, y - 2, t::switch_width + state_w + 16, 28};
        canvas.text(state, t::badge, {area.x + 4, y + 2, state_w + 2, 20}, on ? section.color : t::muted);
        app.tint = section.color;
        switch_control(std::string("section-") + section.key, x + width, y + 12, on, area, [key = section.key, on] { set_value(key, !on); });
        line_end = area.x - 6;
    }
    rule(x + 36 + label, y + 12, line_end - x - 36 - label, on ? section.color : t::line);
    y += 34;
    const auto all = tiles(page);
    constexpr float gap = 12;
    const int columns = std::min<int>(width >= 520 ? 3 : 2, static_cast<int>(all.size()));
    const float tile_w = (width - gap * (columns - 1)) / columns, text_w = tile_w - 32;
    float tile_h = 74;
    for (const auto& tile : all) tile_h = std::max(tile_h, 60 + canvas.measure_height(tile.text, t::detail, text_w));
    for (std::size_t i = 0; i < all.size(); ++i) {
        const auto& tile = all[i];
        Rect r{x + (tile_w + gap) * (i % columns), y + (tile_h + gap) * (i / columns), tile_w, tile_h};
        if (i + 1 == all.size()) r.w = x + width - r.x; // The last one fills its row.
        const bool hot = over(r);
        panel(r, tile.warning ? t::warning_surface : hot ? t::raised : t::surface);
        if (hot) canvas.stroke(r, tile.warning ? t::warning : section.color, 2, t::radius);
        canvas.text(tile.title, t::heading, {r.x + 16, r.y + 14, text_w - 14, 24}, tile.warning ? t::warning : on ? t::text : t::muted);
        chevron(r.right() - 18, r.y + 26, hot ? t::text : t::muted, false);
        canvas.text(tile.text, t::detail, {r.x + 16, r.y + 42, text_w, r.h - 42}, tile.warning ? t::text : on ? t::muted : t::disabled, Align::leading, true);
        add_hit({r, "tile-" + std::to_string(static_cast<int>(page)) + std::to_string(i),
            [page, heading = tile.heading, click = tile.click] { if (click) click(); else go(page, heading); }, {}, {}, true}, t::radius);
    }
    return y + (tile_h + gap) * ((all.size() + columns - 1) / columns) + 10;
}
// ---- Diagnostics ----
SetupCheck setup_of(const Game& game) { return {game.executable, game.path, app.nr_path, game.enabled, game.pid != 0, is_on(app.values, "NrEnabled")}; }
// Looks again when something about the game changes, and every few seconds while the page is open.
void check_setup() {
    const auto* game = current_game();
    if (app.page != Page::diagnostics || !game || !app.loaded || app.checking) return;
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
    redraw();
    check_setup(); // The choice may have changed meanwhile.
}
void create_report(bool issue) {
    const auto* game = current_game();
    if (!game || app.reporting) return;
    app.reporting = true; app.report_error.clear();
    redraw();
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
    redraw();
    if (!report->error.empty()) { app.report_error = wide(report->error); return; }
    show_in_folder(report->zip.file);
    if (report->issue) ShellExecuteW(app.window, L"open", cheeky::foveated_dlss::support_issue_url(report->zip.file, report->zip.summary, CheekyRuntimeHost::openxr_layer).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}
void repair(const Problem& problem) {
    const auto* game = current_game();
    if (!game) return;
    switch (problem.fix) {
    case Fix::turn_on: if (!game->enabled) toggle_game(*game); break;
    case Fix::locate_nr: locate_nr(); break;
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

float draw_title(const wchar_t* title, float x, float y, float width) {
    sparkle(x + 8, y + 12, 8, t::cream);
    const float label = app.canvas.text(title, t::section, {x + 23, y + 2, width, 20}, t::text);
    rule(x + 36 + label, y + 12, width - 36 - label, t::cream);
    return y + 34;
}
float draw_problems(float x, float y, float width) {
    auto& canvas = app.canvas;
    y = draw_title(L"Problems found", x, y, width);
    const float room = width - 40;
    if (!app.checked) {
        panel({x, y, width, 48});
        canvas.text(L"Checking...", t::detail, {x + 20, y, room, 48}, t::muted);
        return y + 66;
    }
    const auto& all = app.checked->problems;
    if (std::none_of(all.begin(), all.end(), [](const Problem& problem) { return !problem.harmless; })) {
        panel({x, y, width, 48}, t::live_surface);
        canvas.text(L"No problems found", t::strong, {x + 20, y, room, 48}, t::live);
        y += 58;
    }
    for (std::size_t i = 0; i < all.size(); ++i) {
        const auto& problem = all[i];
        const wchar_t* label = problem.fix == Fix::turn_on ? L"Turn on" : problem.fix == Fix::use_program ? L"Use that program" : problem.fix == Fix::move_files ? L"Move to backup..."
            : problem.fix == Fix::locate_nr ? L"Locate nvngx_dlssnr.dll..." : nullptr;
        const float title_h = canvas.measure_height(problem.title, t::strong, room), text_h = canvas.measure_height(problem.text, t::detail, room),
            height = 12 + title_h + 4 + text_h + (label ? t::control_height + 12 : 0) + 16;
        panel({x, y, width, height}, problem.harmless ? t::surface : t::warning_surface);
        canvas.text(problem.title, t::strong, {x + 20, y + 12, room, title_h + 2}, problem.harmless ? t::text : t::warning, Align::leading, true);
        canvas.text(problem.text, t::detail, {x + 20, y + 16 + title_h, room, text_h + 4}, problem.harmless ? t::muted : t::text, Align::leading, true);
        if (label) button("repair-" + std::to_string(i), {x + 20, y + height - 14 - t::control_height, button_width(label), t::control_height}, label, !problem.harmless,
            [problem] { repair(problem); }, true);
        y += height + 10;
    }
    return y + 8;
}
struct Entry { const char* id; std::wstring label; bool primary, enabled; std::function<void()> click; };
float draw_help(const Game& game, float x, float y, float width) {
    auto& canvas = app.canvas;
    y = draw_title(L"Get help", x, y, width);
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
        const float w = button_width(entry.label);
        if (bx > x + 20 && bx + w > x + width - 20) { bx = x + 20; by += t::control_height + 10; }
        places.push_back({bx, by, w, t::control_height});
        bx += w + 10;
    }
    panel({x, y, width, by + t::control_height + 18 - y});
    canvas.text(text, t::detail, {x + 20, y + 14, room, text_h + 4}, failed ? t::danger : t::muted, Align::leading, true);
    for (std::size_t i = 0; i < places.size(); ++i) button(entries[i].id, places[i], entries[i].label, entries[i].primary, entries[i].click, true, entries[i].enabled);
    return by + t::control_height + 36;
}
float draw_restore(float x, float y, float width) {
    const bool sure = just_pressed("restore", 5000);
    const std::wstring label = sure ? L"Press again to restore" : just_pressed("restore-done") ? L"Done" : L"Restore all defaults";
    const std::wstring text = sure ? L"Every Cheeky setting of this game goes back to its default." : L"Every page of this game, not only one.";
    y = draw_title(L"Start over", x, y, width);
    const float w = button_width(label), room = width - w - 56, text_h = app.canvas.measure_height(text, t::detail, room), height = std::max(62.F, text_h + 28);
    panel({x, y, width, height});
    app.canvas.text(text, t::detail, {x + 20, y + (height - text_h) / 2, room, text_h + 4}, sure ? t::warning : t::muted, Align::leading, true);
    button("restore", {x + width - w - 18, y + (height - t::control_height) / 2, w, t::control_height}, label, sure, [sure] {
        if (!sure) { note_press("restore"); return; }
        for (const auto* group : {"defaults_sr", "defaults_fg", "defaults_nr", "defaults_gaze", "defaults_overlay"}) send(group);
        note_press("restore-done");
    }, true);
    return y + height + 18;
}

// The numbers of the headset overlay's Full card.
float draw_dashboard(const Game& game, float x, float y, float width) {
    namespace card = cheeky::performance_card;
    using card::RunState;
    auto& canvas = app.canvas;
    y = draw_title(L"Live performance", x, y, width);
    if (!app.status.performance) {
        const std::wstring text = app.status.reachable ? L"Waiting for the game's first numbers. They come once it draws in the headset."
            : game.pid ? L"The game is running, but Cheeky in it is not answering yet." : L"Start the game to see its frame rate, GPU load and memory here.";
        const float text_h = canvas.measure_height(text, t::detail, width - 40);
        panel({x, y, width, text_h + 30});
        canvas.text(text, t::detail, {x + 20, y + 14, width - 40, text_h + 4}, t::muted, Align::leading, true);
        return y + text_h + 48;
    }
    const auto& n = *app.status.performance;
    const auto& load = n.load;
    const float pad = 20, room = width - 2 * pad, left = x + pad;
    const auto ms = [](double value) { return value > 0 ? format(L"%.1f ms", value) : std::wstring{}; };
    const auto gb = [](std::uint64_t bytes) { return bytes / 1073741824.0; };
    const auto heat = [](double percent) { return percent >= 95 ? t::danger : percent >= 85 ? t::accent : t::text; };
    const bool behind = n.budget_ms > 0 && n.frame_ms > n.budget_ms * 1.08, memory = load.vram_total_used && load.vram_capacity;
    const double used = memory ? 100.0 * load.vram_total_used / load.vram_capacity : 0;
    struct Stat { const wchar_t* label; std::wstring value; const wchar_t* unit; std::uint32_t color; std::wstring first, second; };
    const Stat stats[]{{L"Game", n.game_fps > 0 ? format(L"%.0f", n.game_fps) : L"--", L"fps", behind ? t::danger : t::accent, ms(n.frame_ms), {}},
        {L"Target", n.budget_ms > 0 ? format(L"%.0f", 1000 / n.budget_ms) : L"--", L"fps", t::text, ms(n.budget_ms), {}},
        {L"GPU", load.gpu_valid ? format(L"%.0f", load.gpu_busy) : L"--", L"%", heat(load.gpu_valid ? load.gpu_busy : 0), ms(card::gpu_time(n)), {}},
        {L"VRAM", memory ? format(L"%.0f", used) : L"--", L"%", heat(used), memory ? format(L"%.1f", gb(load.vram_total_used)) + format(L" of %.1f GB", gb(load.vram_capacity)) : L"",
            load.vram_used ? format(L"Game %.1f GB", gb(load.vram_used)) : L""},
        {L"CPU", load.cpu_valid ? format(L"%.0f", load.cpu_total) : L"--", L"%", t::text, ms(n.cpu_ms), load.cpu_valid ? format(L"Top core %.0f%%", load.cpu_busiest_core) : L""}};
    const float chart_y = y + 170, chart_h = 100, engines_y = chart_y + chart_h + 58;
    float passes_h = 28;
    for (const auto& pass : n.passes) passes_h = std::max(passes_h, pass.split ? 94.F : pass.focus_only ? 72.F : 28.F);
    const float passes_y = engines_y + 118, height = passes_y + 26 + passes_h + 12 - y;
    panel({x, y, width, height});
    const float each = room / std::size(stats);
    for (std::size_t i = 0; i < std::size(stats); ++i) {
        const auto& stat = stats[i];
        const float at = left + each * i + (i ? 12 : 0);
        if (i) canvas.fill({left + each * i, y + 18, 1, 102}, {t::cream, .26F});
        canvas.text(stat.label, t::section, {at, y + 16, each, 18}, t::muted);
        const float w = canvas.text(stat.value, t::number, {at, y + 38, each, 36}, stat.color);
        canvas.text(stat.unit, t::detail, {at + w + 5, y + 50, 40, 20}, t::muted);
        canvas.text(stat.first, t::detail, {at, y + 80, each, 20}, t::text);
        canvas.text(stat.second, t::detail, {at, y + 100, each, 20}, t::muted);
    }
    // What is really running, over the chart.
    canvas.text(L"Frame times", t::section, {left, chart_y - 26, room, 18}, t::text);
    float right = room;
    const auto state = [&](const std::wstring& text, bool running) {
        const float w = canvas.measure(text, t::badge);
        const auto color = running ? t::live : t::danger;
        canvas.text(text, t::badge, {left + right - w, chart_y - 26, w + 4, 18}, color);
        canvas.circle(left + right - w - 10, chart_y - 17, 3.5F, color);
        right -= w + 32;
    };
    if (n.dlss5 != Dlss5RunState::off) state(n.dlss5 == Dlss5RunState::running ? L"DLSS 5 running" : L"DLSS 5 on, not running", n.dlss5 == Dlss5RunState::running);
    if (n.frame_gen != RunState::off)
        state(n.frame_gen != RunState::running ? std::wstring(L"Frame Gen on, not running") : n.headset_fps > 0 ? format(L"Frame Gen running, %.0f fps", n.headset_fps) : L"Frame Gen running",
            n.frame_gen == RunState::running);
    const Rect chart{left, chart_y, room, chart_h};
    canvas.fill(chart, t::rail, 3);
    double highest = n.budget_ms > 0 ? n.budget_ms * 2.2 : 0;
    if (highest <= 0) for (const auto frame : n.frames) highest = std::max<double>(highest, frame * 1.3);
    const float step = room / card::shown_frames;
    const std::size_t count = std::min(n.frames.size(), card::shown_frames);
    for (std::size_t i = 0; highest > 0 && i < count; ++i) {
        const auto frame = n.frames[n.frames.size() - count + i];
        const float bar = std::min(1.F, static_cast<float>(frame / highest)) * chart_h;
        canvas.fill({left + step * (card::shown_frames - count + i), chart.bottom() - bar, std::max(1.F, step - 1), bar},
            n.budget_ms <= 0 ? t::accent : frame > n.budget_ms * card::late ? t::danger : frame > n.budget_ms * 1.08 ? t::accent : t::live);
    }
    if (n.budget_ms > 0)
        for (float at = left, line = chart.bottom() - static_cast<float>(n.budget_ms / highest) * chart_h; at < left + room; at += 14)
            canvas.fill({at, line - .5F, std::min(8.F, left + room - at), 1.5F}, t::text);
    canvas.fill({left, chart.bottom(), room, 2}, t::line);
    const auto pair = [&](float at, const wchar_t* label, const std::wstring& value, std::uint32_t color) {
        const float w = canvas.text(label, t::detail, {at, chart.bottom() + 12, room / 3, 20}, t::muted);
        canvas.text(value, t::value, {at + w + 8, chart.bottom() + 12, room / 3, 20}, color);
    };
    pair(left, L"1% low", n.low_fps > 0 ? format(L"%.0f fps", n.low_fps) : L"--", t::text);
    pair(left + room / 3, L"Late frames", n.missed >= 0 ? format(L"%.1f%%", n.missed) : L"--", n.missed >= 5 ? t::danger : t::text);
    pair(left + room * 2 / 3, L"Time per frame", n.budget_ms > 0 ? format(L"%.1f ms", n.budget_ms) : L"--", t::text);

    canvas.line(left, engines_y - 12, left + room, engines_y - 12, t::line, 1);
    canvas.text(L"GPU engines", t::section, {left, engines_y, room, 18}, t::text);
    struct Engine { const wchar_t* name; double percent; };
    const Engine engines[]{{L"3D", load.gpu_3d}, {L"Graphics", load.gpu_graphics}, {L"Compute", load.gpu_compute}, {L"Optical flow", load.gpu_flow}, {L"Video encode", load.gpu_encode}, {L"Copy", load.gpu_copy}};
    const float third = (room - 48) / 3;
    for (std::size_t i = 0; i < std::size(engines); ++i) {
        const float at = left + (third + 24) * (i % 3), top = engines_y + 24 + 38 * static_cast<float>(i / 3);
        canvas.text(engines[i].name, t::detail, {at, top, third, 20}, t::muted);
        canvas.text(load.gpu_valid ? format(L"%.0f%%", engines[i].percent) : L"--", t::value, {at, top, third, 20}, t::text, Align::trailing);
        canvas.fill({at, top + 23, third, 5}, t::rail, 2);
        if (load.gpu_valid && engines[i].percent > 0)
            canvas.fill({at, top + 23, third * static_cast<float>(std::min(engines[i].percent, 100.) / 100), 5}, engines[i].percent >= 95 ? t::accent : t::live, 2);
    }

    canvas.line(left, passes_y - 12, left + room, passes_y - 12, t::line, 1);
    canvas.text(L"GPU time per game frame", t::section, {left, passes_y, room, 18}, t::text);
    canvas.text(L"both eyes, in ms", t::detail, {left, passes_y, room, 18}, t::muted, Align::trailing);
    const std::size_t columns = std::clamp<std::size_t>(n.passes.size(), 1, 4);
    const float column = (room - 20.F * (columns - 1)) / columns;
    for (std::size_t i = 0; i < n.passes.size() && i < columns; ++i) {
        const auto& pass = n.passes[i];
        const float at = left + (column + 20) * i;
        float top = passes_y + 26;
        const auto row = [&](const std::wstring& name, const std::wstring& value, std::uint32_t color, bool part) {
            canvas.text(name, part ? t::detail : t::strong, {at + (part ? 10 : 0), top, column, 20}, part ? t::muted : t::text);
            canvas.text(value, t::value, {at, top, column, 20}, color, Align::trailing);
            top += part ? 22.F : 26.F;
        };
        row(pass.name == L"GAME RENDER" ? L"Game" : pass.name == L"FRAME GEN" ? L"Frame Gen" : pass.name, pass.total > 0 ? format(L"%.1f", pass.total) : L"--", t::accent, false);
        if (pass.total <= 0) continue;
        if (pass.focus_only) { row(L"Focus", format(L"%.1f", pass.focus), t::text, true); row(L"Periphery", L"off", t::muted, true); }
        if (!pass.split) continue;
        row(L"Focus", format(L"%.1f", pass.focus), t::text, true);
        row(L"Periphery", format(L"%.1f", pass.periphery), t::text, true);
        if (const auto rest = pass.total - pass.focus - pass.periphery; rest >= .05) row(L"Flow, setup", format(L"%.1f", rest), t::text, true);
    }
    return y + height + 18;
}
float draw_diagnostics(const Game& game, float x, float y, float width) {
    const auto& page = info(Page::diagnostics);
    y = draw_header(page, x, y, width) + 4;
    const bool side_by_side = width >= 960;
    const float right_w = side_by_side ? 372.F : width, left_w = side_by_side ? width - right_w - 24 : width;
    float left = draw_dashboard(game, x, y, left_w);
    app.tint = page.color;
    left = draw_rows(page.rows(), nullptr, page.color, x, left, left_w);
    app.jump.clear();
    const float right_x = side_by_side ? x + left_w + 24 : x;
    float right = draw_problems(right_x, side_by_side ? y : left + 8, right_w);
    right = draw_help(game, right_x, right, right_w);
    right = draw_restore(right_x, right, right_w);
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
        if (page != Page::upscaling || app.game_dlss) at = draw_section(page, right_x, at, right_w);
    return std::max(bottom, at - 10);
}
float draw_welcome(float x, float y, float width) {
    const Rect card{x, y, std::min(width, 720.F), 250};
    badge(card, t::maroon);
    if (card.w >= 660) app.canvas.logo({card.right() - 226, y + 25, 200, 200});
    app.canvas.text(L"Add your first game", t::hero, {x + 30, y + 30, card.w - 60, 40}, t::text);
    app.canvas.text(L"Choose an OpenXR game's program file. Cheeky then starts with that game, with no files in its folder. "
        L"Do not add a game that already uses Cheeky's dxgi.dll, the ReShade add-on or the UEVR plugin.",
        t::body, {x + 30, y + 80, std::min(card.w - 60, 400.F), 100}, t::text, Align::leading, true);
    badge_finish(card);
    button("first", {x + 30, y + 190, 150, t::control_height + 4}, L"Add a game...", true, add_game, true);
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
            if (over(r) && list.contains(app.x, app.y)) canvas.fill(r, t::surface);
            canvas.fill({0, r.y, 4, r.h}, game.pid ? t::live : game.enabled ? t::accent : t::switch_off);
            if (!next_chosen) canvas.fill({16, r.bottom() - 1, r.w - 28, 1}, t::line);
        }
        const bool active = chosen || game.enabled || game.pid;
        const auto& icon = app.details[game.executable].icon;
        if (icon) draw_icon(icon, {16, r.y + 9, 36, 36}, active ? 1 : .5F);
        else canvas.text(short_code(game.name), t::rail_code, {16, r.y + 14, r.w - 20, 28}, active ? t::text : t::muted);
        canvas.text(game.name, t::rail_name, {16, r.y + 48, r.w - 26, 28}, chosen ? t::cream : t::muted, Align::leading, true);
        if (game.pid) canvas.circle(r.w - 17, r.y + 20, 4.5F, chosen ? t::text : t::live);
        Rect visible = r;
        visible.y = std::max(r.y, list.y);
        visible.h = std::min(r.bottom(), list.bottom()) - visible.y;
        add_hit({visible, "game-" + std::to_string(i), [name = game.executable] { select_game(name); }}, 0);
    }
    canvas.pop_clip();
    button("add", {12, height - 50, t::rail_width - 24, t::control_height + 4}, L"+  Add game", false, add_game);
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
    for (const auto& listed : pages) names += canvas.measure(info(listed.page).name, t::tab);
    const float tabs_room = bar.w - 48 - (launch_label.empty() ? 0 : canvas.measure(launch_label, t::launch) + 72), count = static_cast<float>(std::size(pages));
    const bool marks = names + count * (19 + 14) <= tabs_room;
    const float before = marks ? 19.F : 0.F, between = std::clamp((tabs_room - names) / count - before, 10.F, 24.F);
    float x = bar.x + 28;
    for (const auto& listed : pages) {
        const auto& page = info(listed.page);
        const float w = canvas.measure(page.name, t::tab) + before;
        const Rect r{x - between / 3, 14, w + between * 2 / 3, 38};
        const bool chosen = app.page == page.page;
        if (marks) mark(page.page, x + 6, r.y + r.h / 2, 11, page.color, t::background);
        canvas.text(page.name, t::tab, {x + before, r.y, w, r.h}, chosen || over(r) ? t::text : t::muted);
        if (chosen) canvas.fill({x, t::topbar_height - 4, w, 4}, page.color);
        add_hit({r, "tab-" + std::to_string(static_cast<int>(page.page)), [to = page.page] { go(to); }});
        x += w + between;
    }
    float right = bar.right() - 20;
    if (!game->pid) {
        const auto& label = launch_label;
        const float w = canvas.measure(label, t::launch) + (busy ? 36.F : 58.F);
        const Rect r{right - w, 12, w, 42};
        canvas.fill(r, busy ? t::raised : over(r) ? t::accent_hover : t::accent, t::radius);
        if (!busy) { canvas.wear(r, .2F, t::navy); canvas.stroke(r.inset(3, 3), {t::navy, .55F}, 1, t::radius - 2); }
        const auto ink = busy ? t::muted : t::on_accent;
        if (!busy) canvas.polygon({D2D1::Point2F(r.x + 19, r.y + 14.5F), D2D1::Point2F(r.x + 30, r.y + 21), D2D1::Point2F(r.x + 19, r.y + 27.5F)}, ink);
        canvas.text(label, t::launch, {r.x + (busy ? 18.F : 39.F), r.y, w, r.h}, ink);
        add_hit({r, "launch", [name = game->executable] { launch_game(name); }}, t::radius);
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
void draw_failure(float x, float bottom, float width) {
    if (!app.failed || app.message.empty()) return;
    const auto text = wide(app.message);
    const float height = app.canvas.measure_height(text, t::detail, width - 40) + 20;
    const Rect box{x, bottom - height, width, height};
    app.canvas.fill(box, t::raised, t::radius);
    app.canvas.stroke(box, t::danger, 1, t::radius);
    app.canvas.text(text, t::detail, {x + 20, box.y + 10, width - 40, height}, t::danger, Align::leading, true);
}
Rect popup_area() {
    const float height = app.popup.options.size() * 32.F + 12, below = app.popup.anchor.bottom() + 4;
    return {app.popup.anchor.x, std::max(8.F, std::min(below, app.canvas.height() - 8 - height)), app.popup.anchor.w, height};
}
int popup_item(float x, float y) {
    const auto r = popup_area();
    return r.contains(x, y) ? std::clamp(static_cast<int>((y - r.y - 6) / 32), 0, static_cast<int>(app.popup.options.size()) - 1) : -1;
}
void draw_popup() {
    if (!app.popup.row) return;
    const auto r = popup_area();
    app.canvas.fill({r.x - 1, r.y + 3, r.w + 2, r.h}, {0x000000, .45F}, t::radius);
    app.canvas.fill(r, t::raised, t::radius);
    app.canvas.stroke(r, t::border, 1, t::radius);
    for (std::size_t i = 0; i < app.popup.options.size(); ++i) {
        const auto& option = app.popup.options[i];
        const Rect item{r.x + 6, r.y + 6 + 32 * i, r.w - 12, 32};
        if (static_cast<int>(i) == app.popup.hover) app.canvas.fill(item, t::raised_hover, 4);
        const bool chosen = option.value == row_value(*app.popup.row, app.shown);
        app.canvas.text(option.label, t::value, {item.x + 10, item.y, item.w - 20, item.h}, chosen ? app.tint : t::text);
    }
}
void draw() {
    app.hits.clear();
    update_shown();
    app.tint = app.page == Page::overview ? t::accent : info(app.page).color;
    if (!app.canvas.begin()) return;
    const float width = app.canvas.width(), height = app.canvas.height();
    app.canvas.fill({0, 0, width, height}, t::background);
    app.canvas.wear({0, 0, width, height}, .09F, t::cream);
    const Rect view{t::rail_width, t::topbar_height, width - t::rail_width, height - t::topbar_height};
    const float column = std::min(view.w - 56, 1240.F), preview_w = column >= 860 && app.loaded && app.page != Page::overview && app.page != Page::diagnostics ? 300.F : 0.F,
        page_width = preview_w > 0 ? column - preview_w - 24 : std::min(column, 820.F), x = view.x + 28, top = view.y + 24 - app.scroll;
    app.canvas.push_clip(view);
    float bottom = top;
    const auto* selected = current_game();
    if (!selected) bottom = draw_welcome(x, top, column);
    else if (!app.loaded) {} // The first read takes a moment; a failure is shown below.
    else if (app.page == Page::overview) bottom = draw_overview(*selected, x, top, column);
    else if (app.page == Page::diagnostics) bottom = draw_diagnostics(*selected, x, top, column);
    else {
        const auto& page = info(app.page);
        bottom = draw_header(page, x, top, page_width);
        if (app.page == Page::dlss5) bottom = draw_nr_card(x, bottom, page_width);
        const auto* beside = view_toggle(page);
        // Stays while the rows scroll.
        if (preview_w <= 0 || !draw_preview(app.page, x + page_width + 24, view.y + 24, preview_w, view.h - 40, beside)) beside = nullptr;
        bottom = draw_rows(page.rows(), beside, page.color, x, bottom, page_width);
        bottom = draw_reset(page, x, bottom, page_width);
        app.jump.clear();
    }
    app.scroll_max = std::max(0.F, bottom + app.scroll + 24 - view.bottom());
    if (app.scroll > app.scroll_max) { app.scroll = app.scroll_max; redraw(); }
    draw_failure(x, view.bottom() - 16, page_width);
    if (app.scroll_max > 0) {
        const float thumb = std::max(36.F, view.h * view.h / (view.h + app.scroll_max));
        app.canvas.fill({view.right() - 8, view.y + (view.h - thumb) * app.scroll / app.scroll_max, 4, thumb}, t::switch_off, 2);
    }
    app.canvas.pop_clip();
    draw_topbar(width);
    draw_rail(height);
    draw_popup();
    app.canvas.end();
}

const Hit* hit_at(float x, float y) {
    const bool in_view = x >= t::rail_width && y >= t::topbar_height;
    for (auto hit = app.hits.rbegin(); hit != app.hits.rend(); ++hit)
        if (hit->area.contains(x, y) && (!hit->scrolls || in_view) && (hit->click || hit->drag)) return &*hit;
    return nullptr;
}
const Hit* focused_hit() {
    for (const auto& hit : app.hits) if (!hit.id.empty() && hit.id == app.focus) return &hit;
    return nullptr;
}
void choose_popup(int item) {
    const auto popup = std::move(app.popup);
    app.popup = {};
    if (popup.row && item >= 0) set_row(*popup.row, popup.options[item].value);
    redraw();
}
void press(float x, float y) {
    app.keyboard = false;
    redraw();
    if (app.popup.row) { choose_popup(popup_item(x, y)); return; }
    const auto* found = hit_at(x, y);
    if (!found) return;
    const Hit hit = *found; // Acting on it can open a dialog, which redraws and replaces the list.
    app.focus = hit.id;
    if (!hit.drag) { hit.click(); return; }
    app.dragging = hit.id;
    SetCapture(app.window);
    hit.drag(x);
}
void move_focus(int direction) {
    std::vector<const Hit*> stops;
    for (const auto& hit : app.hits) if (!hit.id.empty()) stops.push_back(&hit);
    if (stops.empty()) return;
    const auto count = static_cast<std::ptrdiff_t>(stops.size());
    const auto at = std::find_if(stops.begin(), stops.end(), [](const Hit* hit) { return hit->id == app.focus; });
    const auto& target = *stops[at == stops.end() ? (direction > 0 ? 0 : count - 1) : (at - stops.begin() + direction + count) % count];
    app.focus = target.id; app.keyboard = true;
    if (target.scrolls) { // Bring it into view.
        const float top = t::topbar_height + 20, bottom = app.canvas.height() - 20;
        if (target.area.y < top) app.scroll -= top - target.area.y;
        else if (target.area.bottom() > bottom) app.scroll += target.area.bottom() - bottom;
        app.scroll = std::clamp(app.scroll, 0.F, app.scroll_max);
    }
    redraw();
}
bool popup_key(WPARAM key) {
    const int last = static_cast<int>(app.popup.options.size()) - 1;
    switch (key) {
    case VK_ESCAPE: choose_popup(-1); return true;
    case VK_RETURN: case VK_SPACE: choose_popup(app.popup.hover); return true;
    case VK_DOWN: app.popup.hover = std::min(last, app.popup.hover + 1); redraw(); return true;
    case VK_UP: app.popup.hover = std::max(0, app.popup.hover - 1); redraw(); return true;
    default: return false;
    }
}
bool key_down(WPARAM key) {
    if (app.popup.row) return popup_key(key);
    const auto* found = focused_hit();
    const Hit hit = found ? *found : Hit{};
    switch (key) {
    case VK_TAB: move_focus(GetKeyState(VK_SHIFT) < 0 ? -1 : 1); return true;
    case VK_LEFT: case VK_RIGHT: app.keyboard = true; if (hit.adjust) hit.adjust(key == VK_LEFT ? -1 : 1); redraw(); return true;
    case VK_RETURN: case VK_SPACE: app.keyboard = true; if (hit.click) hit.click(); redraw(); return true;
    case VK_PRIOR: case VK_NEXT: case VK_HOME: case VK_END: {
        const float page = app.canvas.height() - t::topbar_height - 60;
        app.scroll = key == VK_HOME ? 0 : key == VK_END ? app.scroll_max : std::clamp(app.scroll + (key == VK_NEXT ? page : -page), 0.F, app.scroll_max);
        redraw();
        return true;
    }
    default: return false;
    }
}
void receive_update() {
    Update update;
    if (!app.worker->take(update)) return;
    app.games = std::move(update.games);
    for (const auto& game : app.games) if (game.pid && game.executable == app.launching) app.launching.clear();
    redraw();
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
    if (!app.status.reachable) app.rates.clear();
    else if (const auto now = GetTickCount64(); app.status.game_fps > 0 && now - app.last_rate >= 900) {
        app.rates.emplace_back(static_cast<float>(app.status.game_fps), static_cast<float>(app.status.headset_fps));
        if (app.rates.size() > 60) app.rates.pop_front();
        app.last_rate = now;
    }
    // Values read before the latest edit, or under a moving slider, are old.
    if (update.edits < app.last_edit || !app.dragging.empty()) return;
    if (!update.values.empty()) { app.values = std::move(update.values); app.loaded = true; }
    app.failed = update.failed;
    app.message = std::move(update.message);
    check_setup();
}

LRESULT CALLBACK window_procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    const auto position = [&] { app.x = GET_X_LPARAM(lparam) / app.canvas.scale(); app.y = GET_Y_LPARAM(lparam) / app.canvas.scale(); };
    switch (message) {
    case WM_PAINT: { PAINTSTRUCT paint{}; BeginPaint(window, &paint); draw(); EndPaint(window, &paint); return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: app.popup = {}; app.canvas.resize(); redraw(); return 0;
    case WM_DPICHANGED: {
        const auto& r = *reinterpret_cast<const RECT*>(lparam);
        app.canvas.set_dpi(HIWORD(wparam));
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
        if (app.popup.row) app.popup.hover = popup_item(app.x, app.y);
        else if (!app.dragging.empty()) if (const auto* hit = focused_hit(); hit && hit->drag) { const auto drag = hit->drag; drag(app.x); }
        redraw();
        return 0;
    }
    case WM_MOUSELEAVE: app.pointer_inside = false; redraw(); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: position(); press(app.x, app.y); return 0;
    case WM_LBUTTONUP: if (!app.dragging.empty()) ReleaseCapture(); return 0;
    case WM_CAPTURECHANGED: app.dragging.clear(); redraw(); return 0;
    case WM_MOUSEWHEEL: {
        app.popup = {};
        const float by = GET_WHEEL_DELTA_WPARAM(wparam) * .8F;
        if (app.x < t::rail_width) app.rail_scroll = std::clamp(app.rail_scroll - by, 0.F, app.rail_scroll_max);
        else app.scroll = std::clamp(app.scroll - by, 0.F, app.scroll_max);
        redraw();
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lparam) != HTCLIENT) break;
        SetCursor(LoadCursorW(nullptr, app.popup.row || hit_at(app.x, app.y) ? IDC_HAND : IDC_ARROW));
        return TRUE;
    case WM_KEYDOWN: if (key_down(wparam)) return 0; break;
    case WM_KILLFOCUS: app.popup = {}; redraw(); return 0;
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
    if (!app.window || !app.canvas.initialize(app.window)) {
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
