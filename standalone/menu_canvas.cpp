#include "menu_canvas.hpp"
#include "../companion/resources.h"
#include "../companion/ui/wear.hpp"
#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <span>

namespace cheeky::standalone {
using namespace cheeky::companion::ui;
namespace {
ImU32 convert(Color c) {
    return IM_COL32((c.rgb >> 16) & 255, (c.rgb >> 8) & 255, c.rgb & 255, static_cast<int>(std::clamp(c.alpha, 0.F, 1.F) * 255 + .5F));
}
std::span<const unsigned char> resource(int id) {
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&resource), &module)) return {};
    const auto found = FindResourceW(module, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10)); // RT_RCDATA
    const auto memory = found ? LoadResource(module, found) : nullptr;
    const auto* data = memory ? static_cast<const unsigned char*>(LockResource(memory)) : nullptr;
    return data ? std::span(data, SizeofResource(module, found)) : std::span<const unsigned char>{};
}
// Big-endian numbers in a TrueType table; `offset` counts from its start.
int table_number(std::span<const unsigned char> font, const char* name, std::size_t offset) {
    const auto u16 = [&](std::size_t at) { return at + 1 < font.size() ? font[at] << 8 | font[at + 1] : 0; };
    for (int i = 0, count = u16(4); i < count; ++i) {
        const std::size_t entry = 12 + 16 * static_cast<std::size_t>(i);
        if (entry + 16 > font.size() || memcmp(&font[entry], name, 4)) continue;
        return static_cast<short>(u16((static_cast<std::size_t>(u16(entry + 8)) << 16 | u16(entry + 10)) + offset));
    }
    return 0;
}
constexpr int resources[]{IDR_FONT_DMSANS_REGULAR, IDR_FONT_DMSANS_MEDIUM, IDR_FONT_DMSANS_SEMIBOLD, IDR_FONT_JOST_BOLD, IDR_FONT_JOST_HEAVY, IDR_FONT_ALFA_SLAB};
std::size_t face_index(const tokens::TypeStyle& style) {
    switch (style.family) {
    case tokens::Family::alfa_slab: return 5;
    case tokens::Family::jost: return style.weight >= 800 ? 4 : 3;
    default: return style.weight >= 600 ? 2 : style.weight >= 500 ? 1 : 0;
    }
}
}

void MenuCanvas::load() {
    loaded_ = true;
    auto* atlas = ImGui::GetIO().Fonts;
    for (std::size_t i = 0; i < faces_.size(); ++i) {
        const auto data = resource(resources[i]);
        auto& face = faces_[i];
        if (!data.empty()) {
            ImFontConfig config;
            config.FontDataOwnedByAtlas = false; // It stays in this module.
            face.font = atlas->AddFontFromMemoryTTF(const_cast<unsigned char*>(data.data()), static_cast<int>(data.size()), 16, &config);
            if (const float em = static_cast<float>(table_number(data, "head", 18)); em > 0) {
                face.ascent = table_number(data, "hhea", 4) / em;
                face.descent = -table_number(data, "hhea", 6) / em;
            }
        }
        if (!face.font) face.font = ImGui::GetFont();
    }
}
void MenuCanvas::begin(ImDrawList* draw, ImVec2 origin, ImVec2 size, float scale) {
    draw_ = draw; origin_ = origin; size_ = size; scale_ = scale;
    if (!loaded_) load();
}
ImVec2 MenuCanvas::corner(float x, float y) const { const auto p = at(x, y); return {std::round(p.x), std::round(p.y)}; }

void MenuCanvas::fill(const Rect& r, Color c, float radius) {
    if (r.w <= 0 || r.h <= 0) return;
    if (radius > 0) draw_->AddRectFilled(corner(r.x, r.y), corner(r.right(), r.bottom()), convert(c), radius * scale_);
    else draw_->AddRectFilled(at(r.x, r.y), at(r.right(), r.bottom()), convert(c));
}
void MenuCanvas::stroke(const Rect& r, Color c, float width, float radius) {
    if (r.w <= 0 || r.h <= 0) return;
    // ImGui centers a border half a pixel inside the rectangle.
    const float w = std::max(1.F, width * scale_), in = (w - 1) / 2;
    auto a = corner(r.x, r.y), b = corner(r.right(), r.bottom());
    draw_->AddRect({a.x + in, a.y + in}, {b.x - in, b.y - in}, convert(c), std::max(0.F, radius * scale_ - in), 0, w);
}
void MenuCanvas::line(float x0, float y0, float x1, float y1, Color c, float width) {
    if (y0 == y1) { fill({std::min(x0, x1), y0 - width / 2, std::abs(x1 - x0), width}, c); return; }
    draw_->AddLine(at(x0, y0), at(x1, y1), convert(c), width * scale_);
}
void MenuCanvas::circle(float cx, float cy, float radius, Color c) { draw_->AddCircleFilled(at(cx, cy), radius * scale_, convert(c)); }
void MenuCanvas::ring(float cx, float cy, float radius, Color c, float width) { draw_->AddCircle(at(cx, cy), radius * scale_, convert(c), 0, width * scale_); }
void MenuCanvas::polygon(std::initializer_list<D2D1_POINT_2F> points, Color c) {
    ImVector<ImVec2> shape;
    for (const auto& p : points) shape.push_back(at(p.x, p.y));
    if (shape.Size < 3) return;
    if (shape.Size > 4) draw_->AddConcavePolyFilled(shape.Data, shape.Size, convert(c)); // Stars
    else draw_->AddConvexPolyFilled(shape.Data, shape.Size, convert(c));
}
void MenuCanvas::push_clip(const Rect& r) { draw_->PushClipRect(corner(r.x, r.y), corner(r.right(), r.bottom()), true); }
void MenuCanvas::pop_clip() { draw_->PopClipRect(); }
void MenuCanvas::atlas_quad(ImVec2 from, ImVec2 to, ImVec2 uv0, ImVec2 uv1, ImU32 color) {
    draw_->PrimReserve(6, 4);
    draw_->PrimRectUV(from, to, uv0, uv1, color);
}

