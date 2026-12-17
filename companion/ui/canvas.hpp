// Drawing for the companion window: Direct2D shapes and DirectWrite text in
// DIPs, with the bundled fonts. One Canvas per window.
//
// Adapted from Sim-QVFR, src/launcher/ui/canvas.h, Copyright (c) 2026 Williem3
// (https://github.com/Williem3/Sim-QVFR). See Sim-QVFR-LICENSE.md and
// ../THIRD-PARTY.txt. Changed for Cheeky: names, tokens, fewer functions.
#pragma once
#include "surface.hpp"
#include <Windows.h>
#include <dwrite.h>
#include <iterator>
#include <map>
#include <utility>
#include <wincodec.h>
#include <wrl/client.h>

namespace cheeky::companion::ui {
using Microsoft::WRL::ComPtr;

class Canvas : public Surface {
public:
    bool initialize(HWND);
    void resize();          // WM_SIZE
    void set_dpi(UINT dpi); // WM_DPICHANGED
    float scale() const { return dpi_ / 96.F; }
    float width() const override;
    float height() const override;

    bool begin();
    void end(); // The target is recreated for the next frame if the device was lost.

    void fill(const Rect&, Color, float radius = 0) override;
    void stroke(const Rect&, Color, float width, float radius = 0) override; // Inside the rectangle.
    void line(float x0, float y0, float x1, float y1, Color, float width) override;
    void circle(float cx, float cy, float radius, Color) override;
    void ring(float cx, float cy, float radius, Color, float width) override;
    void polygon(std::initializer_list<D2D1_POINT_2F>, Color) override;
    // Worn print: grain, specks and fine cracks over everything drawn so far in the rectangle.
    void wear(const Rect&, float strength, Color ink) override;
    void logo(const Rect&) override; // Square.
    void resource_image(int id, const Rect&, float opacity = 1.F); // Square PNG.
    void picture(const std::shared_ptr<const Picture>&, const Rect&, float alpha, float radius) override; // Square.
    void push_clip(const Rect&) override;
    void pop_clip() override;

    // Returns the drawn width. Wrapped text starts at the top, a single line is centered vertically.
    float text(const std::wstring&, const tokens::TypeStyle&, const Rect&, Color, Align = Align::leading, bool wrap = false) override;
    float measure(const std::wstring&, const tokens::TypeStyle&) override;
    float measure_height(const std::wstring&, const tokens::TypeStyle&, float width) override;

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
    ComPtr<ID2D1Bitmap> fit(IWICBitmapSource*, UINT pixels);

    HWND window_{};
    UINT dpi_{96};
    ComPtr<ID2D1Factory> factory_;
    ComPtr<IDWriteFactory> write_;
    ComPtr<ID2D1HwndRenderTarget> target_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1StrokeStyle> round_;
    ComPtr<ID2D1BitmapBrush> wear_; // Coverage only, repeated.
    std::map<std::pair<int, UINT>, ComPtr<ID2D1Bitmap>> resource_images_;
    std::map<std::pair<std::shared_ptr<const Picture>, UINT>, ComPtr<ID2D1Bitmap>> pictures_;
    std::map<std::wstring, ComPtr<IDWriteTextFormat>> formats_;
    Font fonts_[std::size(tokens::families)];
};
}
