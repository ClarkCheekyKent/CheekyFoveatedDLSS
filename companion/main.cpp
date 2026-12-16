// Cheeky Companion: turns Cheeky on for OpenXR games and changes its settings
// from the desktop, live while a game runs. The layout follows Sim-QVFR's
// launcher by Williem3; see THIRD-PARTY.txt.
#include "resources.h"
#include "ui/canvas.hpp"
#include "worker.hpp"
#include "launch.hpp"
#include "../shared/version.h"
#include <cmath>
#include <commdlg.h>
#include <dwmapi.h>
#include <functional>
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
constexpr UINT worker_message = WM_APP + 1, install_message = WM_APP + 2, show_message = WM_APP + 3;

enum class Page { overview, upscaling, frame_gen, dlss5, headset };
struct PageInfo { Page page; const wchar_t* name; std::uint32_t color; const std::vector<Row>& (*rows)(); };
const PageInfo pages[]{{Page::overview, L"Overview", t::accent, nullptr}, {Page::upscaling, L"Upscaling", t::upscaling, rows::upscaling},
    {Page::frame_gen, L"Frame Gen", t::frame_gen, rows::frame_gen}, {Page::dlss5, L"DLSS 5", t::dlss5, rows::dlss5},
    {Page::headset, L"Headset", t::headset, rows::headset}};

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
    Rect anchor;
    int hover{-1};
};

