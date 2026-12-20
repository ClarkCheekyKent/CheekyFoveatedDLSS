#pragma once
// Cheeky's pages and their controls, drawn and used the same way in the
// Companion window and in the menu inside the game. Each of them provides a
// surface to draw on and takes care of the settings. The layout follows
// Sim-QVFR's launcher by Williem3; see ../THIRD-PARTY.txt.
#include "surface.hpp"
#include "../pages.hpp"
#include "../snapshot.hpp"
#include <cmath>
#include <deque>
#include <functional>
#include <set>

namespace cheeky::companion::ui {
namespace t = tokens;
using cheeky::companion::wide;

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
    std::function<void(int)> pick; // For a list that is not a setting; row is then picker_row.
    int current{};
};
inline const Row picker_row{};
struct Focus { float w{1}, h{1}, x{.5F}, y{.5F}, round{}, soft{}; bool follows{}; }; // Shares of one eye's image.
inline constexpr wchar_t no_rates[] = L"Play with Cheeky on and the frame rate shows up here.";
struct Tile { const wchar_t* title; std::wstring text; const wchar_t* heading; bool warning{}; std::function<void()> click{}; };
// What a game is known to do, now or the last time it ran.
struct GameFacts {
    Seen ray_reconstruction{}, dx11{}, hdr{};
    bool ray_reconstruction_file{}, no_dlss{}, show_all{}, uevr{}, quad_publication_game{}, native_vr{};
};

// ---- Text ----
inline std::wstring format(const wchar_t* pattern, double value) { wchar_t text[64]{}; swprintf_s(text, pattern, value); return text; }
inline std::wstring percent(double value) { return format(L"%.0f%%", value * 100); }
inline std::wstring slider_text(const Row& row, double value) {
    switch (row.unit) {
    case Unit::percent: return format(row.step < .01F ? L"%.1f%%" : L"%.0f%%", value * 100);
    case Unit::times: return format(L"%.2fx", value);
    case Unit::milliseconds: return format(L"%.0f ms", value);
    case Unit::degrees: return format(L"%.0f\u00B0", value);
    case Unit::pixels: return format(L"%.0f px", value);
    default: return std::abs(value) < .005 ? L"0" : format(L"%+.2f", value);
    }
}
inline std::wstring option_text(std::span<const Option> options, double value) {
    for (const auto& option : options) if (option.value == value) return option.label;
    return format(L"%.0f", value);
}

struct View {
    Surface& canvas;
    Status status;
    Values values, shown; // As saved, and as Cheeky applies them in this game.
    bool game_dlss{true}; // Offer what needs the game's own DLSS.
    bool show_details{};  // All measurements on Diagnostics.
    std::string message;
    bool failed{};
    std::deque<std::pair<float, float>> rates; // Game and headset FPS, one a second.
    std::uint64_t last_rate{};
    std::wstring jump;           // A heading to scroll to.
    std::set<std::string> folds; // The open ones.
    std::string pressed;         // The button pressed last, which says so for a moment.
    std::uint64_t pressed_at{};
    Page open_page{Page::overview};
    std::uint32_t tint{t::accent}; // Controls take the color of the page they are on.
    Rect viewport;                 // Where the page is, which scrolls.
    float scroll{}, scroll_max{};
    std::vector<Hit> hits;
    std::string focus, dragging;
    bool keyboard{}, pointer_inside{};
    float mouse_x{}, mouse_y{};
    Popup popup;

    explicit View(Surface& surface) : canvas(surface) {}
    virtual ~View() = default;
    virtual void redraw() = 0;
    virtual void set_value(const char* key, double value) = 0;
    virtual void send(const std::string& command, const std::string& payload = {}) = 0; // See CheekyRuntime_Command.
    virtual void go(Page, const wchar_t* heading = L"") = 0;
    virtual bool nr_found() const { return true; }
    virtual void set_details(bool on) = 0; // Keeps the choice for the next time.

    void update_shown(const GameFacts& facts) {
        game_dlss = !facts.no_dlss || facts.show_all;
        shown = game_dlss ? values : without_game_dlss(values,false);
        shown[fact::fg_guides_unavailable]=status.reachable&&status.fg_guides_unavailable;
        shown[fact::fg_using_optiflow]=status.reachable&&status.fg_using_optiflow;
        shown[fact::vulkan_submission] = status.vulkan_submission;
        if (is_on(shown,fact::fg_using_optiflow)) {
            shown[fact::fg_center_fallback]=cheeky_fg_needs_game(method_of(values,parts::center));
            shown[fact::fg_periphery_fallback]=cheeky_fg_needs_game(method_of(values,parts::periphery));
        }
        if (status.vulkan_submission || is_on(shown,fact::fg_using_optiflow)) use_optiflow(shown);
        shown[fact::game_dlss] = game_dlss;
        const bool native = status.native_vr || facts.native_vr;
        shown[fact::native_vr] = native;
        if (native) {
            shown["FgEnabled"] = 0;
            if (value_of(shown, "NrProcessingOrder") == 2) shown["NrProcessingOrder"] = 0;
            if (open_page == Page::frame_gen) { open_page = Page::upscaling; scroll = 0; popup = {}; }
        }
        const auto rr = facts.ray_reconstruction;
        shown[fact::live] = status.reachable;
        shown[fact::fov_crop_preview_status] = static_cast<unsigned>(status.fov_crop_preview);
        shown[fact::sr] = rr != Seen::yes;
        shown[fact::rr] = rr == Seen::yes || (rr == Seen::unknown && facts.ray_reconstruction_file);
        shown[fact::dx11] = facts.dx11 == Seen::yes;
        shown[fact::d3d12_dlss] = status.d3d12_dlss;
        shown[fact::vulkan_dlss] = status.vulkan_dlss;
        if (status.vulkan_submission && value_of(shown,"NrUniversalMotion") == 1) shown["NrUniversalMotion"] = 0;
        shown[fact::hdr] = facts.hdr == Seen::yes;
        shown[fact::uevr] = facts.uevr || status.uevr;
        shown[fact::afw] = facts.dx11 != Seen::yes && (status.reachable ? status.afw_possible : facts.uevr);
        shown[fact::quad] = status.quad;
        shown[fact::quad_fg] = status.quad_fg;
        shown[fact::quad_publication_game] = facts.quad_publication_game && !native;
        shown[fact::quad_publication_active] = status.reachable && status.quad_output.has_value();
        shown[fact::full_crop] = status.full_crop;
        shown[fact::consensus_unavailable] = status.reachable && status.consensus_unavailable;
        for (const auto& one : status.views) shown[fact::view(one.number)] = one.role;
        for (const auto& fold : folds) shown[fold] = 1;
        // The outer views cannot use DLSS-G, so Cheeky runs this instead (src/fg_capture.cpp).
        if (status.quad_fg && game_dlss && method_of(shown, "FgPeripheralMethod") == cheeky_fg_dlss) shown["FgPeripheralMethod"] = cheeky_fg_dlss_vectors_bidirectional;
    }
    bool page_available(Page page) const { return page != Page::frame_gen || !is_on(shown, fact::native_vr); }
    void note_rates() {
        const auto now = GetTickCount64();
        if (!status.reachable) rates.clear();
        else if (status.game_fps > 0 && now - last_rate >= 900) {
            rates.emplace_back(static_cast<float>(status.game_fps), static_cast<float>(status.headset_fps));
            if (rates.size() > 60) rates.pop_front();
            last_rate = now;
        }
    }