void MenuCanvas::wear(const Rect& r, float strength, Color ink) {
    auto* atlas = ImGui::GetIO().Fonts;
    ImFontAtlasRect tile;
    if (wear_ == ImFontAtlasRectId_Invalid || !atlas->GetCustomRect(wear_, &tile)) {
        wear_ = atlas->AddCustomRect(wear_size, wear_size, &tile);
        if (wear_ == ImFontAtlasRectId_Invalid) return;
        const auto coverage = wear_tile();
        const int bytes = atlas->TexData->BytesPerPixel;
        for (int y = 0; y < wear_size; ++y) {
            auto* row = static_cast<unsigned char*>(atlas->TexData->GetPixelsAt(tile.x, tile.y + y));
            for (int x = 0; x < wear_size; ++x, row += bytes) {
                if (bytes == 4) row[0] = row[1] = row[2] = 255;
                row[bytes - 1] = coverage[y * wear_size + x];
            }
        }
    }
    ink.alpha *= strength;
    const auto color = convert(ink);
    const float step = wear_size * scale_;
    const auto from = at(r.x, r.y), to = at(r.right(), r.bottom());
    for (float y = from.y; y < to.y; y += step) for (float x = from.x; x < to.x; x += step) {
        const float w = std::min(step, to.x - x), h = std::min(step, to.y - y);
        atlas_quad({x, y}, {x + w, y + h}, tile.uv0, {tile.uv0.x + (tile.uv1.x - tile.uv0.x) * w / step, tile.uv0.y + (tile.uv1.y - tile.uv0.y) * h / step}, color);
    }
}
void MenuCanvas::logo(const Rect& r) {
    constexpr int source_size = 160;
    auto* atlas = ImGui::GetIO().Fonts;
    const int size = std::clamp(static_cast<int>(std::lround(r.w * scale_)), 8, source_size);
    ImFontAtlasRect place;
    if (logo_ == ImFontAtlasRectId_Invalid || logo_size_ != size || !atlas->GetCustomRect(logo_, &place)) {
        const auto source = resource(IDR_LOGO);
        if (source.size() != source_size * source_size * 4 || atlas->TexData->BytesPerPixel != 4) return;
        if (logo_ != ImFontAtlasRectId_Invalid) atlas->RemoveCustomRect(logo_);
        logo_ = atlas->AddCustomRect(size, size, &place);
        logo_size_ = size;
        if (logo_ == ImFontAtlasRectId_Invalid) return;
        // Every pixel is the average of what it covers: made once, in its final size.
        const float ratio = static_cast<float>(source_size) / size;
        for (int y = 0; y < size; ++y) {
            auto* out = static_cast<unsigned char*>(atlas->TexData->GetPixelsAt(place.x, place.y + y));
            for (int x = 0; x < size; ++x, out += 4) {
                float sum[4]{}, area{};
                for (int sy = static_cast<int>(y * ratio); sy < std::min<float>(source_size, (y + 1) * ratio); ++sy)
                    for (int sx = static_cast<int>(x * ratio); sx < std::min<float>(source_size, (x + 1) * ratio); ++sx) {
                        const float part = (std::min<float>(sx + 1.F, (x + 1) * ratio) - std::max<float>(static_cast<float>(sx), x * ratio)) *
                            (std::min<float>(sy + 1.F, (y + 1) * ratio) - std::max<float>(static_cast<float>(sy), y * ratio));
                        const auto* p = &source[(static_cast<std::size_t>(sy) * source_size + sx) * 4];
                        for (int i = 0; i < 3; ++i) sum[i] += p[i] * p[3] * part;
                        sum[3] += p[3] * part;
                        area += part;
                    }
                for (int i = 0; i < 3; ++i) out[i] = static_cast<unsigned char>(sum[3] > 0 ? std::min(255.F, sum[i] / sum[3] + .5F) : 255);
                out[3] = static_cast<unsigned char>(area > 0 ? std::min(255.F, sum[3] / area + .5F) : 0);
            }
        }
    }
    const auto from = corner(r.x, r.y);
    atlas_quad(from, {from.x + std::round(r.w * scale_), from.y + std::round(r.h * scale_)}, place.uv0, place.uv1, IM_COL32_WHITE);
}