struct App {
    HWND window{};
    Canvas canvas;
    std::unique_ptr<Worker> worker;
    std::vector<Game> games;
    std::wstring selected;
    Status status;
    Values values;
    std::string message;
    bool failed{}, nr_installed{}, loaded{}, installing{};
    std::uint64_t last_edit{};
    Page page{Page::overview};
    float scroll{}, scroll_max{}, rail_scroll{}, rail_scroll_max{};
    std::vector<Hit> hits;
    std::string focus, dragging;
    bool keyboard{}, pointer_inside{};
    float x{}, y{};
    Popup popup;
} app;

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
void go(Page page) { app.page = page; app.scroll = 0; app.popup = {}; redraw(); }
void select_game(const std::wstring& executable) {
    if (app.selected == executable) return;
    app.selected = executable;
    app.loaded = app.failed = false;
    app.values.clear(); app.status = {}; app.popup = {}; app.scroll = 0;
    app.worker->select(executable);
    redraw();
}
void set_value(const char* key, double value) {
    if (!app.loaded || value_of(app.values, key) == value) return;
    app.values[key] = value;
    char text[32]{};
    sprintf_s(text, "%.5g", value);
    app.last_edit = app.worker->edit(app.selected, key, text);
    redraw();
}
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
void add_game() {
    const auto path = choose_file(L"Choose the game's program", L"Programs (*.exe)\0*.exe\0");
    if (path.empty()) return;
    const auto name = lower(path.filename().wstring());
    if (const auto other = other_cheeky(path); !other.empty()) {
        MessageBoxW(app.window, (L"This game already loads Cheeky another way:\n" + other.wstring() +
            L"\n\nRemove that installation first, or keep using its F8 menu instead of this app.").c_str(), L"Cheeky Companion", MB_ICONINFORMATION);
        return;
    }
    if (!set_opted_in(name, true)) { fail("Could not add this program"); return; }
    remember_path(path);
    const auto listed = std::find_if(app.games.begin(), app.games.end(), [&](const Game& game) { return game.executable == name; });
    if (listed == app.games.end()) app.games.push_back({name, display_name(name), true, 0});
    else listed->enabled = true;
    select_game(name);
    app.worker->refresh();
}
void open_folder(const std::filesystem::path& folder) {
    std::error_code ignored;
    std::filesystem::create_directories(folder, ignored);
    ShellExecuteW(app.window, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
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
    const auto source = choose_file(L"Locate nvngx_dlssnr.dll", L"DLSS 5 runtime (nvngx_dlssnr.dll)\0nvngx_dlssnr.dll\0DLL files (*.dll)\0*.dll\0", nr_file);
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
void button(const std::string& id, const Rect& r, const std::wstring& label, bool primary, std::function<void()> click, bool scrolls = false) {
    const bool hot = over(r);
    app.canvas.fill(r, primary ? (hot ? t::accent_hover : t::accent) : (hot ? t::raised_hover : t::raised), t::control_radius);
    app.canvas.text(label, t::strong, r, primary ? t::on_accent : t::text, Align::center);
    add_hit({r, id, std::move(click), {}, {}, scrolls});
}
void switch_control(const std::string& id, float right, float middle, bool on, const Rect& area, std::function<void()> click) {
    const Rect track{right - t::switch_width, middle - t::switch_height / 2, t::switch_width, t::switch_height};
    app.canvas.fill(track, on ? t::accent : t::switch_off, t::switch_height / 2);
    app.canvas.circle(on ? track.right() - 12 : track.x + 12, middle, 8.5F, on ? t::on_accent : t::knob);
    if (has_focus(id)) focus_ring(track, t::switch_height / 2);
    app.hits.push_back({area, id, std::move(click), {}, {}, true});
}
void chevron(float x, float y, std::uint32_t color, bool down) {
    if (down) { app.canvas.line(x - 4, y - 2, x, y + 2, color, 1.6F); app.canvas.line(x, y + 2, x + 4, y - 2, color, 1.6F); }
    else { app.canvas.line(x - 2, y - 4.5F, x + 2.5F, y, color, 1.8F); app.canvas.line(x + 2.5F, y, x - 2, y + 4.5F, color, 1.8F); }
}

void step_choice(const Row& row, int direction) {
    const auto count = static_cast<std::ptrdiff_t>(row.options.size());
    for (std::ptrdiff_t i = 0; i < count; ++i) {
        if (row.options[i].value != value_of(app.values, row.key)) continue;
        if (i + direction >= 0 && i + direction < count) set_value(row.key, row.options[i + direction].value);
        return;
    }
}
// Few short options are shown side by side, others in a list. 0: a list.
float segment_width(const Row& row) {
    if (row.options.size() > 4) return 0;
    float width{};
    for (const auto& option : row.options) width = std::max(width, app.canvas.measure(option.label, t::value) + 24);
    return width * row.options.size() <= 330 ? width : 0;
}
void draw_choice(const Row& row, float right, float middle) {
    const double value = value_of(app.values, row.key);
    if (const float each = segment_width(row); each > 0) {
        const float width = each * row.options.size();
        const Rect track{right - width, middle - t::control_height / 2, width, t::control_height};
        app.canvas.fill(track, t::raised, t::control_radius);
        // The keyboard stops here once; the pointer reaches the parts, added later.
        add_hit({track, row.key, {}, {}, [&row](int d) { step_choice(row, d); }, true});
        for (std::size_t i = 0; i < row.options.size(); ++i) {
            const Rect part{track.x + each * i, track.y, each, track.h};
            const bool chosen = row.options[i].value == value;
            if (chosen) app.canvas.fill(part.inset(3, 3), t::accent, t::control_radius - 2);
            else if (over(part)) app.canvas.fill(part.inset(3, 3), t::raised_hover, t::control_radius - 2);
            app.canvas.text(row.options[i].label, t::value, part, chosen ? t::on_accent : t::text, Align::center);
            app.hits.push_back({part, {}, [&row, i] { app.focus = row.key; set_value(row.key, row.options[i].value); }, {}, {}, true});
        }
        return;
    }
    const Rect box{right - 280, middle - t::control_height / 2, 280, t::control_height};
    app.canvas.fill(box, over(box) ? t::raised_hover : t::raised, t::control_radius);
    app.canvas.text(option_text(row.options, value), t::value, {box.x + 12, box.y, box.w - 40, box.h}, t::text);
    chevron(box.right() - 17, middle, t::muted, true);
    add_hit({box, row.key, [&row, box] { app.popup = {&row, box, -1}; redraw(); }, {}, [&row](int d) { step_choice(row, d); }, true});
}
void draw_slider(const Row& row, float right, float middle) {
    const double value = value_of(app.values, row.key);
    const Rect track{right - 280, middle - 2, 206, 4};
    const float share = std::clamp(static_cast<float>(value - row.low) / (row.high - row.low), 0.F, 1.F), knob = track.x + track.w * share;
    const Rect area{track.x - 10, middle - 17, track.w + 20, 34};
    const auto to_step = [&row](double v) { return std::clamp<double>(std::round(v / row.step) * row.step, row.low, row.high); };
    // Offsets grow from zero, everything else from the left.
    const float origin = row.low < 0 ? track.x + track.w * -row.low / (row.high - row.low) : track.x;
    app.canvas.fill(track, t::switch_off, 2);
    app.canvas.fill({std::min(origin, knob), track.y, std::abs(knob - origin), track.h}, t::accent, 2);
    app.canvas.circle(knob, middle, app.dragging == row.key || over(area) ? 9.F : 8.F, t::accent);
    app.canvas.circle(knob, middle, 3, t::on_accent);
    app.canvas.text(slider_text(row, value), t::value, {right - 62, middle - 12, 62, 24}, t::text, Align::trailing);
    add_hit({area, row.key, {},
        [&row, track, to_step](float x) { set_value(row.key, to_step(row.low + (row.high - row.low) * std::clamp((x - track.x) / track.w, 0.F, 1.F))); },
        [&row, to_step](int d) { set_value(row.key, to_step(value_of(app.values, row.key) + d * row.step)); }, true});
}

// ---- Pages ----
float draw_rows(const std::vector<Row>& rows, std::uint32_t color, float x, float y, float width) {
    constexpr float pad = 20;
    const auto text_room = [&](const Row& row) {
        return width - pad * 2 - (row.kind == RowKind::note ? 0 : row.kind == RowKind::toggle ? t::switch_width + 24 : 354);
    };
    for (std::size_t i = 0; i < rows.size();) {
        const Row* heading = rows[i].kind == RowKind::heading ? &rows[i++] : nullptr;
        // Rows up to the next heading share one card, so measure them first.
        struct Placed { const Row* row; float height; };
        std::vector<Placed> placed;
        float total{};
        for (; i < rows.size() && rows[i].kind != RowKind::heading; ++i) {
            const auto& row = rows[i];
            if (row.visible && !row.visible(app.values)) continue;
            const float height = row.kind == RowKind::note ? app.canvas.measure_height(row.label, t::detail, text_room(row)) + 24
                : *row.help ? app.canvas.measure_height(row.help, t::detail, text_room(row)) + 46 : 54;
            placed.push_back({&row, height});
            total += height;
        }
        if (placed.empty()) continue;
        if (heading) {
            app.canvas.circle(x + 5, y + 18, 4, color);
            app.canvas.text(heading->label, t::section, {x + 18, y + 8, width, 20}, t::muted);
            y += 36;
        }
        app.canvas.fill({x, y, width, total}, t::surface, t::radius);
        for (const auto& [placed_row, height] : placed) {
            const auto& row = *placed_row;
            const float middle = y + height / 2, right = x + width - pad, room = text_room(row);
            if (&row != placed.front().row) app.canvas.line(x + pad, y, right, y, t::line, 1);
            if (row.kind == RowKind::note) app.canvas.text(row.label, t::detail, {x + pad, y + 12, room, height}, t::muted, Align::leading, true);
            else {
                app.canvas.text(row.label, t::strong, {x + pad, *row.help ? y + 10 : middle - 12, room, 24}, t::text);
                app.canvas.text(row.help, t::detail, {x + pad, y + 34, room, height - 34}, t::muted, Align::leading, true);
                if (row.kind == RowKind::toggle)
                    switch_control(row.key, right, middle, is_on(app.values, row.key), {x, y, width, height}, [&row] { set_value(row.key, !is_on(app.values, row.key)); });
                else if (row.kind == RowKind::slider) draw_slider(row, right, middle);
                else draw_choice(row, right, middle);
            }
            y += height;
        }
        y += 14;
    }
    return y;
}
float draw_nr_card(float x, float y, float width) {
    const std::wstring label = app.installing ? L"Installing..." : app.nr_installed ? L"Replace..." : L"Locate nvngx_dlssnr.dll...";
    const float button_w = button_width(label), room = width - button_w - 60;
    const std::wstring help = app.nr_installed ? L"Every OpenXR game you turn on can use it." : L"Choose your copy of NVIDIA's file. Cheeky copies it to its own folder for every OpenXR game.";
    const float height = std::max(76.F, app.canvas.measure_height(help, t::detail, room) + 54);
    app.canvas.fill({x, y, width, height}, app.nr_installed ? t::live_surface : t::warning_surface, t::radius);
    app.canvas.text(app.nr_installed ? L"DLSS 5 file installed" : L"DLSS 5 file not installed", t::strong, {x + 20, y + 14, room, 22}, app.nr_installed ? t::live : t::warning);
    app.canvas.text(help, t::detail, {x + 20, y + 38, room, height}, t::text, Align::leading, true);
    button("nr-locate", {x + width - button_w - 20, y + (height - t::control_height) / 2, button_w, t::control_height}, label, !app.nr_installed, locate_nr, true);
    return y + height + 14;
}

struct Summary { Page page; bool on; std::wstring state, first, second; };
std::vector<Summary> summaries() {
    const auto& v = app.values;
    const bool sr = is_on(v, "Enabled"), fg = is_on(v, "FgEnabled"), nr = is_on(v, "NrEnabled"), gaze = value_of(v, "CenterMode") != 0;
    const auto on_off = [](bool on) { return std::wstring(on ? L"On" : L"Off"); };
    // A running game says what it is really doing.
    const auto state = [&](bool on, const std::string& live) { return on && app.status.reachable && !live.empty() ? wide(live) : on_off(on); };
    return {
        {Page::upscaling, sr, on_off(sr), L"Focus area " + percent(value_of(v, "Width")) + L" x " + percent(value_of(v, "Height")),
            is_on(v, "PeripheralDlaa") ? L"Periphery at " + percent(value_of(v, "PeripheralDlaaScale")) : L"Peripheral DLSS off"},
        {Page::frame_gen, fg, state(fg, app.status.frame_gen),
            is_on(v, "FgAutoMultiplier") ? L"Automatic, 2x to 4x" : option_text(choices::multiplier, value_of(v, "FgMultiplier")) + L" multiplier",
            option_text(choices::fg_center, value_of(v, "FgCenterMethod"))},
        {Page::dlss5, nr, state(nr, app.status.dlss5), option_text(choices::nr_location, value_of(v, "NrProcessingOrder")),
            option_text(choices::nr_style, value_of(v, "NrStyle")) + L" style, " + percent(value_of(v, "NrIntensity"))},
        {Page::headset, gaze, option_text(choices::center_mode, value_of(v, "CenterMode")),
            gaze ? L"Smoothing " + format(L"%.0f ms", value_of(v, "GazeSmoothingMs")) : L"The focus area stays in place",
            is_on(v, "AutoStereoAlignment") ? L"Automatic stereo alignment" : L"Manual stereo alignment"},
    };
}
float draw_overview(const Game& game, float x, float y, float width) {
    const bool side_by_side = width >= 760;
    constexpr float gap = 20;
    const float left = side_by_side ? 300 : width;
    // The game: its switch, its frame rate and where its settings are.
    const auto& title = app.canvas.measure(game.name, t::title) > left - 48 ? t::title_small : t::title;
    const float name_height = app.canvas.measure_height(game.name, title, left - 48), hero = 84 + name_height;
    const std::wstring help = game.pid ? (game.enabled ? L"Running now with Cheeky." : L"Running now. Cheeky stays off from the next start.")
        : game.enabled ? L"Cheeky starts with this OpenXR game." : L"Turn on to start Cheeky with this OpenXR game.";
    const float switch_height = 64 + app.canvas.measure_height(help, t::detail, left - 120), total = hero + switch_height + 96 + 70;
    app.canvas.fill({x, y, left, total}, t::surface, t::radius);
    app.canvas.fill({x, y, left, hero}, t::accent, t::radius);
    app.canvas.fill({x, y + hero - t::radius, left, t::radius}, t::accent);
    app.canvas.text(L"Selected game", t::section, {x + 24, y + 22, left - 48, 16}, t::on_accent);
    app.canvas.text(game.name, title, {x + 24, y + 42, left - 48, name_height}, t::on_accent, Align::leading, true);
    app.canvas.text(game.executable, t::detail, {x + 24, y + 44 + name_height, left - 48, 20}, t::on_accent);
    float at = y + hero;
    app.canvas.text(L"Start Cheeky in this game", t::strong, {x + 24, at + 18, left - 100, 24}, t::text);
    app.canvas.text(help, t::detail, {x + 24, at + 43, left - 120, switch_height}, t::muted, Align::leading, true);
    switch_control("enable", x + left - 24, at + switch_height / 2, game.enabled, {x, at, left, switch_height}, [game] { toggle_game(game); });
    at += switch_height;
    app.canvas.line(x + 24, at, x + left - 24, at, t::line, 1);
    const auto stat = [&](float sx, const wchar_t* label, double fps) {
        app.canvas.text(label, t::detail, {sx, at + 18, left / 2, 18}, t::muted);
        app.canvas.text(fps > 0 ? format(L"%.0f", fps) : L"\x2013", t::number, {sx, at + 40, left / 2 - 30, 36}, fps > 0 ? t::text : t::disabled);
    };
    stat(x + 24, L"Game FPS", app.status.game_fps);
    stat(x + left / 2 + 6, L"Headset FPS", app.status.headset_fps);
    at += 96;
    button("folder", {x + 24, at + 8, left - 48, t::control_height}, L"Open settings folder", false, [game] { open_folder(config_directory(game.executable)); }, true);

    // One card per page, with what it is set to.
    const float cards_x = side_by_side ? x + left + gap : x, cards_w = side_by_side ? width - left - gap : width;
    float cards_y = side_by_side ? y : y + total + gap;
    if (!app.nr_installed) cards_y = draw_nr_card(cards_x, cards_y, cards_w) + gap - 14;
    const float card_w = (cards_w - gap) / 2;
    constexpr float card_h = 146;
    const auto all = summaries();
    for (std::size_t i = 0; i < all.size(); ++i) {
        const auto& card = all[i];
        const auto& page = pages[static_cast<int>(card.page)];
        const Rect r{cards_x + (card_w + gap) * (i % 2), cards_y + (card_h + gap) * (i / 2), card_w, card_h};
        const bool hot = over(r);
        app.canvas.fill(r, hot ? t::raised : t::surface, t::radius);
        app.canvas.fill({r.x + 20, r.y + 20, 22, 4}, page.color, 2);
        app.canvas.text(page.name, t::heading, {r.x + 20, r.y + 30, r.w - 60, 24}, t::text);
        chevron(r.right() - 24, r.y + 42, hot ? t::text : t::muted, false);
        app.canvas.text(card.state, t::strong, {r.x + 20, r.y + 58, r.w - 40, 22}, card.on ? page.color : t::muted);
        app.canvas.text(card.first, t::detail, {r.x + 20, r.y + 86, r.w - 40, 18}, t::muted);
        app.canvas.text(card.second, t::detail, {r.x + 20, r.y + 106, r.w - 40, 18}, t::muted);
        add_hit({r, "card-" + std::to_string(i), [to = card.page] { go(to); }, {}, {}, true}, t::radius);
    }
    return std::max(side_by_side ? y + total : 0.F, cards_y + (card_h + gap) * 2 - gap);
}
float draw_welcome(float x, float y, float width) {
    app.canvas.text(L"Add your first game", t::title, {x, y + 40, width, 40}, t::text);
    app.canvas.text(L"Choose an OpenXR game's program file. Cheeky then starts with that game, with no files in its folder. "
        L"Do not add a game that already uses Cheeky's dxgi.dll, the ReShade add-on or the UEVR plugin.",
        t::body, {x, y + 88, std::min(width, 560.F), 100}, t::muted, Align::leading, true);
    button("first", {x, y + 170, 150, t::control_height + 4}, L"Add a game...", true, add_game, true);
    return y + 220;
}

// ---- Window ----
void draw_rail(float height) {
    app.canvas.fill({0, 0, t::rail_width, height}, t::rail);
    app.canvas.text(L"Cheeky", t::brand, {24, 18, 180, 30}, t::accent);
    app.canvas.text(L"Companion " + wide(CHEEKY_VERSION), t::detail, {24, 47, 190, 18}, t::muted);
    app.canvas.text(L"Games", t::section, {24, 92, 180, 16}, t::muted);
    const Rect list{0, 116, t::rail_width, height - 116 - 70};
    constexpr float row = 58;
    app.rail_scroll_max = std::max(0.F, row * app.games.size() - list.h);
    app.rail_scroll = std::clamp(app.rail_scroll, 0.F, app.rail_scroll_max);
    app.canvas.push_clip(list);
    for (std::size_t i = 0; i < app.games.size(); ++i) {
        const auto& game = app.games[i];
        const Rect r{12, list.y + row * i - app.rail_scroll, t::rail_width - 24, row - 4};
        if (r.bottom() < list.y || r.y > list.bottom()) continue;
        const bool chosen = game.executable == app.selected;
        if (chosen) app.canvas.fill(r, t::raised, t::radius);
        else if (over(r) && list.contains(app.x, app.y)) app.canvas.fill(r, t::surface, t::radius);
        if (chosen) app.canvas.fill({r.x, r.y + 12, 4, r.h - 24}, t::accent, 2);
        app.canvas.text(game.name, t::strong, {r.x + 16, r.y + 7, r.w - 28, 20}, t::text);
        app.canvas.circle(r.x + 20, r.y + 37, 3.5F, game.pid ? t::live : game.enabled ? t::accent : t::disabled);
        app.canvas.text(game.pid ? L"Running" : game.enabled ? L"On" : L"Off", t::detail, {r.x + 30, r.y + 28, r.w - 44, 18}, game.pid ? t::live : t::muted);
        Rect visible = r;
        visible.y = std::max(r.y, list.y);
        visible.h = std::min(r.bottom(), list.bottom()) - visible.y;
        add_hit({visible, "game-" + std::to_string(i), [name = game.executable] { select_game(name); }}, t::radius);
    }
    app.canvas.pop_clip();
    button("add", {16, height - 54, t::rail_width - 32, t::control_height + 4}, L"Add a game...", false, add_game);
}
void draw_topbar(float width) {
    const Rect bar{t::rail_width, 0, width - t::rail_width, t::topbar_height};
    app.canvas.fill(bar, t::background);
    app.canvas.line(bar.x, bar.bottom() - .5F, bar.right(), bar.bottom() - .5F, t::line, 1);
    const auto* game = current_game();
    if (!game) return;
    float x = bar.x + 28;
    for (const auto& page : pages) {
        const float w = app.canvas.measure(page.name, t::tab);
        const Rect r{x - 10, 14, w + 20, 38};
        const bool chosen = app.page == page.page;
        app.canvas.text(page.name, t::tab, {x, r.y, w + 4, r.h}, chosen || over(r) ? t::text : t::muted);
        if (chosen) app.canvas.fill({x, t::topbar_height - 4, w, 4}, page.color, 2);
        add_hit({r, "tab-" + std::to_string(static_cast<int>(page.page)), [to = page.page] { go(to); }});
        x += w + 28;
    }
    const bool live = app.status.reachable, silent = game->pid && app.loaded && !live;
    const std::wstring label = live ? L"Live" : silent ? L"Not answering" : L"Saved for next launch";
    const auto color = live ? t::live : silent ? t::warning : t::muted;
    const Rect badge{bar.right() - 60 - app.canvas.measure(label, t::badge), 20, app.canvas.measure(label, t::badge) + 32, 26};
    if (badge.x < x) return;
    app.canvas.fill(badge, live ? t::live_surface : silent ? t::warning_surface : t::surface, 13);
    app.canvas.circle(badge.x + 13, badge.y + 13, 3.5F, color);
    app.canvas.text(label, t::badge, {badge.x + 22, badge.y, badge.w - 24, badge.h}, color);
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
    const float height = app.popup.row->options.size() * 32.F + 12, below = app.popup.anchor.bottom() + 4;
    return {app.popup.anchor.x, std::max(8.F, std::min(below, app.canvas.height() - 8 - height)), app.popup.anchor.w, height};
}
int popup_item(float x, float y) {
    const auto r = popup_area();
    return r.contains(x, y) ? std::clamp(static_cast<int>((y - r.y - 6) / 32), 0, static_cast<int>(app.popup.row->options.size()) - 1) : -1;
}
void draw_popup() {
    if (!app.popup.row) return;
    const auto r = popup_area();
    app.canvas.fill({r.x - 1, r.y + 3, r.w + 2, r.h}, {0x000000, .45F}, t::radius);
    app.canvas.fill(r, t::raised, t::radius);
    app.canvas.stroke(r, t::border, 1, t::radius);
    for (std::size_t i = 0; i < app.popup.row->options.size(); ++i) {
        const auto& option = app.popup.row->options[i];
        const Rect item{r.x + 6, r.y + 6 + 32 * i, r.w - 12, 32};
        if (static_cast<int>(i) == app.popup.hover) app.canvas.fill(item, t::raised_hover, 4);
        const bool chosen = option.value == value_of(app.values, app.popup.row->key);
        app.canvas.text(option.label, t::value, {item.x + 10, item.y, item.w - 20, item.h}, chosen ? t::accent : t::text);
    }
}
void draw() {
    app.hits.clear();
    if (!app.canvas.begin()) return;
    const float width = app.canvas.width(), height = app.canvas.height();
    app.canvas.fill({0, 0, width, height}, t::background);
    const Rect view{t::rail_width, t::topbar_height, width - t::rail_width, height - t::topbar_height};
    const float column = std::min(view.w - 56, 1080.F), page_width = std::min(column, 820.F), x = view.x + 28, top = view.y + 24 - app.scroll;
    app.canvas.push_clip(view);
    float bottom = top;
    const auto* selected = current_game();
    if (!selected) bottom = draw_welcome(x, top, column);
    else if (!app.loaded) {} // The first read takes a moment; a failure is shown below.
    else if (app.page == Page::overview) bottom = draw_overview(*selected, x, top, column);
    else {
        const auto& page = pages[static_cast<int>(app.page)];
        if (app.page == Page::dlss5) bottom = draw_nr_card(x, top, page_width);
        bottom = draw_rows(page.rows(), page.color, x, bottom, page_width);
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
    const auto* row = app.popup.row;
    app.popup = {};
    if (row && item >= 0) set_value(row->key, row->options[item].value);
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
    const int last = static_cast<int>(app.popup.row->options.size()) - 1;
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
    app.nr_installed = update.nr_installed;
    redraw();
    if (app.selected.empty() && !app.games.empty()) { select_game(app.games.front().executable); return; }
    if (update.executable != app.selected) return;
    app.status = std::move(update.status);
    // Values read before the latest edit, or under a moving slider, are old.
    if (update.edits < app.last_edit || !app.dragging.empty()) return;
    if (!update.values.empty()) { app.values = std::move(update.values); app.loaded = true; }
    app.failed = update.failed;
    app.message = std::move(update.message);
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
    case show_message: ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW); SetForegroundWindow(window); return 0;
    case WM_DESTROY: app.worker.reset(); PostQuitMessage(0); return 0; // Waits for the last edit to be saved.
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
        MulDiv(1220, dpi, 96), MulDiv(780, dpi, 96), nullptr, nullptr, instance, nullptr);
    if (!app.window || !app.canvas.initialize(app.window)) {
        MessageBoxW(nullptr, L"Could not start Direct2D.", L"Cheeky Companion", MB_ICONERROR);
        return 1;
    }
    const BOOL dark = TRUE;
    const COLORREF caption = RGB(t::rail >> 16, (t::rail >> 8) & 255, t::rail & 255);
    DwmSetWindowAttribute(app.window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    DwmSetWindowAttribute(app.window, DWMWA_CAPTION_COLOR, &caption, sizeof(caption)); // Windows 11; ignored before.
    app.worker = std::make_unique<Worker>(app.window, worker_message);
    ShowWindow(app.window, show);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return 0;
}
