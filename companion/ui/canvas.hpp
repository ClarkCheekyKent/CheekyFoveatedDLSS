// Drawing for the companion window: Direct2D shapes and DirectWrite text in
// DIPs, with the bundled fonts. One Canvas per window.
//
// Adapted from Sim-QVFR, src/launcher/ui/canvas.h, Copyright (c) 2026 Williem3
// (https://github.com/Williem3/Sim-QVFR). See Sim-QVFR-LICENSE.md and
// ../THIRD-PARTY.txt. Changed for Cheeky: names, tokens, fewer functions.
#pragma once
#include "picture.hpp"
#include "tokens.hpp"
#include <Windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <wincodec.h>
#include <wrl/client.h>

namespace cheeky::companion::ui {
using Microsoft::WRL::ComPtr;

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

class Canvas {
public:
    bool initialize(HWND);
    void resize();          // WM_SIZE
    void set_dpi(UINT dpi); // WM_DPICHANGED
    float scale() const { return dpi_ / 96.F; }
    float width() const;
    float height() const;

    bool begin();
    void end(); // The target is recreated for the next frame if the device was lost.

    void fill(const Rect&, Color, float radius = 0);
    void stroke(const Rect&, Color, float width, float radius = 0); // Inside the rectangle.
    void line(float x0, float y0, float x1, float y1, Color, float width);
    void circle(float cx, float cy, float radius, Color);
    void ring(float cx, float cy, float radius, Color, float width);
    void polygon(std::initializer_list<D2D1_POINT_2F>, Color);
    // Worn print: grain, specks and fine cracks over everything drawn so far in the rectangle.
    void wear(const Rect&, float strength, Color ink);
    void logo(const Rect&); // Square.
    void picture(const std::shared_ptr<const Picture>&, const Rect&, float alpha, float radius); // Square.
    void push_clip(const Rect&);
    void pop_clip();

    // Returns the drawn width. Wrapped text starts at the top, a single line is centered vertically.
    float text(const std::wstring&, const tokens::TypeStyle&, const Rect&, Color, Align = Align::leading, bool wrap = false);
    float measure(const std::wstring&, const tokens::TypeStyle&);
    float measure_height(const std::wstring&, const tokens::TypeStyle&, float width);

private:
    struct Font {
        std::wstring name;
        ComPtr<IDWriteFontCollection> collection; // Null: the system's.
        float ascent{.8F}, descent{.2F};
    };
    void load_fonts();
    void create_target();
    IDWriteTextFormat* format(const tokens::TypeStyle&, Align, bool wrap);
    ComPtr<IDWriteTextLayout> layout(const std::wstring&, const tokens::TypeStyle&, Align, bool wrap, float w, float h);
    ID2D1SolidColorBrush* brush(Color);
    void create_wear();
    ComPtr<IWICBitmapSource> decode_logo();
    ComPtr<ID2D1Bitmap> fit(IWICBitmapSource*, UINT pixels);

    HWND window_{};
    UINT dpi_{96};
    ComPtr<ID2D1Factory> factory_;
    ComPtr<IDWriteFactory> write_;
    ComPtr<ID2D1HwndRenderTarget> target_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1StrokeStyle> round_;
    ComPtr<ID2D1BitmapBrush> wear_; // Coverage only, repeated.
    std::map<UINT, ComPtr<ID2D1Bitmap>> logos_; // By size in pixels.
    std::map<std::pair<std::shared_ptr<const Picture>, UINT>, ComPtr<ID2D1Bitmap>> pictures_;
    std::map<std::wstring, ComPtr<IDWriteTextFormat>> formats_;
    Font fonts_[std::size(tokens::families)];
};
}
