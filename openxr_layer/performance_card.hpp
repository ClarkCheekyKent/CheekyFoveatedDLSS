#pragma once
// The performance overlay's card: the numbers it shows and how they are drawn.
// No OpenXR or game graphics here, so tests can render it to a file. The idea
// of a compact and a full card follows Sim-QVFR's overlay by Williem3; the
// code and the look are Cheeky's own.
#include "../shared/performance_overlay.hpp"
#include "performance_card_resources.h"
#include <Windows.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cwchar>
#include <d2d1.h>
#include <dwrite_3.h>
#include <string>
#include <vector>
#include <wincodec.h>
#include <wrl/client.h>
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace cheeky::performance_card {
using Microsoft::WRL::ComPtr;

struct Numbers {
    double game_fps{}, headset_fps{};  // headset_fps is 0 without frame generation.
    double frame_ms{}, low_fps{};      // Average frame time, and the slowest 1% of frames as a rate.
    double budget_ms{};                // Time the headset gives each game frame; 0: unknown.
    double missed{-1};                 // Percent of frames that took longer; -1: unknown.
    std::vector<float> frames;         // Recent frame times in ms, oldest first.
    CheekyPerformanceOverlayLoadV1 load;
};
inline constexpr std::size_t shown_frames = 150;
// A frame counts as late when it clearly missed its refresh, not for jitter.
inline constexpr double late = 1.3;

inline Numbers summarize(const std::vector<float>& frames, double budget_ms) {
    Numbers n;
    n.budget_ms = budget_ms;
    if (frames.empty()) return n;
    // The rate covers about the last second, the rest everything kept.
    double recent{};
    std::size_t counted{};
    for (auto i = frames.rbegin(); i != frames.rend() && recent < 1000; ++i, ++counted) recent += *i;
    n.frame_ms = recent / counted;
    n.game_fps = n.frame_ms > 0 ? 1000 / n.frame_ms : 0;
    auto sorted = frames;
    std::sort(sorted.begin(), sorted.end());
    const double slow = sorted[std::min(sorted.size() - 1, sorted.size() * 99 / 100)];
    n.low_fps = slow > 0 ? 1000 / slow : 0;
    if (budget_ms > 0)
        n.missed = 100.0 * std::count_if(frames.begin(), frames.end(), [&](float ms) { return ms > budget_ms * late; }) / frames.size();
    n.frames.assign(frames.end() - static_cast<std::ptrdiff_t>(std::min(frames.size(), shown_frames)), frames.end());
    return n;
}

struct Image { UINT width{}, height{}; std::vector<std::uint32_t> pixels; }; // BGRA, premultiplied, sRGB.
inline SIZE card_size(PerformanceOverlayMode mode) { return mode == PerformanceOverlayMode::full ? SIZE{960, 520} : SIZE{800, 168}; }

// One thread only, with COM initialized.
class Painter {
public:
    // `resources` holds the fonts; without them the card uses Segoe UI.
    explicit Painter(HMODULE resources) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
            FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())) ||
            FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_ISOLATED, __uuidof(IDWriteFactory5), reinterpret_cast<IUnknown**>(write.GetAddressOf())))) return;
        load_fonts(resources);
        ready = true;
    }
    ~Painter() { if (write && loader) write->UnregisterFontFileLoader(loader.Get()); }
    Painter(const Painter&) = delete;
    Painter& operator=(const Painter&) = delete;

    bool paint(const Numbers& n, PerformanceOverlayMode mode, Image& out) {
        const auto size = card_size(mode);
        ComPtr<IWICBitmap> bitmap;
        if (!ready || FAILED(wic->CreateBitmap(size.cx, size.cy, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap)) ||
            FAILED(factory->CreateWicBitmapRenderTarget(bitmap.Get(), D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, {}, 96, 96), &target)) ||
            FAILED(target->CreateSolidColorBrush(D2D1::ColorF(0), &brush))) return false;
        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE); // ClearType needs a known background.
        target->BeginDraw();
        target->Clear(D2D1::ColorF(0, 0));
        const float w = static_cast<float>(size.cx), h = static_cast<float>(size.cy);
        frame(w, h);
        mode == PerformanceOverlayMode::full ? full(n, w) : tiles(n, 34, 26, w - 68, false);
        const bool drawn = SUCCEEDED(target->EndDraw());
        target.Reset(); brush.Reset();
        out.width = size.cx; out.height = size.cy;
        out.pixels.resize(std::size_t(out.width) * out.height);
        return drawn && SUCCEEDED(bitmap->CopyPixels(nullptr, out.width * 4, static_cast<UINT>(out.pixels.size() * 4), reinterpret_cast<BYTE*>(out.pixels.data())));
    }

