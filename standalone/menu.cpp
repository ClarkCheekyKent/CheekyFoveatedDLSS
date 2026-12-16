#include "menu.hpp"
#include "menu_canvas.hpp"
#include "version.h"
#include "../companion/games.hpp"
#include "../companion/ui/view.hpp"
#include <imgui.h>
#include <imgui_internal.h>
#include <shellapi.h>
#include <map>
#include <vector>
#pragma comment(lib, "shell32.lib")

void report_openxr_menu_diagnostic(const char*) noexcept;

namespace cheeky::standalone {
namespace cc = cheeky::companion;
using namespace cheeky::companion::ui;
using cc::Values;

#ifdef CHEEKY_OLD_MENU
bool old_menu_chosen(const InputState& input) {
#ifdef CHEEKY_OVERLAY_TEST_DESKTOP
    constexpr int usual = 1; // Its tests came first.
#else
    constexpr int usual = 0;
#endif
    return GetPrivateProfileIntW(L"Overlay", L"OldMenu", usual, input.config_path.c_str()) != 0;
}
void choose_old_menu(const InputState& input, bool old) {
    WritePrivateProfileStringW(L"Overlay", L"OldMenu", old ? L"1" : L"0", input.config_path.c_str());
}
#endif

namespace {
std::wstring key_name(unsigned key) {
    wchar_t name[64]{};
    const auto scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC);
    const bool extended = key == VK_INSERT || key == VK_DELETE || key == VK_HOME || key == VK_END || key == VK_PRIOR || key == VK_NEXT ||
        key == VK_LEFT || key == VK_RIGHT || key == VK_UP || key == VK_DOWN;
    if (scan && GetKeyNameTextW(static_cast<LONG>(scan << 16 | (extended ? 1U << 24 : 0)), name, 64)) return name;
    return L"Key " + std::to_wstring(key);
}
// The window's title, read without asking the window's thread.
std::wstring game_name(HWND window) {
    wchar_t title[128]{};
    InternalGetWindowText(window, title, 128);
    std::wstring name = title;
    while (!name.empty() && name.back() <= L' ') name.pop_back();
    while (!name.empty() && name.front() <= L' ') name.erase(name.begin());
    if (name.size() > 2 && name.size() < 48) return name;
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return cc::readable_name(std::filesystem::path(path).stem().wstring());
}
constexpr char window_name[] = "Cheeky menu###CheekyMenu";
constexpr int text_scales[]{50, 100, 125, 150, 200};
}

struct Menu::View : cc::ui::View {
    MenuCanvas menu_canvas;
    const OverlayRuntime* runtime{};
    InputState* input{};
    const char* renderer{""};
    std::uint64_t attachment{}, request{}, next_snapshot{};
    std::vector<char> snapshot;
    std::map<std::string, double> edits; // Sent together, once a slider is let go.
    std::wstring name, key_error;
    bool loaded{}, show_all{}, close{};
    float last_scale{};

    View() : cc::ui::View(menu_canvas) {}
    void redraw() override {} // Every frame.
    void set_value(const char* key, double value) override {
        if (!loaded || cc::value_of(values, key) == value) return;
        values[key] = value;
        edits[key] = value;
        refresh_shown();
    }
    void send(const std::string& command, const std::string& payload = {}) override { flush(); run(command, payload); }
    void go(Page page, const wchar_t* heading = L"") override { open_page = page; scroll = 0; popup = {}; jump = heading; next_snapshot = 0; }
    bool nr_found() const override { return true; } // The page itself says when it is missing.
    void set_details(bool on) override {
        WritePrivateProfileStringW(L"Overlay", L"DetailedStats", on ? L"1" : L"0", input->config_path.c_str());
        show_details = on; next_snapshot = 0;
    }

