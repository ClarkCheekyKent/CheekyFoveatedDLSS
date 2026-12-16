// Adapted from Sim-QVFR, src/launcher/ui/canvas.cpp, Copyright (c) 2026
// Williem3 (https://github.com/Williem3/Sim-QVFR). See Sim-QVFR-LICENSE.md and
// ../THIRD-PARTY.txt. Changed for Cheeky: names, tokens, fewer functions.
#include "canvas.hpp"
#include "../resources.h"
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <dwrite_3.h>
#include <random>
#include <vector>
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace cheeky::companion::ui {
namespace {
D2D1_COLOR_F convert(Color c) {
    return D2D1::ColorF(((c.rgb >> 16) & 255) / 255.F, ((c.rgb >> 8) & 255) / 255.F, (c.rgb & 255) / 255.F, c.alpha);
}
constexpr int font_resources[]{IDR_FONT_DMSANS_REGULAR, IDR_FONT_DMSANS_MEDIUM, IDR_FONT_DMSANS_SEMIBOLD, IDR_FONT_JOST_BOLD, IDR_FONT_JOST_HEAVY, IDR_FONT_ALFA_SLAB};
bool find_family(IDWriteFontCollection* fonts, const wchar_t* name, UINT32& index) {
    BOOL exists{};
    return fonts && SUCCEEDED(fonts->FindFamilyName(name, &index, &exists)) && exists;
}
}

bool Canvas::initialize(HWND window) {
    window_ = window;
    dpi_ = GetDpiForWindow(window);
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory_.GetAddressOf())) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(write_.GetAddressOf()))))
        return false;
    load_fonts();
    factory_->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND), nullptr, 0, round_.GetAddressOf());
    create_target();
    return target_ != nullptr;
}

// From the executable's resources into a private collection (Windows 10 1703
// and newer). Nothing is installed.
void Canvas::load_fonts() {
    ComPtr<IDWriteFontCollection> bundled, system;
    ComPtr<IDWriteFactory5> factory;
    ComPtr<IDWriteInMemoryFontFileLoader> loader;
    ComPtr<IDWriteFontSetBuilder1> builder;
    if (SUCCEEDED(write_.As(&factory)) && SUCCEEDED(factory->CreateInMemoryFontFileLoader(&loader)) &&
        SUCCEEDED(factory->RegisterFontFileLoader(loader.Get())) && SUCCEEDED(factory->CreateFontSetBuilder(&builder))) {
        const auto module = GetModuleHandleW(nullptr);
        for (const auto id : font_resources) {
            const auto resource = FindResourceW(module, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10)); // RT_RCDATA
            const auto memory = resource ? LoadResource(module, resource) : nullptr;
            const auto* data = memory ? LockResource(memory) : nullptr;
            const auto size = resource ? SizeofResource(module, resource) : 0;
            if (!data) continue;
            ComPtr<IDWriteFontFile> file;
            loader->CreateInMemoryFontFileReference(factory.Get(), data, size, nullptr, &file);
            if (file) builder->AddFontFile(file.Get());
        }
        ComPtr<IDWriteFontSet> set;
        ComPtr<IDWriteFontCollection1> collection;
        if (SUCCEEDED(builder->CreateFontSet(&set)) && SUCCEEDED(factory->CreateFontCollectionFromFontSet(set.Get(), &collection)))
            bundled = collection;
    }
    write_->GetSystemFontCollection(&system);
    for (std::size_t i = 0; i < std::size(tokens::families); ++i) {
        auto& font = fonts_[i];
        UINT32 index{};
        const bool found = find_family(bundled.Get(), tokens::families[i].name, index);
        font.name = found ? tokens::families[i].name : tokens::families[i].fallback;
        font.collection = found ? bundled : system;
        ComPtr<IDWriteFontFamily> family;
        ComPtr<IDWriteFont> face;
        if ((found || find_family(system.Get(), font.name.c_str(), index)) && SUCCEEDED(font.collection->GetFontFamily(index, &family)) &&
            SUCCEEDED(family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &face))) {
            DWRITE_FONT_METRICS metrics{};
            face->GetMetrics(&metrics);
            if (metrics.designUnitsPerEm) {
                font.ascent = static_cast<float>(metrics.ascent) / metrics.designUnitsPerEm;
                font.descent = static_cast<float>(metrics.descent) / metrics.designUnitsPerEm;
            }
        }
    }
}