private:
    // The companion's inks.
    static constexpr UINT32 navy = 0x17222A, deep = 0x10181E, cream = 0xF7CB90, text = 0xF6DDB4, muted = 0xBFAE92, mustard = 0xE09F54, maroon = 0x7F221F,
        sage = 0x9CBF8A, red = 0xE8785A, line = 0x3F464A;
    enum class Style { label, number, detail };

    ID2D1SolidColorBrush* ink(UINT32 rgb, float alpha = 1) { brush->SetColor(D2D1::ColorF(rgb, alpha)); return brush.Get(); }
    void box(float x, float y, float w, float h, UINT32 rgb, float alpha = 1) { target->FillRectangle(D2D1::RectF(x, y, x + w, y + h), ink(rgb, alpha)); }

    void load_fonts(HMODULE resources) {
        ComPtr<IDWriteFontSetBuilder1> builder;
        ComPtr<IDWriteFontSet> set;
        ComPtr<IDWriteFontCollection1> collection;
        if (FAILED(write->CreateInMemoryFontFileLoader(&loader)) || FAILED(write->RegisterFontFileLoader(loader.Get())) || FAILED(write->CreateFontSetBuilder(&builder))) return;
        unsigned loaded{};
        for (const auto id : {IDR_CARD_FONT_LABEL, IDR_CARD_FONT_NUMBER}) {
            const auto found = FindResourceW(resources, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10)); // RT_RCDATA
            const auto memory = found ? LoadResource(resources, found) : nullptr;
            const void* data = memory ? LockResource(memory) : nullptr;
            ComPtr<IDWriteFontFile> file;
            if (data && SUCCEEDED(loader->CreateInMemoryFontFileReference(write.Get(), data, SizeofResource(resources, found), nullptr, &file)) &&
                SUCCEEDED(builder->AddFontFile(file.Get()))) ++loaded;
        }
        if (loaded == 2 && SUCCEEDED(builder->CreateFontSet(&set)) && SUCCEEDED(write->CreateFontCollectionFromFontSet(set.Get(), &collection))) fonts = collection;
    }
    // Draws one line and returns its width.
    float write_text(const std::wstring& value, Style style, float x, float y, float w, UINT32 rgb, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
        struct Look { const wchar_t* family; float size; int weight; float tracking; };
        constexpr Look looks[]{{L"Jost*", 19, 800, 2.2F}, {L"Alfa Slab One", 62, 400, 0}, {L"Jost*", 21, 800, .3F}};
        const auto look = looks[static_cast<int>(style)];
        ComPtr<IDWriteTextFormat> format;
        ComPtr<IDWriteTextLayout> layout;
        ComPtr<IDWriteTextLayout1> spaced;
        if (FAILED(write->CreateTextFormat(fonts ? look.family : L"Segoe UI", fonts.Get(), static_cast<DWRITE_FONT_WEIGHT>(look.weight), DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, look.size, L"en-us", &format))) return 0;
        format->SetTextAlignment(align);
        format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (FAILED(write->CreateTextLayout(value.c_str(), static_cast<UINT32>(value.size()), format.Get(), w, look.size * 1.5F, &layout))) return 0;
        if (look.tracking > 0 && SUCCEEDED(layout.As(&spaced))) spaced->SetCharacterSpacing(0, look.tracking, 0, {0, static_cast<UINT32>(value.size())});
        ComPtr<IDWriteTypography> tabular; // Digits of one width, so the numbers do not jump.
        if (SUCCEEDED(write->CreateTypography(&tabular)) && SUCCEEDED(tabular->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1})))
            layout->SetTypography(tabular.Get(), {0, static_cast<UINT32>(value.size())});
        target->DrawTextLayout(D2D1::Point2F(x, y), layout.Get(), ink(rgb));
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        return metrics.widthIncludingTrailingWhitespace;
    }
    static std::wstring number(const wchar_t* pattern, double value) { wchar_t out[48]{}; swprintf_s(out, pattern, value); return out; }

    static std::wstring memory(const CheekyPerformanceOverlayLoadV1& load) {
        wchar_t out[48]{};
        swprintf_s(out, L"%.1f of %.1f GB", load.vram_used / 1073741824.0, load.vram_budget / 1073741824.0);
        return out;
    }

    // Navy paper, the badge's double ring and its rainbow as a stripe along the bottom.
    void frame(float w, float h) {
        const auto rounded = [&](float inset, float radius) { return D2D1::RoundedRect(D2D1::RectF(inset, inset, w - inset, h - inset), radius, radius); };
        ComPtr<ID2D1RoundedRectangleGeometry> shape;
        ComPtr<ID2D1Layer> layer;
        factory->CreateRoundedRectangleGeometry(rounded(0, 26), &shape);
        target->FillRoundedRectangle(rounded(0, 26), ink(navy, .95F));
        if (shape && SUCCEEDED(target->CreateLayer(&layer))) {
            target->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), shape.Get()), layer.Get());
            constexpr float band = 5;
            float y = h - 3 - band * 3;
            for (const auto color : {cream, maroon, mustard}) { box(0, y, w, band, color); y += band; }
            target->PopLayer();
        }
        target->DrawRoundedRectangle(rounded(1.5F, 24.5F), ink(cream), 3);
        const auto inner = D2D1::RoundedRect(D2D1::RectF(8, 8, w - 8, h - 24), 18, 18);
        target->DrawRoundedRectangle(inner, ink(cream, .35F), 1.5F);
    }

    // Four large numbers; the full card adds a line under each.
    void tiles(const Numbers& n, float x, float y, float w, bool details) {
        const auto& load = n.load;
        const bool behind = n.budget_ms > 0 && n.frame_ms > n.budget_ms * 1.08;
        struct Tile { const wchar_t* label; std::wstring value; const wchar_t* unit; std::wstring detail; UINT32 color; };
        const auto heat = [](double percent) { return percent >= 95 ? red : percent >= 85 ? mustard : text; };
        const std::array<Tile, 4> all{{
            {L"GAME", n.game_fps > 0 ? number(L"%.0f", n.game_fps) : L"--", L"fps", n.frame_ms > 0 ? number(L"%.1f ms", n.frame_ms) : L"", behind ? red : mustard},
            n.headset_fps > 0 ? Tile{L"HEADSET", number(L"%.0f", n.headset_fps), L"fps", L"with generated", sage}
                : Tile{L"TARGET", n.budget_ms > 0 ? number(L"%.0f", 1000 / n.budget_ms) : L"--", L"fps", n.budget_ms > 0 ? number(L"%.1f ms", n.budget_ms) : L"", text},
            {L"GPU", load.gpu_valid ? number(L"%.0f", load.gpu_busy) : L"--", L"%", load.vram_used && load.vram_budget ? memory(load) : L"", heat(load.gpu_valid ? load.gpu_busy : 0)},
            {L"CPU", load.cpu_valid ? number(L"%.0f", load.cpu_total) : L"--", L"%", load.cpu_valid ? number(L"top core %.0f%%", load.cpu_busiest_core) : L"", text}}};
        const float each = w / all.size();
        for (std::size_t i = 0; i < all.size(); ++i) {
            const auto& tile = all[i];
            const float left = x + each * i + (i ? 20 : 0);
            if (i) box(x + each * i, y + 4, 1.5F, details ? 124.F : 92.F, cream, .3F);
            write_text(tile.label, Style::label, left, y, each, muted);
            const float end = left + write_text(tile.value, Style::number, left - 1, y + 21, each, tile.color);
            write_text(tile.unit, Style::detail, end + 5, y + 64, 60, muted);
            if (details) write_text(tile.detail, Style::detail, left, y + 104, each, text);
        }
    }

    void full(const Numbers& n, float w) {
        const float x = 38, width = w - 76;
        tiles(n, x, 30, width, true);
        // Each bar is one frame; the dashed line is the time the headset gives it.
        const float top = 218, height = 200, bottom = top + height;
        write_text(L"FRAME TIMES", Style::label, x, 182, width, muted);
        box(x, top, width, height, deep, .75F);
        double highest = n.budget_ms > 0 ? n.budget_ms * 2.2 : 0;
        if (highest <= 0) for (const auto ms : n.frames) highest = std::max<double>(highest, ms * 1.3);
        const float step = width / shown_frames;
        for (std::size_t i = 0; highest > 0 && i < n.frames.size(); ++i) {
            const auto ms = n.frames[i];
            const float bar = std::min(1.F, static_cast<float>(ms / highest)) * height;
            const auto color = n.budget_ms <= 0 ? mustard : ms > n.budget_ms * late ? red : ms > n.budget_ms * 1.08 ? mustard : sage;
            box(x + step * (shown_frames - n.frames.size() + i), bottom - bar, step - 1.4F, bar, color);
        }
        if (n.budget_ms > 0) {
            const float y = bottom - static_cast<float>(n.budget_ms / highest) * height;
            for (float at = x; at < x + width; at += 18) box(at, y - 1, std::min(10.F, x + width - at), 2, text, .9F);
        }
        box(x, bottom, width, 2, line);
        const auto pair = [&](float at, const wchar_t* label, const std::wstring& value, UINT32 color) {
            const float shown = write_text(label, Style::label, at, bottom + 24, 300, muted);
            write_text(value, Style::detail, at + shown + 10, bottom + 21.5F, 260, color);
        };
        pair(x, L"1% LOW", n.low_fps > 0 ? number(L"%.0f fps", n.low_fps) : L"--", text);
        pair(x + 250, L"LATE FRAMES", n.missed >= 0 ? number(L"%.1f%%", n.missed) : L"--", n.missed >= 5 ? red : text);
        pair(x + 552, L"TIME PER FRAME", n.budget_ms > 0 ? number(L"%.1f ms", n.budget_ms) : L"--", text);
    }

    bool ready{};
    ComPtr<IWICImagingFactory> wic;
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory5> write;
    ComPtr<IDWriteInMemoryFontFileLoader> loader;
    ComPtr<IDWriteFontCollection> fonts;
    ComPtr<ID2D1RenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> brush;
};