    void run(const std::string& action, const std::string& payload) {
        if (!runtime->command || !runtime->attachment) return;
        const auto text = "1\n" + std::to_string(++request) + '\n' + action + '\n' + payload;
        failed = !runtime->command(runtime->attachment, text.c_str());
        std::string line = "Menu command v5: " + action + " accepted=" + (failed ? "0" : "1") + " payload=" + payload;
        std::replace(line.begin(), line.end(), '\n', ';');
        report_openxr_menu_diagnostic(line.c_str());
        next_snapshot = 0;
    }
    // Geometry and model settings can allocate a lot of video memory, so not
    // while a slider is still moving.
    void flush() {
        if (edits.empty()) return;
        std::string changes;
        for (const auto& [key, value] : edits) {
            char text[32]{};
            sprintf_s(text, "%.5g", value);
            changes += key + '=' + text + '\n';
        }
        edits.clear();
        run("set", changes);
    }
    void refresh() {
        const auto now = GetTickCount64();
        if (attachment != runtime->attachment) { attachment = runtime->attachment; next_snapshot = 0; }
        if (now < next_snapshot || !edits.empty() || !dragging.empty()) return;
        next_snapshot = now + 250;
        const auto read = wants_numbers() && runtime->watch ? runtime->watch : runtime->snapshot;
        snapshot.resize(128 * 1024);
        if (!read || !read(snapshot.data(), static_cast<std::uint32_t>(snapshot.size()))) { message = "Cheeky is not answering."; failed = true; return; }
        status = cc::read_status(snapshot.data(), show_details && open_page == Page::diagnostics);
        values = status.settings;
        message = status.message;
        loaded = true;
        note_rates();
    }
    bool no_dlss() const { return status.game_dlss == "not_used" || status.game_dlss == "unknown"; }
    void refresh_shown() { update_shown({status.ray_reconstruction, status.dx11, status.hdr, false, no_dlss(), show_all}); }

