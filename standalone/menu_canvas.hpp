#pragma once
// Draws Cheeky's pages with Dear ImGui, so they work wherever the menu does:
// DX11, DX12 and Vulkan, on the desktop and in the headset. One per ImGui
// context; its typefaces, wear and logo live in that context's font atlas.
#include "../companion/ui/surface.hpp"
#include <imgui.h>
#include <array>
#include <string>
#include <vector>

namespace cheeky::standalone {
class MenuCanvas final : public cheeky::companion::ui::Surface {
public:
    using Rect = cheeky::companion::ui::Rect;
    using Color = cheeky::companion::ui::Color;
    using Align = cheeky::companion::ui::Align;
    using TypeStyle = cheeky::companion::ui::tokens::TypeStyle;

    // Inside the current ImGui window. `scale`: pixels per unit.
    void begin(ImDrawList*, ImVec2 origin, ImVec2 size, float scale);

    ImVec2 at(float x, float y) const { return {origin_.x + x * scale_, origin_.y + y * scale_}; } // In pixels.
    float width() const override { return size_.x / scale_; }
    float height() const override { return size_.y / scale_; }
    void fill(const Rect&, Color, float radius = 0) override;
    void stroke(const Rect&, Color, float width, float radius = 0) override;
    void line(float x0, float y0, float x1, float y1, Color, float width) override;
    void circle(float cx, float cy, float radius, Color) override;
    void ring(float cx, float cy, float radius, Color, float width) override;
    void polygon(std::initializer_list<D2D1_POINT_2F>, Color) override;
    void wear(const Rect&, float strength, Color ink) override;
    void logo(const Rect&) override;
    void picture(const std::shared_ptr<const cheeky::companion::ui::Picture>&, const Rect&, float, float) override {} // Only the app shows games' icons.
    void push_clip(const Rect&) override;
    void pop_clip() override;
    float text(const std::wstring&, const TypeStyle&, const Rect&, Color, Align = Align::leading, bool wrap = false) override;
    float measure(const std::wstring&, const TypeStyle&) override;
    float measure_height(const std::wstring&, const TypeStyle&, float width) override;

private:
    struct Face { ImFont* font{}; float ascent{1}, descent{.25F}; }; // For a size of 1.
    struct Type { ImFontBaked* glyphs{}; float size{}, tracking{}, digit{}; const Face* face{}; }; // In pixels. digit: width of every digit, or 0.
    struct Line { std::size_t from{}, to{}; float width{}; };

    void load();
    Type type(const TypeStyle&);
    static float advance(const Type&, wchar_t);
    // Into lines_, from upper- or mixed-case text in text_. Pixels.
    void layout(const std::wstring&, const TypeStyle&, const Type&, float width, bool wrap);
    ImVec2 corner(float x, float y) const; // On whole pixels.
    void atlas_quad(ImVec2 from, ImVec2 to, ImVec2 uv0, ImVec2 uv1, ImU32);

    ImDrawList* draw_{};
    ImVec2 origin_{}, size_{};
    float scale_{1};
    std::array<Face, 6> faces_{};
    bool loaded_{};
    ImFontAtlasRectId wear_{ImFontAtlasRectId_Invalid}, logo_{ImFontAtlasRectId_Invalid};
    int logo_size_{};
    std::wstring text_;
    std::vector<Line> lines_;
};
}