void Canvas::create_target() {
    RECT client{};
    GetClientRect(window_, &client);
    const auto dpi = static_cast<float>(dpi_);
    factory_->CreateHwndRenderTarget(D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(), dpi, dpi),
        D2D1::HwndRenderTargetProperties(window_, D2D1::SizeU(client.right, client.bottom)), target_.ReleaseAndGetAddressOf());
    brush_.Reset();
    wear_.Reset();
    logos_.clear();
    pictures_.clear();
    if (!target_) return;
    target_->CreateSolidColorBrush(D2D1::ColorF(0), &brush_);
    create_wear();
}
// One seamless tile of wear, always the same: fine grain, worn patches of
// specks, a few larger chips and hairline cracks.
void Canvas::create_wear() {
    constexpr int size = 384;
    std::mt19937 random(1977);
    const auto unit = [&] { return (random() >> 8) / 16777216.F; };
    // Smooth noise on a wrapping grid, 0 to 1: where the print is worn most.
    constexpr int cells = 8;
    float grid[cells][cells];
    for (auto& row : grid) for (auto& cell : row) cell = unit();
    const auto worn = [&](int x, int y) {
        const float gx = x * static_cast<float>(cells) / size, gy = y * static_cast<float>(cells) / size;
        const int x0 = static_cast<int>(gx), y0 = static_cast<int>(gy), x1 = (x0 + 1) % cells, y1 = (y0 + 1) % cells;
        const auto ease = [](float v) { return v * v * (3 - 2 * v); };
        const float fx = ease(gx - x0), fy = ease(gy - y0);
        return std::lerp(std::lerp(grid[y0][x0], grid[y0][x1], fx), std::lerp(grid[y1][x0], grid[y1][x1], fx), fy);
    };
    std::vector<float> ink(size * size);
    const auto put = [&](int x, int y, float value) { auto& p = ink[((y % size + size) % size) * size + (x % size + size) % size]; p = std::max(p, value); };
    for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x) {
        const float wear = worn(x, y);
        put(x, y, unit() * .16F);
        if (unit() < .004F + .05F * wear * wear * wear) put(x, y, .35F + unit() * .5F);
    }
    for (int i = 0; i < 70; ++i) { // Chips
        const int x = static_cast<int>(unit() * size), y = static_cast<int>(unit() * size), r = 1 + static_cast<int>(unit() * 2.4F);
        if (worn(x, y) < .45F) continue;
        for (int dy = -r; dy <= r; ++dy) for (int dx = -r; dx <= r; ++dx) if (dx * dx + dy * dy <= r * r - unit() * r) put(x + dx, y + dy, .85F);
    }
    for (int i = 0; i < 9; ++i) { // Cracks
        float x = unit() * size, y = unit() * size, angle = unit() * 6.28F;
        for (int step = 0, steps = 40 + static_cast<int>(unit() * 90); step < steps; ++step) {
            angle += (unit() - .5F) * .7F;
            x += std::cos(angle); y += std::sin(angle);
            if (unit() > .18F) put(static_cast<int>(std::floor(x)), static_cast<int>(std::floor(y)), .6F);
        }
    }
    std::vector<std::uint32_t> pixels(ink.size());
    for (std::size_t i = 0; i < ink.size(); ++i) pixels[i] = static_cast<std::uint32_t>(std::min(ink[i], 1.F) * 255) * 0x01010101u;
    ComPtr<ID2D1Bitmap> tile;
    // White with coverage: drawn as a mask, so one tile serves every ink.
    const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    if (SUCCEEDED(target_->CreateBitmap(D2D1::SizeU(size, size), pixels.data(), size * 4, D2D1::BitmapProperties(format), &tile)))
        target_->CreateBitmapBrush(tile.Get(), D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP), &wear_);
}
void Canvas::wear(const Rect& r, float strength, Color ink) {
    if (!wear_ || r.w <= 0 || r.h <= 0) return;
    // The wear belongs to the surface, so it moves with it.
    wear_->SetTransform(D2D1::Matrix3x2F::Translation(r.x, r.y));
    ComPtr<ID2D1Layer> layer;
    if (FAILED(target_->CreateLayer(&layer))) return;
    ink.alpha *= strength;
    target_->PushLayer(D2D1::LayerParameters(r.d2d(), nullptr, D2D1_ANTIALIAS_MODE_ALIASED, D2D1::IdentityMatrix(), 1, wear_.Get()), layer.Get());
    target_->FillRectangle(r.d2d(), brush(ink));
    target_->PopLayer();
}
static ComPtr<IWICImagingFactory> imaging() {
    ComPtr<IWICImagingFactory> factory;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    return factory;
}
ComPtr<IWICBitmapSource> Canvas::decode_logo() {
    const auto module = GetModuleHandleW(nullptr);
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(IDR_LOGO), MAKEINTRESOURCEW(10)); // RT_RCDATA
    const auto memory = resource ? LoadResource(module, resource) : nullptr;
    const auto factory = imaging();
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converted;
    if (!memory || !factory || FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(static_cast<BYTE*>(LockResource(memory)), SizeofResource(module, resource))) ||
        FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || FAILED(decoder->GetFrame(0, &frame)) ||
        FAILED(factory->CreateFormatConverter(&converted)) ||
        FAILED(converted->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return {};
    return converted;
}
// Direct2D 1.0 scales down roughly, so a picture is made in its final size.
ComPtr<ID2D1Bitmap> Canvas::fit(IWICBitmapSource* source, UINT pixels) {
    const auto factory = imaging();
    ComPtr<IWICBitmapScaler> scaled;
    ComPtr<ID2D1Bitmap> bitmap;
    if (source && factory && SUCCEEDED(factory->CreateBitmapScaler(&scaled)) && SUCCEEDED(scaled->Initialize(source, pixels, pixels, WICBitmapInterpolationModeFant)))
        target_->CreateBitmapFromWicBitmap(scaled.Get(), &bitmap);
    return bitmap;
}
void Canvas::logo(const Rect& r) {
    const auto pixels = static_cast<UINT>(std::lround(r.w * scale()));
    if (!pixels) return;
    const auto [found, fresh] = logos_.try_emplace(pixels);
    if (fresh) found->second = fit(decode_logo().Get(), pixels);
    if (found->second) target_->DrawBitmap(found->second.Get(), r.d2d());
}
void Canvas::picture(const std::shared_ptr<const Picture>& image, const Rect& r, float alpha, float radius) {
    const auto pixels = static_cast<UINT>(std::lround(r.w * scale()));
    if (!image || !pixels) return;
    const auto [found, fresh] = pictures_.try_emplace({image, pixels});
    if (fresh) {
        const auto factory = imaging();
        ComPtr<IWICBitmap> source;
        if (factory) factory->CreateBitmapFromMemory(image->size, image->size, GUID_WICPixelFormat32bppPBGRA, image->size * 4, image->size * image->size * 4,
            reinterpret_cast<BYTE*>(const_cast<std::uint32_t*>(image->pixels.data())), &source);
        found->second = fit(source.Get(), pixels);
    }
    ComPtr<ID2D1BitmapBrush> ink;
    if (!found->second) return;
    const auto size = found->second->GetSize();
    if (SUCCEEDED(target_->CreateBitmapBrush(found->second.Get(), D2D1::BitmapBrushProperties(), D2D1::BrushProperties(alpha,
            D2D1::Matrix3x2F::Scale(r.w / size.width, r.h / size.height) * D2D1::Matrix3x2F::Translation(r.x, r.y)), &ink)))
        target_->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), radius, radius), ink.Get());
}
void Canvas::resize() {
    RECT client{};
    GetClientRect(window_, &client);
    if (target_) target_->Resize(D2D1::SizeU(client.right, client.bottom));
}
void Canvas::set_dpi(UINT dpi) {
    dpi_ = dpi;
    if (target_) target_->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
    resize();
}
float Canvas::width() const { RECT client{}; GetClientRect(window_, &client); return client.right / scale(); }
float Canvas::height() const { RECT client{}; GetClientRect(window_, &client); return client.bottom / scale(); }
bool Canvas::begin() {
    if (!target_) create_target();
    if (!target_ || !brush_) return false;
    target_->BeginDraw();
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    return true;
}
void Canvas::end() { if (target_->EndDraw() == D2DERR_RECREATE_TARGET) target_.Reset(); }
ID2D1SolidColorBrush* Canvas::brush(Color c) { brush_->SetColor(convert(c)); return brush_.Get(); }