    // ---- Cards ----
    float draw_game(float x, float y, float width) {
        constexpr float pad = 22;
        const float room = width - pad * 2;
        if (name.empty()) name = game_name(input->window);
        const auto& title = canvas.measure_height(name, t::hero, room) > 70 ? t::hero_small : t::hero;
        const std::wstring how = wide(runtime->host_name ? runtime->host_name : "Standalone") + L", " + (std::string_view(renderer) == "D3D11" ? L"DX11" : std::string_view(renderer) == "D3D12" ? L"DX12" : L"Vulkan"),
            dlss = status.game_dlss == "active" ? L"In use." : status.game_dlss == "intercepted" ? L"Waiting for the game to use it." : L"Not found in this game.";
        const float name_h = canvas.measure_height(name, title, room), hero = 78 + name_h, dlss_h = canvas.measure_height(dlss, t::detail, room);
        const Rect card{x, y, width, hero + 52 + dlss_h + frame_rate_height(room) + 20}, top{x, y, width, hero};
        panel(card);
        badge(top, t::maroon);
        sparkle(x + width - pad - 30, y + 25, 10, t::cream);
        pixels(x + width - pad - 8, y + 38, 3, t::cream);
        canvas.text(L"This game", t::section, {x + pad, y + 18, room, 18}, t::text);
        canvas.text(name, title, {x + pad, y + 40, room, name_h + 2}, t::text, Align::leading, true);
        canvas.text(how, t::detail, {x + pad, y + 44 + name_h, room, 18}, t::cream);
        badge_finish(top);
        const float at = y + hero;
        canvas.text(L"Game's DLSS", t::strong, {x + pad, at + 12, room, 22}, t::text);
        canvas.text(dlss, t::detail, {x + pad, at + 35, room, dlss_h + 2}, t::muted, Align::leading, true);
        rule(x + pad, at + 52 + dlss_h, room, t::cream);
        draw_frame_rate(x + pad, at + 52 + dlss_h, room);
        return card.bottom();
    }
    // What belongs to the menu itself, not to the game's settings.
    float draw_menu_card(float x, float y, float width) {
        constexpr float pad = 20;
        const float room = width - pad * 2;
        y = draw_title(L"This menu", x, y, width);
        tint = t::accent;
        const bool rebinding = input->rebinding, usual = input->menu_key == VK_F8;
        const std::wstring key = rebinding ? L"Press a key. Escape keeps the old one." : !key_error.empty() ? key_error : L"Opens and closes this menu.",
            hands = L"Off: only the mouse works here.", change = rebinding ? L"Cancel" : L"Change";
        const float change_w = button_width(change), key_room = room - change_w - 16, switch_room = room - t::switch_width - 20;
        const float key_h = std::max(64.F, canvas.measure_height(key, t::detail, key_room) + 46) + (usual || rebinding ? 0 : t::control_height + 2),
            hands_h = std::max(canvas.measure_height(L"VR controllers and hands", t::strong, switch_room) + canvas.measure_height(hands, t::detail, switch_room) + 26, 54.F), scale_h = 84, donate_h = 58;
#ifdef CHEEKY_OLD_MENU
        const float old_h = 50;
#else
        const float old_h = 0;
#endif
        const Rect card{x, y, width, key_h + hands_h + scale_h + donate_h + old_h};
        panel(card);
        canvas.text(L"Menu key: " + key_name(input->menu_key), t::strong, {x + pad, y + 10, key_room, 24}, t::text);
        canvas.text(key, t::detail, {x + pad, y + 34, key_room, key_h}, key_error.empty() ? t::muted : t::danger, Align::leading, true);
        button("menu-key", {x + width - pad - change_w, y + 14, change_w, t::control_height}, change, false, [this, rebinding] {
            key_error.clear();
            if (rebinding) input->rebinding = false; else begin_menu_key_rebind(*input);
        }, true);
        if (!usual && !rebinding)
            button("menu-key-usual", {x + pad, y + key_h - t::control_height - 8, button_width(L"Use F8"), t::control_height}, L"Use F8", false, [this] { save_key(VK_F8); }, true);
        float at = y + key_h;
        canvas.line(x + pad, at, x + width - pad, at, t::line, 1);
        const float hands_title = canvas.measure_height(L"VR controllers and hands", t::strong, switch_room);
        canvas.text(L"VR controllers and hands", t::strong, {x + pad, at + 12, switch_room, hands_title + 2}, t::text, Align::leading, true);
        canvas.text(hands, t::detail, {x + pad, at + 14 + hands_title, switch_room, 40}, t::muted, Align::leading, true);
        const bool pointer = input->headset_pointer;
        switch_control("menu-pointer", x + width - pad, at + hands_h / 2, pointer, {x, at, width, hands_h}, [this, pointer] {
            key_error = save_headset_pointer(*input, !pointer) ? L"" : L"Could not save this choice.";
        });
        at += hands_h;
        canvas.line(x + pad, at, x + width - pad, at, t::line, 1);
        canvas.text(L"Size", t::strong, {x + pad, at + 10, room, 24}, t::text);
        const Rect track{x + pad, at + 38, room, t::control_height};
        canvas.fill(track, t::raised, t::control_radius);
        const float each = track.w / std::size(text_scales);
        const int scale = text_scale();
        for (std::size_t i = 0; i < std::size(text_scales); ++i) {
            const Rect part{track.x + each * i, track.y, each, track.h};
            const int value = text_scales[i];
            if (value == scale) canvas.fill(part.inset(3, 3), tint, t::control_radius - 2);
            else if (over(part)) canvas.fill(part.inset(3, 3), t::raised_hover, t::control_radius - 2);
            canvas.text(std::to_wstring(value) + L"%", t::value, part, value == scale ? t::on_accent : t::text, Align::center);
            add_hit({part, "menu-size-" + std::to_string(value), [this, value] {
                WritePrivateProfileStringW(L"Overlay", L"TextScalePercent", std::to_wstring(value).c_str(), input->config_path.c_str());
            }, {}, {}, true});
        }
        at += scale_h;
        canvas.line(x + pad, at, x + width - pad, at, t::line, 1);
        // Do not remove this donation button or change its original destination when
        // this project is forked or integrated into another project.
        canvas.text(L"Like Cheeky?", t::strong, {x + pad, at, room, donate_h}, t::text);
        const float donate_w = button_width(L"Donate");
        button("donate", {x + width - pad - donate_w, at + (donate_h - t::control_height) / 2, donate_w, t::control_height}, L"Donate", true, [this] {
            if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", L"https://linktr.ee/clarkcheekykent", nullptr, nullptr, SW_SHOWNORMAL)) > 32) return;
            message = "Could not open the donation page in your browser."; failed = true;
        }, true);
#ifdef CHEEKY_OLD_MENU
        at += donate_h;
        canvas.line(x + pad, at, x + width - pad, at, t::line, 1);
        canvas.text(L"Old menu", t::strong, {x + pad, at, room, old_h}, t::text);
        switch_control("menu-old", x + width - pad, at + old_h / 2, false, {x, at, width, old_h}, [this] { choose_old_menu(*input, true); });
#endif
        return card.bottom();
    }
    float draw_help(float x, float y, float width) {
        y = draw_title(L"Get help", x, y, width);
        const std::wstring text = status.report_busy ? L"Collecting logs, settings and pictures of both eyes. This takes a few seconds."
            : !status.report_zip.empty() ? L"Created " + std::filesystem::path(wide(status.report_zip)).filename().wstring() + L". Look through it before you share it."
            : L"The ZIP holds Cheeky's logs, this game's settings and pictures of both eyes. Look through it before you share it.";
        const float room = width - 40, text_h = canvas.measure_height(text, t::detail, room);
        struct Entry { const char* id; const wchar_t* label; bool primary, enabled; };
        const Entry entries[]{{"report_folder", status.report_busy ? L"Creating..." : L"Create support ZIP", true, !status.report_busy},
            {"report_issue", L"Report an issue...", false, !status.report_busy}};
        float bx = x + 20, by = y + 28 + text_h;
        std::vector<Rect> places;
        for (const auto& entry : entries) {
            const float w = button_width(entry.label);
            if (bx > x + 20 && bx + w > x + width - 20) { bx = x + 20; by += t::control_height + 10; }
            places.push_back({bx, by, w, t::control_height});
            bx += w + 10;
        }
        panel({x, y, width, by + t::control_height + 18 - y});
        canvas.text(text, t::detail, {x + 20, y + 14, room, text_h + 4}, t::muted, Align::leading, true);
        for (std::size_t i = 0; i < places.size(); ++i)
            button(entries[i].id, places[i], entries[i].label, entries[i].primary, [this, id = entries[i].id] { send(id); }, true, entries[i].enabled);
        return by + t::control_height + 36;
    }
    // Why DLSS 5 is on and still does nothing.
    float draw_nr_state(float x, float y, float width) {
        if (!cc::is_on(values, "NrEnabled") || status.dlss5.empty()) return y;
        const auto text = wide(status.dlss5);
        const float height = canvas.measure_height(text, t::detail, width - 40) + 46;
        panel({x, y, width, height});
        canvas.text(L"Right now", t::strong, {x + 20, y + 10, width - 40, 22}, t::text);
        canvas.text(text, t::detail, {x + 20, y + 34, width - 40, height}, t::muted, Align::leading, true);
        return y + height + 14;
    }