    // ---- Controls ----
    bool over(const Rect& r) { return this->pointer_inside && !this->popup.row && this->dragging.empty() && r.contains(this->mouse_x, this->mouse_y); }
    bool has_focus(const std::string& id) { return this->keyboard && !this->popup.row && !id.empty() && this->focus == id; }
    void focus_ring(const Rect& r, float radius) { canvas.stroke(r.inset(-3, -3), t::text, 2, radius + 3); }
    void add_hit(Hit hit, float radius = t::control_radius) {
        if (has_focus(hit.id)) focus_ring(hit.area, radius);
        this->hits.push_back(std::move(hit));
    }
    float button_width(const std::wstring& label) { return canvas.measure(label, t::strong) + 32; }
    void button(const std::string& id, const Rect& r, const std::wstring& label, bool primary, std::function<void()> click, bool scrolls = false, bool enabled = true) {
        if (!enabled) {
            canvas.stroke(r, t::raised, 1, t::control_radius);
            canvas.text(label, t::strong, r, t::disabled, Align::center);
            return;
        }
        const bool hot = over(r);
        canvas.fill(r, primary ? (hot ? t::accent_hover : t::accent) : (hot ? t::raised_hover : t::raised), t::control_radius);
        canvas.text(label, t::strong, r, primary ? t::on_accent : t::text, Align::center);
        add_hit({r, id, std::move(click), {}, {}, scrolls});
    }
    void switch_control(const std::string& id, float right, float middle, bool on, const Rect& area, std::function<void()> click, bool scrolls = true) {
        const Rect track{right - t::switch_width, middle - t::switch_height / 2, t::switch_width, t::switch_height};
        canvas.fill(track, on ? this->tint : t::switch_off, t::switch_height / 2);
        canvas.circle(on ? track.right() - 12 : track.x + 12, middle, 8.5F, on ? t::on_accent : t::knob);
        if (has_focus(id)) focus_ring(track, t::switch_height / 2);
        this->hits.push_back({area, id, std::move(click), {}, {}, scrolls});
    }
    void chevron(float x, float y, std::uint32_t color, bool down) {
        if (down) { canvas.line(x - 4, y - 2, x, y + 2, color, 1.6F); canvas.line(x, y + 2, x + 4, y - 2, color, 1.6F); }
        else { canvas.line(x - 2, y - 4.5F, x + 2.5F, y, color, 1.8F); canvas.line(x + 2.5F, y, x - 2, y + 4.5F, color, 1.8F); }
    }
    // Each section's mark, also used where the section is summed up.
    void mark(Page page, float cx, float cy, float size, std::uint32_t color, std::uint32_t behind) {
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
        canvas.polygon({at(0, -1), at(.2F, -.2F), at(1, 0), at(.2F, .2F), at(0, 1), at(-.2F, .2F), at(-1, 0), at(-.2F, -.2F)}, color);
    }
    // The logo's checkered sparkle: a plus of small squares.
    void pixels(float cx, float cy, float s, Color color) {
        for (const auto& [x, y] : {std::pair{0, -1}, {-1, 0}, {1, 0}, {0, 1}}) canvas.fill({cx + (x - .5F) * s, cy + (y - .5F) * s, s, s}, color);
    }
    // A printed block with the logo's double ring as its border, worn at the end.
    void badge(const Rect& r, std::uint32_t color) {
        canvas.fill(r, color, t::radius);
    }
    void badge_finish(const Rect& r) {
        canvas.stroke(r, t::cream, 2, t::radius);
        canvas.stroke(r.inset(5, 5), {t::cream, .55F}, 1, t::radius - 3);
        canvas.wear(r, .34F, t::navy);
    }
    void draw_icon(const std::shared_ptr<const Picture>& icon, const Rect& r, float alpha) {
        if (!icon) return;
        canvas.picture(icon, r, alpha, 5);
        canvas.stroke(r, {t::cream, .4F * alpha}, 1, 5);
    }
    // An ordinary card: thin double outline and a little grain.
    void panel(const Rect& r, std::uint32_t color = t::surface) {
        canvas.fill(r, color, t::radius);
        canvas.wear(r, .05F, t::cream);
        canvas.stroke(r, {t::cream, .26F}, 1, t::radius);
        canvas.stroke(r.inset(3, 3), {t::cream, .1F}, 1, t::radius - 2);
    }

