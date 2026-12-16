// What Cheeky's pages are drawn on: shapes and text in units of 1/96 inch. The
// Companion window draws with Direct2D, the menu in the game with ImGui.
//
// Adapted from Sim-QVFR, src/launcher/ui/canvas.h, Copyright (c) 2026 Williem3
// (https://github.com/Williem3/Sim-QVFR). See Sim-QVFR-LICENSE.md and
// ../THIRD-PARTY.txt. Changed for Cheeky: names, tokens, fewer functions.
#pragma once
#include "picture.hpp"
#include "tokens.hpp"
#include <d2d1.h>
#include <initializer_list>
#include <memory>
#include <string>

namespace cheeky::companion::ui {
struct Rect {
    float x{}, y{}, w{}, h{};
    float right() const { return x + w; }
    float bottom() const { return y + h; }
    bool contains(float px, float py) const { return px >= x && px < right() && py >= y && py < bottom(); }
    Rect inset(float dx, float dy) const { return {x + dx, y + dy, w - 2 * dx, h - 2 * dy}; }
    D2D1_RECT_F d2d() const { return D2D1::RectF(x, y, right(), bottom()); }
};
enum class Align { leading, center, trailing };
struct Color {
    std::uint32_t rgb{};
    float alpha{1};
    Color(std::uint32_t value, float a = 1) : rgb(value), alpha(a) {}
};


class Surface {
public:
    virtual ~Surface() = default;
    virtual float width() const = 0;
    virtual float height() const = 0;

    virtual void fill(const Rect&, Color, float radius = 0) = 0;
    virtual void stroke(const Rect&, Color, float width, float radius = 0) = 0; // Inside the rectangle.
    virtual void line(float x0, float y0, float x1, float y1, Color, float width) = 0;
    virtual void circle(float cx, float cy, float radius, Color) = 0;
    virtual void ring(float cx, float cy, float radius, Color, float width) = 0;
    virtual void polygon(std::initializer_list<D2D1_POINT_2F>, Color) = 0;
    // Worn print: grain, specks and fine cracks over everything drawn so far in the rectangle.
    virtual void wear(const Rect&, float strength, Color ink) = 0;
    virtual void logo(const Rect&) = 0; // Square.
    virtual void picture(const std::shared_ptr<const Picture>&, const Rect&, float alpha, float radius) = 0; // Square.
    virtual void push_clip(const Rect&) = 0;
    virtual void pop_clip() = 0;

    // Returns the drawn width. Wrapped text starts at the top, a single line is centered vertically.
    virtual float text(const std::wstring&, const tokens::TypeStyle&, const Rect&, Color, Align = Align::leading, bool wrap = false) = 0;
    virtual float measure(const std::wstring&, const tokens::TypeStyle&) = 0;
    virtual float measure_height(const std::wstring&, const tokens::TypeStyle&, float width) = 0;
};
}