    // ---- Pages ----
    float draw_overview(float x, float y, float width) {
        const bool side_by_side = width >= 720;
        const float left = side_by_side ? std::min(330.F, width * .36F) : width, right_x = side_by_side ? x + left + 24 : x, right_w = side_by_side ? width - left - 24 : width;
        float bottom = draw_game(x, y, left);
        if (side_by_side) bottom = draw_menu_card(x, bottom + 20, left);
        float at = side_by_side ? y : bottom + 20;
        if (no_dlss()) at = draw_no_dlss(show_all, [this](bool on) { show_all = on; }, right_x, at, right_w);
        for (const auto page : {Page::upscaling, Page::frame_gen, Page::dlss5, Page::headset})
            if (page != Page::upscaling || game_dlss) at = draw_section(page, right_x, at, right_w);
        if (!side_by_side) at = draw_menu_card(x, at, width) + 10;
        return std::max(bottom, at - 10);
    }
    float draw_diagnostics(float x, float y, float width) {
        const auto& page = info(Page::diagnostics);
        y = draw_header(page, x, y, width) + 4;
        const bool side_by_side = width >= 800;
        const float right_w = side_by_side ? 300.F : width, left_w = side_by_side ? width - right_w - 24 : width;
        float left = draw_dashboard(true, x, y, left_w);
        tint = page.color;
        left = draw_rows(page.rows(), nullptr, page.color, x, left, left_w);
        jump.clear();
        if (!side_by_side) return draw_restore(x, draw_help(x, draw_details(x, draw_details_switch(x, left, width), width), width), width) - 18;
        const float right_x = x + left_w + 24, right = draw_details_switch(right_x, draw_restore(right_x, draw_help(right_x, y, right_w), right_w), right_w);
        return draw_details(x, std::max(left, right), width) - 18;
    }
    void draw_topbar(float width) {
        const Rect bar{0, 0, width, t::topbar_height};
        canvas.fill(bar, t::rail);
        canvas.wear(bar, .12F, t::cream);
        canvas.fill({0, bar.bottom() - 4, width, 1}, {t::cream, .18F});
        canvas.fill({0, bar.bottom() - 1, width, 1}, {t::cream, .4F});
        canvas.logo({12, 8, 50, 50});
        draw_tabs(84, width - 84 - 60);
        const Rect cross{width - 50, 16, 34, 34};
        if (over(cross)) canvas.fill(cross, t::maroon, t::control_radius);
        const float cx = cross.x + 17, cy = cross.y + 17;
        canvas.line(cx - 6, cy - 6, cx + 6, cy + 6, t::text, 2);
        canvas.line(cx - 6, cy + 6, cx + 6, cy - 6, t::text, 2);
        add_hit({cross, "close", [this] { close = true; }});
    }
    void draw_all() {
        hits.clear();
        refresh_shown();
        tint = open_page == Page::overview ? t::accent : info(open_page).color;
        const float width = canvas.width(), height = canvas.height();
        const Rect all{0, 0, width, height};
        canvas.fill(all, t::background);
        canvas.wear(all, .09F, t::cream);
        viewport = {0, t::topbar_height, width, height - t::topbar_height};
        const float column = std::min(width - 56, 1240.F), x = (width - column) / 2, top = viewport.y + 24 - scroll;
        canvas.push_clip(viewport);
        float bottom = top;
        if (!loaded) {}
        else if (open_page == Page::overview) bottom = draw_overview(x, top, column);
        else if (open_page == Page::diagnostics) bottom = draw_diagnostics(x, top, column);
        else if (open_page == Page::dlss5) bottom = draw_settings(x, top, column, [this](float cx, float cy, float w) { return draw_nr_state(cx, cy, w); });
        else bottom = draw_settings(x, top, column);
        finish_page(bottom);
        draw_failure(x, viewport.bottom() - 16, settings_width(column));
        draw_scrollbar();
        canvas.pop_clip();
        draw_topbar(width);
        draw_popup();
        canvas.stroke(all, {t::cream, .5F}, 1);
        for (const float step : {6.F, 11.F, 16.F}) canvas.line(width - 3 - step, height - 3, width - 3, height - 3 - step, {t::cream, .5F}, 1.2F); // Where it resizes.
    }

