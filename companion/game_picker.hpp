#pragma once
#include "installed_games.hpp"
#include "ui/view.hpp"

namespace cheeky::companion::ui {
inline constexpr std::array picker_stores{Store::all, Store::steam, Store::epic, Store::xbox};
inline constexpr const wchar_t* picker_store_names[]{L"All stores", L"Steam", L"Epic Games", L"Xbox"};

class GamePicker {
public:
    std::vector<InstalledGame> games;
    bool open{}, loading{}, scan_failed{};
    Store source{Store::all};
    std::wstring search;

    void begin(View& view) {
        open = true;
        view.scroll = 0;
        source = Store::all;
        chosen_.clear();
        search.clear();
        view.redraw();
    }

    void cancel(View& view) {
        open = false;
        search.clear();
        chosen_.clear();
        view.scroll = 0;
        view.focus.clear();
        view.redraw();
    }

    void type(View& view, wchar_t character) {
        if (view.focus != "picker-search") return;
        if (character == L'\b') {
            if (!search.empty()) search.pop_back();
        } else if (character >= L' ' && search.size() < 100) search += character;
        else return;
        view.scroll = 0;
        view.redraw();
    }

    void paste(View& view, HWND window) {
        if (!OpenClipboard(window)) return;
        if (const auto data = GetClipboardData(CF_UNICODETEXT)) {
            if (const auto* characters = static_cast<const wchar_t*>(GlobalLock(data))) {
                for (auto at = characters; *at && search.size() < 100; ++at)
                    if (*at >= L' ') search += *at;
                GlobalUnlock(data);
            }
        }
        CloseClipboard();
        view.scroll = 0;
        view.redraw();
    }