    // ---- Focus area ----
    Focus focus_area(Page page) {
        const auto v = [this](const char* key) { return static_cast<float>(value_of(this->shown, key)); };
        if (is_on(this->shown, page == Page::frame_gen ? fact::quad_fg : fact::quad)) return {}; // Each view is treated as a whole.
        const bool follows = v("CenterMode") != 0 && !(page == Page::dlss5 &&
            v("CenterMode") == 1 && is_on(this->shown, "NrDisableEyeTracking"));
        if (page == Page::dlss5 && shown::warped(this->shown)) {
            const float side = float(shown::warp_center(this->shown));
            return {side, side, .5F, .5F, 0, 0, follows};
        }
        if ((page == Page::frame_gen && !is_on(this->shown, "FgFoveated")) ||
            (page == Page::dlss5 && !shown::nr_foveated(this->shown))) return {};
        const bool own_fg = page == Page::frame_gen && !is_on(this->shown, "FgMatchSrRegion"), own_nr = page == Page::dlss5 && !is_on(this->shown, "NrUseSrFoveation");
        Focus f{v("Width"), v("Height"), .5F, .5F, v("Roundness"), v("TransitionWidth"), follows};
        if (own_fg) { f.w = v("FgWidth"); f.h = v("FgHeight"); f.round = 0; f.soft = v("FgFeather"); }
        if (own_nr) { f.w = v("NrWidth"); f.h = v("NrHeight"); f.round = v("NrRoundness"); f.soft = v("NrTransitionWidth"); }
        if (page == Page::dlss5 && shown::packed(this->shown)) {
            f.round = 0;
            f.soft = v("NrTransitionWidth");
        }
        // As in calculate_foveation_geometry: an offset moves the area within the room it leaves.
        if (!f.follows) f.y += (1 - f.h) / 2 * v(is_on(this->shown, "AutoStereoAlignment") ? "AlignedHeightOffset" : "HeightOffset");
        if (own_fg) { f.x += v("FgXOffset"); f.y += v("FgYOffset"); }
        f.x = std::clamp(f.x, f.w / 2, 1 - f.w / 2);
        f.y = std::clamp(f.y, f.h / 2, 1 - f.h / 2);
        return f;
    }
    void draw_eye(const Rect& eye, const Focus& f, std::uint32_t color, float warp_coverage = 0, float model_scale = 0) {
        canvas.fill(eye, t::rail, t::radius);
        const Rect area{eye.x + eye.w * (f.x - f.w / 2), eye.y + eye.h * (f.y - f.h / 2), eye.w * f.w, eye.h * f.h};
        const float shorter = std::min(area.w, area.h), radius = std::max(3.F, shorter / 2 * f.round);
        // Dots stand for detail: far apart outside the focus area, close together inside.
        const auto dots = [&](const Rect& r, float step, float size, Color c) {
            for (float y = r.y + step / 2; y < r.bottom() - 1; y += step)
                for (float x = r.x + step / 2; x < r.right() - 1; x += step) canvas.fill({x - size / 2, y - size / 2, size, size}, c);
        };
        dots(eye, 17, 5, {t::muted, .32F});
        if (warp_coverage > 0) {
            const Rect warped{eye.x + eye.w * std::clamp(f.x - warp_coverage / 2, 0.f, 1.f - warp_coverage),
                eye.y + eye.h * std::clamp(f.y - warp_coverage / 2, 0.f, 1.f - warp_coverage),
                eye.w * warp_coverage, eye.h * warp_coverage};
            canvas.fill(warped, t::rail, t::radius);
            canvas.fill(warped, {t::headset, .17F}, t::radius);
            dots(warped, 13, 4, {t::headset, .58F});
            canvas.stroke(warped, t::headset, 1.5F, t::radius);
        }
        if (f.w > 0 && f.h > 0) {
            canvas.fill(area, t::rail, radius);
            canvas.fill(area, {color, .2F}, radius);
            dots(area.inset(radius * .3F, radius * .3F), 8.5F, 3.4F, {color, .75F});
            canvas.stroke(area, color, 2, radius);
            if (const float soft = std::min(f.soft * shorter, shorter * .45F); soft > 3)
                canvas.stroke(area.inset(soft, soft), {color, .45F}, 1, std::max(2.F, radius - soft));
        }
        if (model_scale > 0) {
            const Rect model{eye.x + eye.w * std::clamp(f.x - model_scale / 2, 0.f, 1.f - model_scale),
                eye.y + eye.h * std::clamp(f.y - model_scale / 2, 0.f, 1.f - model_scale),
                eye.w * model_scale, eye.h * model_scale};
            constexpr float dash = 5, gap = 3;
            for (float x = model.x; x < model.right(); x += dash + gap) {
                const float end = std::min(x + dash, model.right());
                canvas.line(x, model.y, end, model.y, t::frame_gen, 1.5F);
                canvas.line(x, model.bottom(), end, model.bottom(), t::frame_gen, 1.5F);
            }
            for (float y = model.y; y < model.bottom(); y += dash + gap) {
                const float end = std::min(y + dash, model.bottom());
                canvas.line(model.x, y, model.x, end, t::frame_gen, 1.5F);
                canvas.line(model.right(), y, model.right(), end, t::frame_gen, 1.5F);
            }
        }
    }
    // The page's toggle that belongs with the picture, if it is on offer.
    const Row* view_toggle(const PageInfo& page) {
        if (page.page == Page::overview) return nullptr;
        for (const auto& row : page.rows()) if (row.with_view && is_shown(row, this->shown, this->game_dlss)) return &row;
        return nullptr;
    }
    // Pages whose numbers come from the running game. They cost it a little, so only while they show.
    bool wants_numbers() const { return this->open_page != Page::overview && this->open_page != Page::headset; }
    const std::vector<Stat>& page_stats(Page page) const {
        static const std::vector<Stat> none;
        return !this->status.reachable ? none : page == Page::upscaling ? this->status.upscaling_stats : page == Page::frame_gen ? this->status.frame_gen_stats
            : page == Page::dlss5 ? this->status.dlss5_stats : none;
    }
    // Returns whether `toggle` fits into `room` under the picture; if not, it is
    // left out and stays with the other rows. The picture makes way first.
    bool draw_preview(Page page, float x, float y, float width, float room, const Row* toggle) {
        const auto f = focus_area(page);
        const auto color = info(page).color;
        const bool whole = f.w >= .995F && f.h >= .995F;
        const bool warp = page == Page::dlss5 && shown::warped(this->shown);
        const float coverage = warp ? shown::warp_coverage(this->shown) : 0.f;
        const float model_scale = warp ? shown::warp_working_scale(this->shown) : 0.f;
        const std::wstring note = warp ? L"All three values are shares of the original eye’s pixels."
            : page == Page::dlss5 && shown::whole_eye_residual(this->shown)
            ? L"The whole eye keeps its original detail and receives the DLSS 5 changes."
            : page == Page::dlss5 && shown::four_tiles(this->shown) && shown::residual(this->shown)
            ? L"The focus tile covers the rectangle. The rest keeps its original detail and receives the periphery tile's DLSS 5 changes."
            : page == Page::dlss5 && shown::four_tiles(this->shown)
            ? L"The focus tile covers the rectangle. A whole-eye tile at " +
                option_text(choices::periphery_scale, value_of(this->shown, "NrHalfPeriphery")) + L" of the focus tile width and height supplies the outside."
            : is_on(this->shown, page == Page::frame_gen ? fact::quad_fg : fact::quad) ? L"This game draws its focus area as a view of its own, and Cheeky works on all of it." : whole ? L"The whole image is treated the same." : f.follows ? L"Moves with your eyes. Shown looking straight ahead." : L"Stays in this place in both eyes.";
        constexpr float line = 21, smallest = 130;
        const auto& stats = page_stats(page);
        struct OutputRow { const wchar_t* label; QuadOutputSize size; };
        std::vector<OutputRow> outputs;
        if (page == Page::headset && this->status.reachable && this->status.quad_output) {
            const auto& sizes = *this->status.quad_output;
            if (sizes[0] == sizes[1]) outputs.push_back({L"Wide view", sizes[0]});
            else {
                outputs.push_back({L"Wide view (left)", sizes[0]});
                outputs.push_back({L"Wide view (right)", sizes[1]});
            }
            if (sizes[2] == sizes[3]) outputs.push_back({L"Focus view", sizes[2]});
            else {
                outputs.push_back({L"Focus view (left)", sizes[2]});
                outputs.push_back({L"Focus view (right)", sizes[3]});
            }
        }
        const float eye = width - 40, note_h = canvas.measure_height(note, t::detail, eye);
        const float help_w = eye - t::switch_width - 16;
        const float metrics_h = warp ? 3 * line + 7 : 50;
        const float outputs_h = outputs.empty() ? 0.F : 34.F + line * outputs.size();
        const float around = 94 + metrics_h + note_h + outputs_h;
        float toggle_h = toggle ? canvas.measure_height(toggle->help, t::detail, help_w) + 46 : 0, stats_h = stats.empty() ? 0 : 46 + line * stats.size();
        if (around + smallest + stats_h + toggle_h > room) { toggle = nullptr; toggle_h = 0; }
        if (around + smallest + stats_h > room) stats_h = 0;
        const float eye_h = std::clamp(room - around - stats_h - toggle_h, smallest, eye * .96F), height = around + eye_h + stats_h + toggle_h;
        panel({x, y, width, height});
        mark(page, x + 27, y + 28, 11, color, t::surface);
        canvas.text(L"One eye's view", t::section, {x + 42, y + 18, eye, 20}, t::text);
        draw_eye({x + 20 + (eye - eye_h / .96F) / 2, y + 52, eye_h / .96F, eye_h}, f, color, coverage, model_scale);
        const float at = y + 52 + eye_h + 12;
        if (warp) {
            const auto metric = [&](float row, const wchar_t* label, const std::wstring& value, std::uint32_t ink) {
                const float top = at + row * line;
                canvas.fill({x + 20, top + 5, 8, 8}, ink, 2);
                canvas.text(label, t::detail, {x + 36, top, eye - 110, line}, t::text);
                canvas.text(value, t::value, {x + 20, top, eye, line}, ink, Align::trailing);
            };
            const auto area_percent = [](float fraction) {
                return fraction > 0 && fraction < .00995F ? format(L"%.2f%%", fraction * 100) : percent(fraction);
            };
            metric(0, L"Focus area", area_percent(f.w * f.h), color);
            metric(1, L"Area before warp", area_percent(coverage * coverage), t::headset);
            metric(2, L"Model input size", area_percent(model_scale * model_scale), t::frame_gen);
        } else {
            const float number = canvas.text(percent(f.w * f.h), t::number, {x + 20, at, eye, 40}, color);
            canvas.text(page == Page::dlss5 && shown::whole_eye_residual(this->shown)
                ? L"of the eye receives DLSS 5 changes" : L"of the image is in the focus area", t::detail,
                {x + 30 + number, at + 4, eye - number - 10, 36}, t::muted, Align::leading, true);
        }
        canvas.text(note, t::detail, {x + 20, at + metrics_h, eye, note_h + 4}, t::muted, Align::leading, true);
        if (!outputs.empty()) {
            const float top = at + metrics_h + 12 + note_h;
            canvas.line(x + 20, top, x + width - 20, top, t::line, 1);
            canvas.text(L"Quad output per eye", t::strong, {x + 20, top + 8, eye, 22}, t::text);
            float row = top + 32;
            for (const auto& output : outputs) {
                canvas.text(output.label, t::detail, {x + 20, row, eye, line}, t::muted);
                const auto size = std::to_wstring(output.size.width) + L" × " + std::to_wstring(output.size.height);
                canvas.text(size, t::value,
                    {x + 20, row, eye, line}, color, Align::trailing);
                row += line;
            }
        }
        if (stats_h > 0) {
            float top = at + metrics_h + 12 + note_h + outputs_h;
            canvas.line(x + 20, top, x + width - 20, top, t::line, 1);
            canvas.text(L"Live measurements", t::strong, {x + 20, top + 10, eye, 22}, t::text);
            top += 34;
            for (const auto& stat : stats) {
                const bool part = stat.label.starts_with(' ');
                const bool model_texture = warp && stat.label == "Model works at";
                const auto label = model_texture ? L"DLSS-NR model texture"
                    : wide(part ? std::string_view(stat.label).substr(2) : stat.label);
                canvas.text(label, t::detail, {x + (part ? 32 : 20), top, eye, line}, t::muted);
                canvas.text(wide(stat.value), t::value, {x + 20, top, eye, line}, part ? t::text : model_texture ? t::frame_gen : color, Align::trailing);
                top += line;
            }
        }
        if (!toggle) return false;
        const Rect row{x, y + height - toggle_h - 4, width, toggle_h};
        canvas.line(x + 20, row.y, row.right() - 20, row.y, t::line, 1);
        canvas.text(toggle->label, t::strong, {x + 20, row.y + 10, help_w, 24}, t::text);
        canvas.text(toggle->help, t::detail, {x + 20, row.y + 34, help_w, toggle_h - 34}, t::muted, Align::leading, true);
        switch_control(toggle->key, row.right() - 20, row.y + toggle_h / 2, is_on(this->shown, toggle->key), row, [this, toggle] { set_row(*toggle, !is_on(this->shown, toggle->key)); });
        return true;
    }