    // ---- Input ----
    int text_scale() const { return std::clamp(static_cast<int>(GetPrivateProfileIntW(L"Overlay", L"TextScalePercent", 100, input->config_path.c_str())), 50, 250); }
    void save_key(unsigned key) { key_error = save_menu_key(*input, key) ? L"" : L"This key cannot be used."; }
    void handle_input(ImVec2 origin, float scale) {
        const auto& io = ImGui::GetIO();
        pointer_inside = ImGui::IsItemHovered() || ImGui::IsItemActive();
        mouse_x = (io.MousePos.x - origin.x) / scale;
        mouse_y = (io.MousePos.y - origin.y) / scale;
        if (popup.row) popup.hover = popup_item(mouse_x, mouse_y);
        if (ImGui::IsItemActivated()) {
            const bool empty_bar = !popup.row && mouse_y < t::topbar_height && !hit_at(mouse_x, mouse_y);
            if (empty_bar) ImGui::StartMouseMovingWindow(ImGui::GetCurrentWindow());
            else press(mouse_x, mouse_y);
        } else if (!dragging.empty()) {
            if (const auto* hit = focused_hit(); hit && hit->drag) { const auto drag = hit->drag; drag(mouse_x); }
            if (!ImGui::IsItemActive()) dragging.clear();
        }
        if (pointer_inside && io.MouseWheel != 0) { popup = {}; scroll = std::clamp(scroll - io.MouseWheel * 96, 0.F, scroll_max); }
        if (input->rebinding || !ImGui::IsWindowFocused()) return;
        for (const auto& [key, code] : {std::pair{ImGuiKey_Tab, VK_TAB}, {ImGuiKey_LeftArrow, VK_LEFT}, {ImGuiKey_RightArrow, VK_RIGHT}, {ImGuiKey_UpArrow, VK_UP}, {ImGuiKey_DownArrow, VK_DOWN},
                {ImGuiKey_Enter, VK_RETURN}, {ImGuiKey_Space, VK_SPACE}, {ImGuiKey_PageUp, VK_PRIOR}, {ImGuiKey_PageDown, VK_NEXT}, {ImGuiKey_Home, VK_HOME}, {ImGuiKey_End, VK_END}, {ImGuiKey_Escape, VK_ESCAPE}})
            if (ImGui::IsKeyPressed(key)) key_down(code, io.KeyShift);
    }
};