// Runtimes blend the layer as premultiplied in linear light, and the swapchain
// is sRGB: the coverage applies before the encoding, unlike in Direct2D's pixels.
inline void to_swapchain(Image& image, bool bgra, bool srgb) {
    static const auto linear = [] { std::array<float, 256> t{}; for (int i = 0; i < 256; ++i) { const float v = i / 255.F; t[i] = v <= .04045F ? v / 12.92F : std::pow((v + .055F) / 1.055F, 2.4F); } return t; }();
    const auto encode = [](float v) { return v <= .0031308F ? v * 12.92F : 1.055F * std::pow(v, 1 / 2.4F) - .055F; };
    for (auto& pixel : image.pixels) {
        const UINT32 alpha = pixel >> 24;
        std::array<UINT32, 3> c{pixel & 255, (pixel >> 8) & 255, (pixel >> 16) & 255}; // B, G, R
        if (srgb && alpha && alpha < 255)
            for (auto& v : c) {
                const auto straight = std::min(255U, (v * 255 + alpha / 2) / alpha);
                v = static_cast<UINT32>(std::lround(encode(linear[straight] * alpha / 255.F) * 255));
            }
        pixel = bgra ? alpha << 24 | c[2] << 16 | c[1] << 8 | c[0] : alpha << 24 | c[0] << 16 | c[1] << 8 | c[2];
    }
}
}