// ---- Text ----
MenuCanvas::Type MenuCanvas::type(const TypeStyle& style) {
    Type result;
    result.face = &faces_[face_index(style)];
    result.size = style.size * scale_;
    result.tracking = style.tracking * result.size;
    result.glyphs = result.face->font->GetFontBaked(result.size * (result.face->ascent + result.face->descent)); // ImGui counts ascent to descent.
    // Only the large numbers, which have text beside them: ImGui cannot reach a typeface's own equal-width digits.
    if (style.tabular && style.family == tokens::Family::alfa_slab) for (wchar_t c = L'0'; c <= L'9'; ++c) result.digit = std::max(result.digit, result.glyphs->GetCharAdvance(c));
    return result;
}
float MenuCanvas::advance(const Type& type, wchar_t c) {
    return (type.digit > 0 && c >= L'0' && c <= L'9' ? type.digit : type.glyphs->GetCharAdvance(c)) + type.tracking;
}
void MenuCanvas::layout(const std::wstring& source, const TypeStyle& style, const Type& type, float width, bool wrap) {
    text_ = source;
    if (style.upper) for (auto& c : text_) c = static_cast<wchar_t>(std::towupper(c));
    lines_.clear();
    Line line;
    std::size_t space = std::wstring::npos; // The last place this line can break.
    float before_space{};
    for (std::size_t i = 0; i < text_.size(); ++i) {
        const wchar_t c = text_[i];
        if (c == L'\n') { line.to = i; lines_.push_back(line); line = {i + 1, i + 1, 0}; space = std::wstring::npos; continue; }
        const float w = advance(type, c);
        if (c == L' ') { space = i; before_space = line.width; }
        else if (wrap && line.width + w > width && i > line.from) {
            const bool word = space != std::wstring::npos;
            line.to = word ? space : i;
            const float all = line.width;
            if (word) line.width = before_space;
            lines_.push_back(line);
            line = word ? Line{space + 1, 0, all - before_space - advance(type, L' ')} : Line{i, 0, 0};
            space = std::wstring::npos;
        }
        line.width += w;
    }
    line.to = text_.size();
    lines_.push_back(line);
}
float MenuCanvas::text(const std::wstring& source, const TypeStyle& style, const Rect& r, Color c, Align align, bool wrap) {
    if (source.empty() || r.w <= 0) return 0;
    const auto kind = type(style);
    const float room = r.w * scale_, dots = wrap ? 0 : kind.glyphs->GetCharAdvance(L'.') * 3;
    layout(source, style, kind, room, wrap);
    const float line_h = style.line_height, box = (kind.face->ascent + kind.face->descent) * style.size;
    const float top = wrap ? r.y : r.y + (r.h - line_h * lines_.size()) / 2;
    const auto color = convert(c);
    // Two passes: the first use of a letter can move everything in the atlas.
    for (const auto ch : text_) kind.glyphs->FindGlyph(ch);
    float widest{};
    for (std::size_t n = 0; n < lines_.size(); ++n) {
        auto line = lines_[n];
        const bool cut = !wrap && line.width > room + 1;
        if (cut) while (line.to > line.from && line.width + dots > room) line.width -= advance(kind, text_[--line.to]);
        const float width = line.width + (cut ? dots : 0);
        widest = std::max(widest, width);
        const float baseline = std::round(origin_.y + (top + line_h * n + (line_h - box) / 2 + kind.face->ascent * style.size) * scale_);
        float x = origin_.x + r.x * scale_ + (align == Align::center ? (room - width) / 2 : align == Align::trailing ? room - width : 0);
        if (align != Align::leading || style.tracking == 0) x = std::round(x);
        const auto letter = [&](wchar_t ch, float step) {
            const auto* glyph = kind.glyphs->FindGlyph(ch);
            if (glyph && glyph->Visible) {
                const float left = x + (step - glyph->AdvanceX) / 2, y = baseline - kind.glyphs->Ascent; // In the middle of a wider step.
                atlas_quad({left + glyph->X0, y + glyph->Y0}, {left + glyph->X1, y + glyph->Y1}, {glyph->U0, glyph->V0}, {glyph->U1, glyph->V1}, color);
            }
            x += step;
        };
        for (std::size_t i = line.from; i < line.to; ++i) letter(text_[i], advance(kind, text_[i]));
        if (cut) for (int i = 0; i < 3; ++i) letter(L'.', dots / 3);
    }
    return widest / scale_;
}
float MenuCanvas::measure(const std::wstring& source, const TypeStyle& style) {
    layout(source, style, type(style), 0, false);
    float width{};
    for (const auto& line : lines_) width = std::max(width, line.width);
    return std::ceil(width / scale_);
}
float MenuCanvas::measure_height(const std::wstring& source, const TypeStyle& style, float width) {
    if (source.empty()) return 0;
    layout(source, style, type(style), width * scale_, true);
    return lines_.size() * style.line_height;
}
}