    float draw_page(View& view, float x, float y, float width, const std::vector<Game>& added,
                    const std::function<void(const std::set<std::size_t>&)>& include, const std::function<void()>& browse) {
        auto& canvas = view.canvas;
        width = std::min(width, 820.F);
        y = view.draw_title(L"Add games", x, y, width);
        canvas.text(L"Games already in Companion are hidden.", t::body, {x + 4, y, width - 8, 22}, t::muted);
        const std::wstring browse_label = L"Browse for executable\u2026";
        const float browse_width = view.button_width(browse_label);
        const Rect field{x, y + 38, width - browse_width - 10, 40};
        canvas.fill(field, t::rail, t::control_radius);
        const bool typing = view.focus == "picker-search";
        canvas.stroke(field, typing ? t::accent : t::border, 1, t::control_radius);
        const float mx = field.x + 19, my = field.y + 18;
        canvas.ring(mx, my, 5, t::muted, 1.5F);
        canvas.line(mx + 3.5F, my + 3.5F, mx + 8, my + 8, t::muted, 1.5F);
        canvas.text(search.empty() ? L"Search installed games" : search, t::body,
            {field.x + 36, field.y, field.w - 72, field.h}, search.empty() ? t::muted : t::text);
        if (typing) {
            const float caret = field.x + 36 + std::min(field.w - 72, canvas.measure(search, t::body));
            canvas.line(caret, field.y + 12, caret, field.bottom() - 12, t::accent, 1);
        }
        view.add_hit({field, "picker-search", [] {}, {}, {}, true});
        if (!search.empty()) {
            const Rect clear{field.right() - 36, field.y + 5, 30, 30};
            canvas.text(L"\u00D7", t::heading, clear, t::muted, Align::center);
            view.add_hit({clear, "picker-clear", [this, &view] { search.clear(); view.focus = "picker-search"; view.scroll = 0; view.redraw(); }, {}, {}, true});
        }

        view.button("picker-browse", {field.right() + 10, field.y, browse_width, field.h}, browse_label, false, browse, true);

        float tab_x = x;
        for (std::size_t i = 0; i < picker_stores.size(); ++i) {
            const auto store = picker_stores[i];
            const std::wstring label = picker_store_names[i];
            const Rect tab{tab_x, field.bottom() + 11, view.button_width(label), 34};
            view.button("picker-tab-" + std::to_string(i), tab, label, store == source,
                [this, &view, store] { source = store; view.scroll = 0; view.redraw(); }, true);
            tab_x = tab.right() + 8;
        }

        std::erase_if(chosen_, [&](std::size_t index) { return index >= games.size() || already_added(games[index].game, added); });
        std::vector<std::size_t> visible;
        const auto query = lower(search);
        for (std::size_t i = 0; i < games.size(); ++i) {
            const auto& game = games[i];
            if ((source == Store::all || source == game.store) && lower(game.game.title).find(query) != std::wstring::npos && !already_added(game.game, added)) visible.push_back(i);
        }

        constexpr float row_h = 62, header_h = 38;
        const Rect list{x, field.bottom() + 58, width, header_h + row_h * std::max<std::size_t>(visible.size(), 1)};
        view.panel(list);
        canvas.text(L"Game", t::section, {x + 18, list.y, width - 150, header_h}, t::muted);
        canvas.text(L"Store", t::section, {list.right() - 140, list.y, 120, header_h}, t::muted);
        if (visible.empty()) {
            const auto* message = loading ? L"Looking for installed games…" : scan_failed ? L"Could not read installed games. You can browse for an executable." :
                !search.empty() ? L"No games match your search." : source == Store::all ? L"No new installed games found." : L"No games to add from this store.";
            canvas.text(message, t::body, {x + 18, list.y + header_h, width - 36, row_h}, t::muted);
        }

        for (std::size_t at = 0; at < visible.size(); ++at) {
            const auto index = visible[at];
            const auto& game = games[index];
            const bool selected = chosen_.contains(index);
            const Rect row{list.x + 4, list.y + header_h + at * row_h, list.w - 8, row_h};
            view.add_hit({row, "picker-game-" + std::to_string(index), [this, &view, index] {
                if (!chosen_.erase(index)) chosen_.insert(index);
                view.redraw();
            }, {}, {}, true});
            if (row.bottom() <= view.viewport.y || row.y >= view.viewport.bottom()) continue;
            if (selected || view.over(row)) canvas.fill(row.inset(1, 2), selected ? Color{t::accent, .13F} : Color{t::cream, .06F}, 4);
            canvas.line(row.x + 14, row.y, row.right() - 14, row.y, t::line, 1);
            const Rect check{row.x + 14, row.y + 22, 18, 18};
            if (selected) {
                canvas.fill(check, t::accent, 3);
                canvas.line(check.x + 4, check.y + 9, check.x + 7, check.y + 12, t::navy, 1.8F);
                canvas.line(check.x + 7, check.y + 12, check.x + 14, check.y + 5, t::navy, 1.8F);
            } else canvas.stroke(check, t::border, 1.2F, 3);
            const Rect icon{row.x + 46, row.y + 10, 42, 42};
            if (game.icon) view.draw_icon(game.icon, icon, 1);
            else {
                canvas.fill(icon, t::rail, 5);
                canvas.text(short_code(game.game.title), t::badge, icon, t::cream, Align::center);
            }
            const wchar_t* detail = !game.uevr.empty() ? L"UEVR profile found"
                : game.game.program.empty() ? L"Executable identified on OpenXR or UEVR startup" : nullptr;
            canvas.text(game.game.title, t::strong, {icon.right() + 13, row.y + (detail ? 8.F : 0), row.w - 250, detail ? 22.F : row.h}, t::text);
            if (detail) canvas.text(detail, t::detail,
                {icon.right() + 13, row.y + 32, row.w - 250, 18}, t::muted);
            const auto color = game.store == Store::xbox ? t::live : game.store == Store::steam ? t::headset : t::muted;
            canvas.circle(list.right() - 137, row.y + row.h / 2, 3, color);
            canvas.text(picker_store_names[static_cast<unsigned>(game.store)], t::detail,
                {list.right() - 126, row.y, 108, row.h}, color);
        }

        const float button_y = list.bottom() + 18;
        const std::wstring add = L"Add to Companion";
        const float add_width = view.button_width(add), cancel_width = view.button_width(L"Cancel");
        canvas.text(std::to_wstring(chosen_.size()) + L" selected", t::detail, {x + 4, button_y, 130, 36}, t::muted);
        view.button("picker-cancel", {x + width - add_width - cancel_width - 9, button_y, cancel_width, 36},
            L"Cancel", false, [this, &view] { cancel(view); }, true);
        view.button("picker-add", {x + width - add_width, button_y, add_width, 36}, add, true,
            [this, include] { include(chosen_); }, true, !chosen_.empty());
        return button_y + 44;
    }

private:
    std::set<std::size_t> chosen_;
};
}