    // ---- Rows ----
    void set_row(const Row& row, double value) {
        for (const auto& option : row.options)
            if (option.value == value && !option_enabled(option, this->shown)) return;
        if (row.view) { // A role, which belongs to one view of the running game.
            for (auto& view : this->status.views) {
                if (view.number != row.view || view.role == static_cast<int>(value)) continue;
                view.role = static_cast<int>(value);
                send("quad_assign", this->status.quad_session + ' ' + std::to_string(view.number) + ' ' + std::to_string(view.role) + ' ' + view.id + ' ' + view.generation);
            }
            return;
        }
        if (!row.write) { set_value(row.key, value); return; }
        const auto before = this->shown;
        auto after = before;
        row.write(after, static_cast<int>(value));
        for (const auto& [key, changed] : after) {
            const bool explicit_fg_type = (key == parts::center && std::string_view(row.key) == "FgCenterMethod.type") ||
                (key == parts::periphery && std::string_view(row.key) == "FgPeripheralMethod.type");
            if (value_of(explicit_fg_type ? this->values : before, key) != changed) set_value(key.c_str(), changed);
        }
    }
    bool just_pressed(const std::string& id, std::uint64_t within = 2000) { return this->pressed == id && GetTickCount64() - this->pressed_at < within; }
    void note_press(const std::string& id) { this->pressed = id; this->pressed_at = GetTickCount64(); redraw(); }
    void step_choice(const Row& row, int direction) {
        const auto options = offered(row, this->shown, this->game_dlss);
        const auto count = static_cast<std::ptrdiff_t>(options.size());
        for (std::ptrdiff_t i = 0; i < count; ++i) {
            if (options[i].value != row_value(row, this->shown)) continue;
            for (auto next = i + direction; next >= 0 && next < count; next += direction) {
                if (!option_enabled(options[next], this->shown)) continue;
                set_row(row, options[next].value);
                return;
            }
            return;
        }
    }
    // Few short options are shown side by side, others in a list. 0: a list.
    float segment_width(std::span<const Option> options) {
        if (options.size() > 4) return 0;
        float width{};
        for (const auto& option : options) width = std::max(width, canvas.measure(option.label, t::value) + 24);
        return width * options.size() <= 350 ? width : 0;
    }
    void draw_choice(const Row& row, float right, float middle) {
        const double value = row_value(row, this->shown);
        const auto options = offered(row, this->shown, this->game_dlss);
        const std::string_view key=row.key;
        const bool can_keep_optiflow=(key=="FgCenterMethod.type"&&is_on(shown,fact::fg_center_fallback))||
            (key=="FgPeripheralMethod.type"&&is_on(shown,fact::fg_periphery_fallback));
        if (const float each = can_keep_optiflow?0.f:segment_width(options); each > 0) {
            const float width = each * options.size();
            const Rect track{right - width, middle - t::control_height / 2, width, t::control_height};
            canvas.fill(track, t::raised, t::control_radius);
            // The keyboard stops here once; the pointer reaches the parts, added later.
            add_hit({track, row.key, {}, {}, [this, &row](int d) { step_choice(row, d); }, true});
            for (std::size_t i = 0; i < options.size(); ++i) {
                const Rect part{track.x + each * i, track.y, each, track.h};
                const bool enabled = option_enabled(options[i], this->shown);
                const bool chosen = enabled && options[i].value == value;
                if (chosen) canvas.fill(part.inset(3, 3), this->tint, t::control_radius - 2);
                else if (enabled && over(part)) canvas.fill(part.inset(3, 3), t::raised_hover, t::control_radius - 2);
                canvas.text(options[i].label, t::value, part, chosen ? t::on_accent : enabled ? t::text : t::disabled, Align::center);
                if (enabled)
                    this->hits.push_back({part, {}, [this, &row, to = options[i].value] { this->focus = row.key; set_row(row, to); }, {}, {}, true});
            }
            return;
        }
        const Rect box{right - 280, middle - t::control_height / 2, 280, t::control_height};
        canvas.fill(box, over(box) ? t::raised_hover : t::raised, t::control_radius);
        canvas.text(option_text(options, value), t::value, {box.x + 12, box.y, box.w - 40, box.h}, t::text);
        chevron(box.right() - 17, middle, t::muted, true);
        add_hit({box, row.key, [this, &row, box, options] { this->popup = {&row, options, box, -1}; redraw(); }, {}, [this, &row](int d) { step_choice(row, d); }, true});
    }
    void draw_slider(const Row& row, float right, float middle) {
        const double value = value_of(this->shown, row.key);
        const Rect track{right - 280, middle - 2, 206, 4};
        const float share = std::clamp(static_cast<float>(value - row.low) / (row.high - row.low), 0.F, 1.F), knob = track.x + track.w * share;
        const Rect area{track.x - 10, middle - 17, track.w + 20, 34};
        const auto to_step = [this, &row](double v) { return std::clamp<double>(std::round(v / row.step) * row.step, row.low, row.high); };
        // Offsets grow from zero, everything else from the left.
        const float origin = row.low < 0 ? track.x + track.w * -row.low / (row.high - row.low) : track.x;
        canvas.fill(track, t::switch_off, 2);
        canvas.fill({std::min(origin, knob), track.y, std::abs(knob - origin), track.h}, this->tint, 2);
        canvas.circle(knob, middle, this->dragging == row.key || over(area) ? 9.F : 8.F, this->tint);
        canvas.circle(knob, middle, 3, t::on_accent);
        canvas.text(slider_text(row, value), t::value, {right - 62, middle - 12, 62, 24}, t::text, Align::trailing);
        add_hit({area, row.key, {},
            [this, &row, track, to_step](float x) { set_value(row.key, to_step(row.low + (row.high - row.low) * std::clamp((x - track.x) / track.w, 0.F, 1.F))); },
            [this, &row, to_step](int d) { set_value(row.key, to_step(value_of(this->shown, row.key) + d * row.step)); }, true});
    }
    void rule(float x, float y, float width, Color color) {
        canvas.fill({x, y - 2, width, 2}, color);
        canvas.fill({x, y + 2, width, 1}, {color.rgb, color.alpha * .5F});
    }
    std::wstring row_help(const Row& row) {
        std::wstring help = row.help;
        if (row.key && is_on(shown,fact::fg_using_optiflow)) {
            const std::string_view key=row.key;
            const bool center=key=="FgCenterMethod.type"&&is_on(shown,fact::fg_center_fallback);
            const bool periphery=key=="FgPeripheralMethod.type"&&is_on(shown,fact::fg_periphery_fallback);
            if(center||periphery) return option_text(row.options,parts::fg_type(method_of(values,center?parts::center:parts::periphery)))+
                L" is saved. Select Optiflow to keep using it.";
        }
        if (row.kind == RowKind::button && !this->status.reachable) help += (help.empty() ? L"" : L" ") + std::wstring(L"Needs the game running.");
        return help;
    }
    std::wstring row_text(const Row& row) {
        if (!row.options.empty()) return option_text(row.options, row_value(row, this->shown));
        const std::string_view key = row.key;
        std::string text = key == "@quad_status" ? this->status.quad_state : key == "@calibration" ? this->status.calibration : std::string{};
        for (const auto& view : this->status.views) if (view.number == row.view) text = view.name;
        return text.empty() ? L"Not known yet" : wide(text);
    }
    void draw_row_button(const Row& row, float right, float middle) {
        const std::string id = row.key;
        const std::wstring label = row.button;
        const float w = button_width(label);
        button(id, {right - w, middle - t::control_height / 2, w, t::control_height}, just_pressed(id) ? L"Done" : label, false,
            [this, id] { send(id.substr(0, id.find('#'))); note_press(id); }, true, this->status.reachable);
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
                if (&row == elsewhere || !is_shown(row, this->shown, this->game_dlss)) continue;
                const auto help = row_help(row);
                const float height = row.kind == RowKind::note ? canvas.measure_height(row.label, t::detail, text_room(row)) + 24
                    : !help.empty() ? canvas.measure_height(help, t::detail, text_room(row)) + 46
                    : row.kind == RowKind::info ? std::max(44.F, canvas.measure_height(row_text(row), t::value, 330) + 24) : row.kind == RowKind::fold ? 46.F : 54.F;
                placed.push_back({&row, height});
                total += height;
            }
            if (placed.empty()) continue;
            if (heading && std::wstring_view(heading->label) != info(this->open_page).name) { // The title says it already.
                if (this->jump == heading->label) { this->scroll += y - viewport.y - 12; this->jump.clear(); redraw(); }
                sparkle(x + 7, y + 22, 8, t::cream);
                const float label = canvas.text(heading->label, t::section, {x + 22, y + 12, width, 20}, t::text);
                rule(x + label + 34, y + 22, width - label - 34, color);
                y += 42;
            }
            panel({x, y, width, total});
            for (const auto& [placed_row, height] : placed) {
                const auto& row = *placed_row;
                const float middle = y + height / 2, right = x + width - pad, room = text_room(row);
                if (&row != placed.front().row) canvas.line(x + pad, y, right, y, t::line, 1);
                if (row.kind == RowKind::note) canvas.text(row.label, t::detail, {x + pad, y + 12, room, height}, t::muted, Align::leading, true);
                else if (row.kind == RowKind::fold) {
                    const Rect line{x, y, width, height};
                    const bool open = this->folds.contains(row.key), hot = over(line);
                    chevron(x + pad + 5, middle, hot ? t::text : color, open);
                    canvas.text(row.label, t::strong, {x + pad + 20, middle - 12, room, 24}, hot ? t::text : color);
                    add_hit({line, row.key, [this, &row] { if (!this->folds.erase(row.key)) this->folds.insert(row.key); redraw(); }, {}, {}, true});
                } else {
                    const auto help = row_help(row);
                    canvas.text(row.label, t::strong, {x + pad, !help.empty() ? y + 10 : middle - 12, room, 24}, t::text);
                    if (!help.empty()) canvas.text(help, t::detail, {x + pad, y + 34, room, height - 34}, t::muted, Align::leading, true);
                    if (row.kind == RowKind::toggle)
                        switch_control(row.key, right, middle, row_value(row, this->shown) != 0, {x, y, width, height}, [this, &row] { set_row(row, row_value(row, this->shown) == 0); });
                    else if (row.kind == RowKind::info) {
                        const auto text = row_text(row);
                        const float text_h = canvas.measure_height(text, t::value, 330);
                        canvas.text(text, t::value, {right - 330, middle - text_h / 2, 330, text_h + 2}, t::muted, Align::trailing, true);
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
        if (sure) canvas.text(std::wstring(L"Puts everything on ") + page.name + L" back to its default.", t::detail, {x, y + 8, width - w - 16, 20}, t::warning);
        button("reset", {x + width - w, y, w, t::control_height}, label, sure, [this, which = page.page, sure] {
            if (!sure) { note_press("reset"); return; }
            send(which == Page::upscaling ? "defaults_sr" : which == Page::frame_gen ? "defaults_fg" : which == Page::dlss5 ? "defaults_nr" : "defaults_gaze");
            note_press("reset-done");
        }, true);
        return y + t::control_height + 10;
    }

    // ---- Parts of pages ----
    const PageInfo& info(Page page) { return page == Page::upscaling && !this->game_dlss ? focus_page : pages[static_cast<int>(page)]; }
    float draw_header(const PageInfo& page, float x, float y, float width) {
        const Rect card{x, y, width, 104};
        badge(card, page.block);
        sparkle(card.right() - 62, y + 44, 19, t::cream);
        pixels(card.right() - 32, y + 72, 5, t::cream);
        mark(page.page, x + 33, y + 39, 14, t::cream, page.block);
        canvas.text(page.name, t::hero, {x + 52, y + 20, width - 150, 38}, t::text);
        canvas.text(page.summary, t::strong, {x + 24, y + 63, width - 120, 22}, t::text);
        badge_finish(card);
        return card.bottom() + 14;
    }
    // The last minute: the game's frames solid, frames added for the headset above them.
    void draw_rates(const Rect& r) {
        constexpr std::size_t count = 60;
        float top = 30;
        for (const auto& [game, headset] : this->rates) top = std::max({top, game, headset});
        const float step = r.w / count;
        for (std::size_t i = 0; i < this->rates.size(); ++i) {
            const auto& [game, headset] = this->rates[i];
            const float x = r.x + step * (count - this->rates.size() + i), game_h = r.h * game / top, headset_h = r.h * std::max(game, headset) / top;
            if (headset_h > game_h + .5F) canvas.fill({x, r.bottom() - headset_h, step - 1, headset_h - game_h}, {t::frame_gen, .75F});
            canvas.fill({x, r.bottom() - game_h, step - 1, game_h}, t::accent);
        }
        canvas.fill({r.x, r.bottom(), r.w, 2}, t::line);
    }
    // Takes up frame_rate_height().
    static constexpr float frame_rate_chart = 84;
    float frame_rate_height(float width) {
        return this->rates.empty() ? 62 + canvas.measure_height(no_rates, t::detail, width) : 104 + frame_rate_chart;
    }
    void draw_frame_rate(float x, float y, float width) {
        canvas.text(L"Frame rate", t::section, {x, y + 16, width, 18}, t::text);
        if (this->rates.empty()) { canvas.text(no_rates, t::detail, {x, y + 40, width, 60}, t::muted, Align::leading, true); return; }
        const auto stat = [&](float at, const wchar_t* label, double fps, std::uint32_t color) {
            const float w = canvas.text(format(L"%.0f", fps), t::number, {at, y + 38, width / 2, 36}, color);
            canvas.text(label, t::detail, {at + w + 8, y + 46, width / 2 - w, 24}, t::muted);
        };
        stat(x, L"game", this->rates.back().first, t::accent);
        if (this->rates.back().second > 0) stat(x + width / 2, L"headset", this->rates.back().second, t::frame_gen);
        draw_rates({x, y + 84, width, frame_rate_chart - 8});
    }
    float draw_focus_card(float x, float y, float width) {
        const auto f = this->focus_area(Page::upscaling);
        const Rect card{x, y, width, 166};
        const bool hot = this->over(card);
        this->panel(card, hot ? t::raised : t::surface);
        this->draw_eye({x + 18, y + 18, 136, 130}, f, !this->game_dlss || is_on(this->shown, "Enabled") ? t::upscaling : t::muted);
        const float at = x + 172, room = width - 190;
        const auto* title = canvas.measure(L"Focus area", t::section) <= room ? L"Focus area" : L"Focus";
        canvas.text(title, t::section, {at, y + 20, room, 18}, t::text);
        canvas.text(percent(f.w * f.h), t::number, {at, y + 46, room, 36}, t::accent);
        canvas.text(f.follows ? L"of the image, following your eyes" : L"of the image, in a fixed place", t::detail, {at, y + 86, room, 52}, t::muted, Align::leading, true);
        this->add_hit({card, "focus-card", [this] { go(Page::upscaling, L"Focus area"); }, {}, {}, true}, t::radius);
        return card.bottom();
    }
    // Says what is left out in a game without DLSS, and brings it back on request.
    float draw_no_dlss(bool show_all, std::function<void(bool)> choose, float x, float y, float width) {
        const std::wstring text = show_all ? L"Options that need the game's own DLSS are shown anyway. They do nothing unless the game runs DLSS."
            : is_on(shown, fact::native_vr) ? L"Upscaling and game DLSS 5 need a compatible game DLSS path. Headset settings are available."
            : L"Showing Universal DLSS 5 and optical-flow Frame Gen, which work without it.";
        const float text_h = canvas.measure_height(text, t::detail, width - 40), at = y + 52 + text_h;
        panel({x, y, width, 100 + text_h}, t::warning_surface);
        canvas.text(L"No DLSS found in this game", t::strong, {x + 20, y + 12, width - 40, 22}, t::warning);
        canvas.text(text, t::detail, {x + 20, y + 36, width - 40, text_h + 4}, t::text, Align::leading, true);
        canvas.line(x + 20, at, x + width - 20, at, t::line, 1);
        canvas.text(L"Show game-DLSS options anyway", t::strong, {x + 20, at + 12, width - 100, 24}, t::text);
        this->tint = t::accent;
        switch_control("show-all", x + width - 20, at + 24, show_all, {x, at, width, 48}, [choose = std::move(choose), show_all] { choose(!show_all); });
        return y + 118 + text_h;
    }
    // Returns where the tabs end. In a narrow window they move together, then lose their marks.
    float draw_tabs(float x, float room) {
        float names{};
        float count{};
        for (const auto& listed : pages) if (page_available(listed.page)) {
            names += canvas.measure(info(listed.page).name, t::tab);
            ++count;
        }
        const bool marks = names + count * (19 + 14) <= room;
        const float before = marks ? 19.F : 0.F, between = std::clamp((room - names) / count - before, 10.F, 24.F);
        for (const auto& listed : pages) {
            if (!page_available(listed.page)) continue;
            const auto& page = this->info(listed.page);
            const float w = canvas.measure(page.name, t::tab) + before;
            const Rect r{x - between / 3, 14, w + between * 2 / 3, 38};
            const bool chosen = this->open_page == page.page;
            if (marks) this->mark(page.page, x + 6, r.y + r.h / 2, 11, page.color, t::background);
            canvas.text(page.name, t::tab, {x + before, r.y, w, r.h}, chosen || this->over(r) ? t::text : t::muted);
            if (chosen) canvas.fill({x, t::topbar_height - 4, w, 4}, page.color);
            this->add_hit({r, "tab-" + std::to_string(static_cast<int>(page.page)), [this, to = page.page] { go(to); }});
            x += w + between;
        }
        return x;
    }
    std::vector<Tile> tiles(Page page) {
        const auto& v = this->shown;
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
            nr_found() ? Tile{L"Applied to", chosen("NrProcessingOrder", choices::nr_location), L""}
                : Tile{L"File needed", L"Download it once for all games", L"", true, [this] { go(Page::dlss5); }},
            {L"Look", chosen("NrStyle", choices::nr_style) + L" style\nIntensity " + percent(value_of(v, "NrIntensity")), L"Look"},
            {L"Speed", L"Working scale " + percent(value_of(v, "NrWorkingScale")) + (shown::warped(v) ? L"\nWarp around gaze" :
                shown::four_tiles(v) ? L"\nFocus + periphery" : shown::nr_foveated(v) ? L"\nFocus only" : L"\nWhole image"), L"Speed"}};
        default: return {
            {L"Focus follows", value_of(v, "CenterMode") != 0 ? chosen("CenterMode", choices::center_mode) + L"\nSmoothing " + format(L"%.0f ms", value_of(v, "GazeSmoothingMs"))
                : std::wstring(L"Nothing, it stays in place"), L""},
            {L"Eye alignment", is_on(v, "AutoStereoAlignment") ? L"Automatic" : L"Set by hand", L""},
            {L"Overlay", chosen("PerformanceOverlay", choices::overlay), L"", false, [this] { go(Page::diagnostics, L"Performance overlay"); }}};
        }
    }
    float draw_section(Page page, float x, float y, float width) {
        const auto& section = info(page);
        const bool on = !section.key || is_on(this->shown, section.key);
        mark(page, x + 8, y + 12, 12, section.color, t::background);
        const float label = canvas.text(section.name, t::section, {x + 24, y + 2, width, 20}, t::text);
        float line_end = x + width;
        if (section.key) {
            // A running game says what it is really doing.
            const auto& live = page == Page::frame_gen ? this->status.frame_gen : page == Page::dlss5 ? this->status.dlss5 : std::string{};
            const std::wstring state = !on ? L"Off" : this->status.reachable && !live.empty() ? wide(live) : L"On";
            const float state_w = std::min(canvas.measure(state, t::badge), width * .5F);
            const Rect area{x + width - t::switch_width - state_w - 16, y - 2, t::switch_width + state_w + 16, 28};
            canvas.text(state, t::badge, {area.x + 4, y + 2, state_w + 2, 20}, on ? section.color : t::muted);
            this->tint = section.color;
            switch_control(std::string("section-") + section.key, x + width, y + 12, on, area, [this, key = section.key, on] { set_value(key, !on); });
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
                [this, page, heading = tile.heading, click = tile.click] { if (click) click(); else go(page, heading); }, {}, {}, true}, t::radius);
        }
        return y + (tile_h + gap) * ((all.size() + columns - 1) / columns) + 10;
    }
    float draw_title(const wchar_t* title, float x, float y, float width) {
        sparkle(x + 8, y + 12, 8, t::cream);
        const float label = canvas.text(title, t::section, {x + 23, y + 2, width, 20}, t::text);
        rule(x + 36 + label, y + 12, width - 36 - label, t::cream);
        return y + 34;
    }
    float draw_restore(float x, float y, float width) {
        const bool sure = just_pressed("restore", 5000);
        const std::wstring label = sure ? L"Press again to restore" : just_pressed("restore-done") ? L"Done" : L"Restore all defaults";
        const std::wstring text = sure ? L"Every Cheeky setting of this game goes back to its default." : L"Every page of this game, not only one.";
        y = draw_title(L"Start over", x, y, width);
        const float w = button_width(label), room = width - w - 56, text_h = canvas.measure_height(text, t::detail, room), height = std::max(62.F, text_h + 28);
        panel({x, y, width, height});
        canvas.text(text, t::detail, {x + 20, y + (height - text_h) / 2, room, text_h + 4}, sure ? t::warning : t::muted, Align::leading, true);
        button("restore", {x + width - w - 18, y + (height - t::control_height) / 2, w, t::control_height}, label, sure, [this, sure] {
            if (!sure) { note_press("restore"); return; }
            for (const auto* group : {"defaults_sr", "defaults_fg", "defaults_nr", "defaults_gaze", "defaults_overlay"}) send(group);
            note_press("restore-done");
        }, true);
        return y + height + 18;
    }
    // The numbers of the headset overlay's Full card.
    float draw_dashboard(bool running, float x, float y, float width) {
        namespace card = cheeky::performance_card;
        using card::RunState;
        y = draw_title(L"Live performance", x, y, width);
        if (!this->status.performance) {
            const std::wstring text = this->status.reachable ? L"Waiting for the game's first numbers. They come once it draws in the headset."
                : running ? L"The game is running, but Cheeky in it is not answering yet." : L"Start the game to see its frame rate, GPU load and memory here.";
            const float text_h = canvas.measure_height(text, t::detail, width - 40);
            panel({x, y, width, text_h + 30});
            canvas.text(text, t::detail, {x + 20, y + 14, width - 40, text_h + 4}, t::muted, Align::leading, true);
            return y + text_h + 48;
        }
        const auto& n = *this->status.performance;
        const auto& load = n.load;
        const float pad = 20, room = width - 2 * pad, left = x + pad;
        const auto ms = [this](double value) { return value > 0 ? format(L"%.1f ms", value) : std::wstring{}; };
        const auto gb = [this](std::uint64_t bytes) { return bytes / 1073741824.0; };
        const auto heat = [this](double percent) { return percent >= 95 ? t::danger : percent >= 85 ? t::accent : t::text; };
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
    float draw_details_switch(float x, float y, float width) {
        const std::wstring text = L"Every resolution, GPU time and counter Cheeky has, further down this page.";
        const float room = width - t::switch_width - 64, height = canvas.measure_height(text, t::detail, room) + 46;
        panel({x, y, width, height});
        canvas.text(L"Show detailed stats", t::strong, {x + 20, y + 10, room, 24}, t::text);
        canvas.text(text, t::detail, {x + 20, y + 34, room, height - 34}, t::muted, Align::leading, true);
        this->tint = info(Page::diagnostics).color;
        switch_control("details", x + width - 20, y + height / 2, this->show_details, {x, y, width, height}, [this] { set_details(!this->show_details); });
        return y + height + 18;
    }
    // Each group goes where there is more room.
    float draw_details(float x, float y, float width) {
        if (!this->show_details) return y;
        if (this->status.details.empty()) {
            panel({x, y, width, 50});
            canvas.text(L"The stats show up here while the game runs.", t::detail, {x + 20, y + 14, width - 40, 22}, t::muted);
            return y + 68;
        }
        const std::size_t columns = width >= 720 ? 2 : 1;
        const float each = (width - 24 * (columns - 1)) / columns, room = each - 40;
        float ends[]{y, y};
        for (const auto& group : this->status.details) {
            const std::size_t column = columns == 2 && ends[1] < ends[0] ? 1 : 0;
            const float left = x + (each + 24) * column, label_w = room * .52F, value_w = room - label_w - 10;
            float top = ends[column];
            const auto note = wide(group.note);
            const float note_h = note.empty() ? 0 : canvas.measure_height(note, t::detail, room) + 10;
            struct Line { std::wstring label, value; float indent, height; };
            std::vector<Line> lines;
            float height = 22 + note_h;
            for (const auto& stat : group.stats) {
                const bool part = stat.label.starts_with(' ');
                Line line{wide(part ? std::string_view(stat.label).substr(2) : stat.label), wide(stat.value), part ? 12.F : 0.F, 0};
                line.height = std::max(canvas.measure_height(line.label, t::detail, label_w - line.indent), canvas.measure_height(line.value, t::detail, value_w)) + 5;
                height += line.height;
                lines.push_back(std::move(line));
            }
            ends[column] = top + 34 + height + 18;
            if (ends[column] < viewport.y || top > viewport.bottom()) continue;
            top = draw_title(wide(group.title).c_str(), left, top, each);
            panel({left, top, each, height});
            top += 12;
            if (note_h > 0) canvas.text(note, t::detail, {left + 20, top, room, note_h}, t::muted, Align::leading, true);
            top += note_h;
            for (const auto& line : lines) {
                canvas.text(line.label, t::detail, {left + 20 + line.indent, top, label_w - line.indent, line.height}, t::muted, Align::leading, true);
                canvas.text(line.value, t::detail, {left + 20 + room - value_w, top, value_w, line.height}, t::text, Align::trailing, true);
                top += line.height;
            }
        }
        return std::max(ends[0], ends[1]);
    }
    // A page of settings, with the picture of one eye's view beside it where there is room.
    float preview_width(float column) const { return column >= 860 && this->open_page != Page::overview && this->open_page != Page::diagnostics ? 300.F : 0.F; }
    float settings_width(float column) const { const float preview = preview_width(column); return preview > 0 ? column - preview - 24 : std::min(column, 820.F); }
    float draw_settings(float x, float y, float column, const std::function<float(float x, float y, float width)>& card = {}) {
        const auto& page = info(this->open_page);
        const float preview_w = preview_width(column), width = settings_width(column);
        y = draw_header(page, x, y, width);
        if (card) y = card(x, y, width);
        const auto* beside = view_toggle(page);
        // Stays while the rows scroll.
        if (preview_w <= 0 || !draw_preview(page.page, x + width + 24, viewport.y + 24, preview_w, viewport.h - 40, beside)) beside = nullptr;
        y = draw_rows(page.rows(), beside, page.color, x, y, width);
        y = draw_reset(page, x, y, width);
        this->jump.clear();
        return y;
    }
    // After everything on the page, which ended at `bottom`.
    void finish_page(float bottom) {
        this->scroll_max = std::max(0.F, bottom + this->scroll + 24 - viewport.bottom());
        if (this->scroll > this->scroll_max) { this->scroll = this->scroll_max; redraw(); }
    }
    void draw_scrollbar() {
        if (this->scroll_max <= 0) return;
        const float thumb = std::max(36.F, viewport.h * viewport.h / (viewport.h + this->scroll_max));
        canvas.fill({viewport.right() - 8, viewport.y + (viewport.h - thumb) * this->scroll / this->scroll_max, 4, thumb}, t::switch_off, 2);
    }
    void draw_failure(float x, float bottom, float width) {
        if (!this->failed || this->message.empty()) return;
        const auto text = wide(this->message);
        const float height = canvas.measure_height(text, t::detail, width - 40) + 20;
        const Rect box{x, bottom - height, width, height};
        canvas.fill(box, t::raised, t::radius);
        canvas.stroke(box, t::danger, 1, t::radius);
        canvas.text(text, t::detail, {x + 20, box.y + 10, width - 40, height}, t::danger, Align::leading, true);
    }

    // ---- Lists of choices ----
    Rect popup_area() {
        const float height = this->popup.options.size() * 32.F + 12, below = this->popup.anchor.bottom() + 4;
        return {this->popup.anchor.x, std::max(8.F, std::min(below, canvas.height() - 8 - height)), this->popup.anchor.w, height};
    }
    int popup_item(float x, float y) {
        const auto r = popup_area();
        return r.contains(x, y) ? std::clamp(static_cast<int>((y - r.y - 6) / 32), 0, static_cast<int>(this->popup.options.size()) - 1) : -1;
    }
    void draw_popup() {
        if (!this->popup.row) return;
        const auto r = popup_area();
        canvas.fill({r.x - 1, r.y + 3, r.w + 2, r.h}, {0x000000, .45F}, t::radius);
        canvas.fill(r, t::raised, t::radius);
        canvas.stroke(r, t::border, 1, t::radius);
        for (std::size_t i = 0; i < this->popup.options.size(); ++i) {
            const auto& option = this->popup.options[i];
            const Rect item{r.x + 6, r.y + 6 + 32 * i, r.w - 12, 32};
            const bool enabled = option_enabled(option, this->shown);
            if (enabled && static_cast<int>(i) == this->popup.hover) canvas.fill(item, t::raised_hover, 4);
            const bool chosen = this->popup.pick ? option.value == this->popup.current : option.value == row_value(*this->popup.row, this->shown);
            canvas.text(option.label, t::value, {item.x + 10, item.y, item.w - 20, item.h},
                !enabled ? t::disabled : chosen ? this->tint : t::text);
        }
    }
    void choose_popup(int item) {
        const auto list = std::move(this->popup);
        this->popup = {};
        if (item >= 0 && option_enabled(list.options[item], this->shown)) {
            if (list.pick) list.pick(list.options[item].value);
            else if (list.row) set_row(*list.row, list.options[item].value);
        }
        redraw();
    }

    // ---- Pointer and keyboard ----
    const Hit* hit_at(float x, float y) {
        const bool in_view = viewport.contains(x, y);
        for (auto hit = this->hits.rbegin(); hit != this->hits.rend(); ++hit)
            if (hit->area.contains(x, y) && (!hit->scrolls || in_view) && (hit->click || hit->drag)) return &*hit;
        return nullptr;
    }
    const Hit* focused_hit() {
        for (const auto& hit : this->hits) if (!hit.id.empty() && hit.id == this->focus) return &hit;
        return nullptr;
    }
    void press(float x, float y) {
        this->keyboard = false;
        redraw();
        if (this->popup.row) { choose_popup(popup_item(x, y)); return; }
        const auto* found = hit_at(x, y);
        if (!found) return;
        const Hit hit = *found; // Acting on it can open a dialog, which redraws and replaces the list.
        this->focus = hit.id;
        if (!hit.drag) { hit.click(); return; }
        this->dragging = hit.id;
        hit.drag(x);
    }
    void move_focus(int direction) {
        std::vector<const Hit*> stops;
        for (const auto& hit : this->hits) if (!hit.id.empty()) stops.push_back(&hit);
        if (stops.empty()) return;
        const auto count = static_cast<std::ptrdiff_t>(stops.size());
        const auto at = std::find_if(stops.begin(), stops.end(), [this](const Hit* hit) { return hit->id == this->focus; });
        const auto& target = *stops[at == stops.end() ? (direction > 0 ? 0 : count - 1) : (at - stops.begin() + direction + count) % count];
        this->focus = target.id; this->keyboard = true;
        if (target.scrolls) { // Bring it into view.
            const float top = viewport.y + 20, bottom = viewport.bottom() - 20;
            if (target.area.y < top) this->scroll -= top - target.area.y;
            else if (target.area.bottom() > bottom) this->scroll += target.area.bottom() - bottom;
            this->scroll = std::clamp(this->scroll, 0.F, this->scroll_max);
        }
        redraw();
    }
    bool popup_key(WPARAM key) {
        const int last = static_cast<int>(this->popup.options.size()) - 1;
        switch (key) {
        case VK_ESCAPE: choose_popup(-1); return true;
        case VK_RETURN: case VK_SPACE: choose_popup(this->popup.hover); return true;
        case VK_DOWN: case VK_UP: {
            const int direction = key == VK_DOWN ? 1 : -1;
            for (int i = std::clamp(this->popup.hover + direction, 0, last); i >= 0 && i <= last; i += direction) {
                if (!option_enabled(this->popup.options[i], this->shown)) continue;
                this->popup.hover = i;
                redraw();
                break;
            }
            return true;
        }
        default: return false;
        }
    }
    bool key_down(WPARAM key, bool shift = false) {
        if (this->popup.row) return popup_key(key);
        const auto* found = focused_hit();
        const Hit hit = found ? *found : Hit{};
        switch (key) {
        case VK_TAB: move_focus(shift ? -1 : 1); return true;
        case VK_LEFT: case VK_RIGHT: this->keyboard = true; if (hit.adjust) hit.adjust(key == VK_LEFT ? -1 : 1); redraw(); return true;
        case VK_RETURN: case VK_SPACE: this->keyboard = true; if (hit.click) hit.click(); redraw(); return true;
        case VK_PRIOR: case VK_NEXT: case VK_HOME: case VK_END: {
            const float page = viewport.h - 60;
            this->scroll = key == VK_HOME ? 0 : key == VK_END ? this->scroll_max : std::clamp(this->scroll + (key == VK_NEXT ? page : -page), 0.F, this->scroll_max);
            redraw();
            return true;
        }
        default: return false;
        }
    }
};
}