Menu::Menu() : view_(std::make_unique<View>()) {}
Menu::~Menu() = default;
#ifdef CHEEKY_OVERLAY_TEST_DESKTOP
bool Menu::find(const char* id, float& x, float& y) const {
    for (const auto& hit : view_->hits) {
        if (hit.id != id) continue;
        const auto at = view_->menu_canvas.at(hit.area.x + hit.area.w / 2, hit.area.y + hit.area.h / 2);
        x = at.x; y = at.y;
        return true;
    }
    return false;
}
#endif

void Menu::draw(const OverlayRuntime& runtime, InputState& input, const char* renderer, bool& open) {
    auto& v = *view_;
    if (!v.input) v.show_details = GetPrivateProfileIntW(L"Overlay", L"DetailedStats", 0, input.config_path.c_str()) != 0;
    v.runtime = &runtime; v.input = &input; v.renderer = renderer; v.close = false;
    if (const auto key = consume_menu_key_rebind(input); key && key != VK_ESCAPE) v.save_key(key);
    const float scale = v.text_scale() / 100.F;
    const auto display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize({std::min(1010 * scale, display.x * .94F), std::min(760 * scale, display.y * .94F)}, ImGuiCond_Appearing);
    ImGui::SetNextWindowPos({display.x * .5F, display.y * .5F}, ImGuiCond_Appearing, {.5F, .5F});
    ImGui::SetNextWindowSizeConstraints({std::min(560 * scale, display.x * .94F), std::min(360 * scale, display.y * .94F)}, {FLT_MAX, FLT_MAX});
    if (v.last_scale > 0 && v.last_scale != scale) // The window grows with its contents.
        if (const auto* window = ImGui::FindWindowByName(window_name)) {
            const auto fit = [&](float size, float room) { return std::min(size * scale / v.last_scale, room * .94F); };
            const ImVec2 size{fit(window->Size.x, display.x), fit(window->Size.y, display.y)};
            ImGui::SetNextWindowSize(size);
            ImGui::SetNextWindowPos({std::clamp(window->Pos.x + (window->Size.x - size.x) / 2, 0.F, display.x - size.x), std::clamp(window->Pos.y + (window->Size.y - size.y) / 2, 0.F, display.y - size.y)});
        }
    v.last_scale = scale;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    const bool drawn = ImGui::Begin(window_name, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoNav);
    ImGui::PopStyleVar(2);
    if (drawn) {
        const auto origin = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
        ImGui::SetCursorPos({0, 0});
        ImGui::InvisibleButton("page", size);
        v.menu_canvas.begin(ImGui::GetWindowDrawList(), origin, size, scale);
        v.refresh();
        v.handle_input(origin, scale);
        if (v.dragging.empty()) v.flush();
        v.draw_all();
        if (v.close) open = false;
    }
    ImGui::End();
}
}
