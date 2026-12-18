#include "prx/libSceAgcDriver/Execution/include/OverlayCanvas.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayFontData.inc"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <numbers>

namespace AgcDriver {

namespace {

static_assert(kOverlayFontRegularAtlasWidth == OverlayAtlasWidth && kOverlayFontSemiBoldAtlasWidth == OverlayAtlasWidth);
static_assert(kOverlayFontRegularAtlasHeight + kOverlayFontSemiBoldAtlasHeight == OverlayAtlasHeight);

constexpr float GaugeStart = 0.75f * std::numbers::pi_v<float>;
constexpr float GaugeSweep = 1.5f * std::numbers::pi_v<float>;

using Glyph = int[8];

std::uint32_t nextCodepoint(std::string_view text, std::size_t& at) {
    const auto lead = static_cast<unsigned char>(text[at++]);
    if (lead < 0x80) return lead;
    std::size_t following = lead >= 0xf0 ? 3 : lead >= 0xe0 ? 2 : lead >= 0xc0 ? 1 : 0;
    if (following == 0) return '?';
    std::uint32_t codepoint = lead & (0x3f >> following);
    for (; following != 0; --following) {
        if (at == text.size() || (static_cast<unsigned char>(text[at]) & 0xc0) != 0x80) return '?';
        codepoint = (codepoint << 6) | (static_cast<unsigned char>(text[at++]) & 0x3f);
    }
    return codepoint;
}

const Glyph& findGlyph(OverlayWeight weight, std::uint32_t codepoint) {
    const auto find = [weight](std::uint32_t wanted) -> const Glyph* {
        const Glyph* first = weight == OverlayWeight::Regular ? std::begin(kOverlayFontRegularGlyphs) : std::begin(kOverlayFontSemiBoldGlyphs);
        const Glyph* last = weight == OverlayWeight::Regular ? std::end(kOverlayFontRegularGlyphs) : std::end(kOverlayFontSemiBoldGlyphs);
        if (wanted >= 32 && wanted <= 126 && last - first > wanted - 32 && static_cast<std::uint32_t>(first[wanted - 32][0]) == wanted) return first + (wanted - 32);
        const Glyph* found = std::lower_bound(first, last, wanted, [](const Glyph& glyph, std::uint32_t value) { return static_cast<std::uint32_t>(glyph[0]) < value; });
        return found != last && static_cast<std::uint32_t>((*found)[0]) == wanted ? found : nullptr;
    };
    const Glyph* glyph = find(codepoint);
    return glyph != nullptr ? *glyph : *find('?');
}

float clampedFraction(double fraction) {
    return fraction > 0 ? static_cast<float>(std::min(fraction, 1.0)) : 0.0f;
}

}

std::vector<std::uint8_t> OverlayAtlasPixels() {
    std::vector<std::uint8_t> pixels;
    pixels.reserve(static_cast<std::size_t>(OverlayAtlasWidth) * OverlayAtlasHeight);
    const auto unpack = [&pixels](std::span<const unsigned long long> words) {
        for (const unsigned long long word : words) {
            for (int nibble = 0; nibble < 16; ++nibble) pixels.push_back(static_cast<std::uint8_t>(((word >> (4 * nibble)) & 15) * 17));
        }
    };
    unpack(kOverlayFontRegularAtlas);
    unpack(kOverlayFontSemiBoldAtlas);
    return pixels;
}

OverlayCanvas::OverlayCanvas(float scale) : scale(scale) {}

float OverlayCanvas::Measure(std::string_view text, float size, OverlayWeight weight) {
    int advance = 0;
    for (std::size_t at = 0; at < text.size();) advance += findGlyph(weight, nextCodepoint(text, at))[7];
    return static_cast<float>(advance) / 64.0f * size / kOverlayFontEmPx;
}

float OverlayCanvas::LineHeight(float size) {
    return kOverlayFontRegularLineHeight / 64.0f * size / kOverlayFontEmPx;
}

float OverlayCanvas::Text(float x, float y, float size, OverlayWeight weight, std::uint32_t color, std::string_view text, OverlayAlign align) {
    const float width = Measure(text, size, weight);
    const float glyphScale = size * scale / kOverlayFontEmPx;
    float pen = (x - (align == OverlayAlign::Left ? 0 : align == OverlayAlign::Center ? width / 2 : width)) * scale;
    const float baseline = std::round(y * scale + kOverlayFontRegularAscent / 64.0f * glyphScale);
    const bool regular = weight == OverlayWeight::Regular;
    const float atlasTop = regular ? 0.0f : static_cast<float>(kOverlayFontRegularAtlasHeight);
    for (std::size_t at = 0; at < text.size();) {
        const Glyph& glyph = findGlyph(weight, nextCodepoint(text, at));
        if (glyph[3] != 0 && glyph[4] != 0) {
            add(regular ? OverlayShapeKind::GlyphRegular : OverlayShapeKind::GlyphSemiBold, pen + glyph[5] * glyphScale, baseline - glyph[6] * glyphScale, glyph[3] * glyphScale,
                glyph[4] * glyphScale, color, static_cast<float>(glyph[1]), atlasTop + glyph[2], static_cast<float>(glyph[3]), static_cast<float>(glyph[4]));
        }
        pen += glyph[7] / 64.0f * glyphScale;
    }
    return width;
}

void OverlayCanvas::Rect(float x, float y, float width, float height, std::uint32_t color) {
    if (width <= 0 || height <= 0) return;
    add(OverlayShapeKind::Rect, x * scale, y * scale, width * scale, height * scale, color);
}

void OverlayCanvas::RoundRect(float x, float y, float width, float height, float radius, std::uint32_t color) {
    if (width <= 0 || height <= 0) return;
    add(OverlayShapeKind::RoundRect, x * scale, y * scale, width * scale, height * scale, color, std::min(radius, std::min(width, height) / 2) * scale);
}

void OverlayCanvas::Bar(float x, float y, float width, float height, double fraction, std::uint32_t track, std::uint32_t fill) {
    RoundRect(x, y, width, height, height / 2, track);
    RoundRect(x, y, width * clampedFraction(fraction), height, height / 2, fill);
}

void OverlayCanvas::Gauge(float centerX, float centerY, float radius, float thickness, double fraction, std::uint32_t track, std::uint32_t fill) {
    const auto arc = [&](float sweep, std::uint32_t color) {
        add(OverlayShapeKind::Arc, (centerX - radius) * scale, (centerY - radius) * scale, 2 * radius * scale, 2 * radius * scale, color, radius * scale, thickness * scale, GaugeStart, sweep);
    };
    arc(GaugeSweep, track);
    const float filled = clampedFraction(fraction);
    if (filled > 0) arc(GaugeSweep * filled, fill);
}

void OverlayCanvas::Graph(float x, float y, float width, float height, std::span<const double> values, double maximum, float thickness, std::uint32_t color, std::optional<std::uint32_t> fill) {
    if (values.size() < 2 || !(maximum > 0) || width <= 0 || height <= thickness) return;
    const auto columns = static_cast<std::size_t>(std::max(1.0f, std::floor(width * scale / std::max(1.0f, thickness * scale))));
    const float columnWidth = width / columns;
    const double step = static_cast<double>(values.size() - 1) / columns;
    const auto value = [&](std::size_t index) { return std::isfinite(values[index]) ? std::clamp(values[index], 0.0, maximum) : 0.0; };
    const auto sample = [&](double position) {
        const auto index = std::min(static_cast<std::size_t>(position), values.size() - 2);
        return std::lerp(value(index), value(index + 1), position - index);
    };
    for (std::size_t column = 0; column < columns; ++column) {
        const double from = column * step;
        const double to = (column + 1) * step;
        double low = std::min(sample(from), sample(to));
        double high = std::max(sample(from), sample(to));
        for (auto index = static_cast<std::size_t>(from) + 1; index < values.size() && index <= to; ++index) {
            low = std::min(low, value(index));
            high = std::max(high, value(index));
        }
        const float travel = height - thickness;
        const float top = y + travel * static_cast<float>(1 - high / maximum);
        const float bottom = y + travel * static_cast<float>(1 - low / maximum) + thickness;
        if (fill) Rect(x + column * columnWidth, bottom, columnWidth, y + height - bottom, *fill);
        Rect(x + column * columnWidth, top, columnWidth, bottom - top, color);
    }
}

void OverlayCanvas::Translate(float pixelsX, float pixelsY) {
    for (OverlayShape& shape : shapes) {
        shape.x += pixelsX;
        shape.y += pixelsY;
    }
}

void OverlayCanvas::add(OverlayShapeKind kind, float x, float y, float width, float height, std::uint32_t color, float p0, float p1, float p2, float p3) {
    shapes.push_back({x, y, width, height, {p0, p1, p2, p3}, color, kind});
}

}