void Canvas::fill(const Rect& r, Color c, float radius) {
    if (radius > 0) target_->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), radius, radius), brush(c));
    else target_->FillRectangle(r.d2d(), brush(c));
}
void Canvas::stroke(const Rect& r, Color c, float width, float radius) {
    // Edges on whole pixels first, then inset by half the width, so thin borders stay crisp.
    const auto snap = [this](float v) { return std::round(v * scale()) / scale(); };
    const float x = snap(r.x), y = snap(r.y);
    const Rect inner = Rect{x, y, snap(r.right()) - x, snap(r.bottom()) - y}.inset(width / 2, width / 2);
    const float round = std::max(0.F, radius - width / 2);
    target_->DrawRoundedRectangle(D2D1::RoundedRect(inner.d2d(), round, round), brush(c), width);
}
void Canvas::line(float x0, float y0, float x1, float y1, Color c, float width) {
    target_->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), brush(c), width, round_.Get());
}
void Canvas::circle(float cx, float cy, float radius, Color c) {
    target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), brush(c));
}
void Canvas::ring(float cx, float cy, float radius, Color c, float width) {
    target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), brush(c), width);
}
void Canvas::polygon(std::initializer_list<D2D1_POINT_2F> points, Color c) {
    ComPtr<ID2D1PathGeometry> shape;
    ComPtr<ID2D1GeometrySink> sink;
    if (points.size() < 3 || FAILED(factory_->CreatePathGeometry(&shape)) || FAILED(shape->Open(&sink))) return;
    sink->BeginFigure(*points.begin(), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLines(points.begin() + 1, static_cast<UINT32>(points.size() - 1));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (SUCCEEDED(sink->Close())) target_->FillGeometry(shape.Get(), brush(c));
}
void Canvas::push_clip(const Rect& r) { target_->PushAxisAlignedClip(r.d2d(), D2D1_ANTIALIAS_MODE_ALIASED); }
void Canvas::pop_clip() { target_->PopAxisAlignedClip(); }

IDWriteTextFormat* Canvas::format(const tokens::TypeStyle& style, Align align, bool wrap) {
    const auto key = std::to_wstring(style.size) + L'/' + std::to_wstring(style.line_height) + L'/' + std::to_wstring(style.weight) + L'/' +
        std::to_wstring(static_cast<int>(style.family)) + L'/' + std::to_wstring(static_cast<int>(align)) + (wrap ? L"w" : L"");
    auto& stored = formats_[key];
    if (stored) return stored.Get();
    const auto& font = fonts_[static_cast<std::size_t>(style.family)];
    if (FAILED(write_->CreateTextFormat(font.name.c_str(), font.collection.Get(), static_cast<DWRITE_FONT_WEIGHT>(style.weight),
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, style.size, L"en-us", &stored))) return nullptr;
    stored->SetTextAlignment(align == Align::center ? DWRITE_TEXT_ALIGNMENT_CENTER
        : align == Align::trailing ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
    stored->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (!wrap) { // A long name ends in an ellipsis rather than mid-letter.
        ComPtr<IDWriteInlineObject> sign;
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        if (SUCCEEDED(write_->CreateEllipsisTrimmingSign(stored.Get(), &sign))) stored->SetTrimming(&trimming, sign.Get());
    }
    // The style's line height, with the font's own box centered in it.
    const float box = (font.ascent + font.descent) * style.size;
    stored->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, style.line_height, (style.line_height - box) / 2 + font.ascent * style.size);
    return stored.Get();
}
ComPtr<IDWriteTextLayout> Canvas::layout(const std::wstring& source, const tokens::TypeStyle& style, Align align, bool wrap, float w, float h) {
    ComPtr<IDWriteTextLayout> result;
    auto* const text_format = format(style, align, wrap);
    if (!text_format) return result;
    auto text = source;
    if (style.upper) for (auto& c : text) c = static_cast<wchar_t>(std::towupper(c));
    const auto length = static_cast<UINT32>(text.size());
    if (FAILED(write_->CreateTextLayout(text.c_str(), length, text_format, std::max(0.F, w), std::max(0.F, h), &result))) return nullptr;
    if (style.tabular) { // Digits only, so values do not shift sideways as they change.
        ComPtr<IDWriteTypography> typography;
        if (SUCCEEDED(write_->CreateTypography(&typography))) {
            typography->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1});
            for (UINT32 i = 0; i < length; ++i)
                if (text[i] >= L'0' && text[i] <= L'9') result->SetTypography(typography.Get(), {i, 1});
        }
    }
    ComPtr<IDWriteTextLayout1> spaced;
    if (style.tracking != 0 && SUCCEEDED(result.As(&spaced))) {
        const float half = style.tracking * style.size / 2;
        spaced->SetCharacterSpacing(half, half, 0, {0, length});
    }
    return result;
}
float Canvas::text(const std::wstring& source, const tokens::TypeStyle& style, const Rect& r, Color c, Align align, bool wrap) {
    if (source.empty() || r.w <= 0) return 0;
    const auto drawn = layout(source, style, align, wrap, r.w, r.h);
    DWRITE_TEXT_METRICS metrics{};
    if (!drawn || FAILED(drawn->GetMetrics(&metrics))) return 0;
    target_->DrawTextLayout(D2D1::Point2F(r.x, wrap ? r.y : r.y + (r.h - metrics.height) / 2), drawn.Get(), brush(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    return metrics.widthIncludingTrailingWhitespace;
}
float Canvas::measure(const std::wstring& source, const tokens::TypeStyle& style) {
    const auto measured = layout(source, style, Align::leading, false, 10000, 1000);
    DWRITE_TEXT_METRICS metrics{};
    return measured && SUCCEEDED(measured->GetMetrics(&metrics)) ? std::ceil(metrics.widthIncludingTrailingWhitespace) : 0;
}
float Canvas::measure_height(const std::wstring& source, const tokens::TypeStyle& style, float width) {
    if (source.empty()) return 0;
    const auto measured = layout(source, style, Align::leading, true, width, 10000);
    DWRITE_TEXT_METRICS metrics{};
    return measured && SUCCEEDED(measured->GetMetrics(&metrics)) ? metrics.height : style.line_height;
}
}
