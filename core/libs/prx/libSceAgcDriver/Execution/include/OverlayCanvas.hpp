#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYCANVAS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYCANVAS_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace AgcDriver {

enum class OverlayShapeKind : std::uint32_t { Rect = 0, RoundRect = 1, Arc = 2, GlyphRegular = 3, GlyphSemiBold = 4 };
enum class OverlayWeight : std::uint8_t { Regular, SemiBold };
enum class OverlayAlign : std::uint8_t { Left, Center, Right };

// One instance of the overlay draw, in target pixels. params: RoundRect {radius}; Arc {outer radius, thickness, start, sweep},
// angles in radians from +x turning towards +y; glyphs {u, v, width, height} in atlas texels.
struct OverlayShape {
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
    float params[4] = {};
    std::uint32_t color = 0;
    OverlayShapeKind kind = OverlayShapeKind::Rect;
};
static_assert(sizeof(OverlayShape) == 40);

inline constexpr std::uint32_t OverlayAtlasWidth = 512;
inline constexpr std::uint32_t OverlayAtlasHeight = 256;

// R8 signed distance field, Regular above SemiBold.
std::vector<std::uint8_t> OverlayAtlasPixels();

// Takes layout units and emits shapes scaled to pixels.
class OverlayCanvas {
public:
    explicit OverlayCanvas(float scale);

    static float Measure(std::string_view text, float size, OverlayWeight weight);
    static float LineHeight(float size);

    // (x, y) is the top of the line at the left, centre or right of the text. Returns the width.
    float Text(float x, float y, float size, OverlayWeight weight, std::uint32_t color, std::string_view text, OverlayAlign align = OverlayAlign::Left);
    void Rect(float x, float y, float width, float height, std::uint32_t color);
    void RoundRect(float x, float y, float width, float height, float radius, std::uint32_t color);
    void Bar(float x, float y, float width, float height, double fraction, std::uint32_t track, std::uint32_t fill);
    void Gauge(float centerX, float centerY, float radius, float thickness, double fraction, std::uint32_t track, std::uint32_t fill);
    // fill, if given, colours the area under the line.
    void Graph(float x, float y, float width, float height, std::span<const double> values, double maximum, float thickness, std::uint32_t color, std::optional<std::uint32_t> fill = {});

    void Translate(float pixelsX, float pixelsY);
    float Scale() const { return scale; }
    const std::vector<OverlayShape>& Shapes() const { return shapes; }

private:
    void add(OverlayShapeKind kind, float x, float y, float width, float height, std::uint32_t color, float p0 = 0, float p1 = 0, float p2 = 0, float p3 = 0);

    float scale;
    std::vector<OverlayShape> shapes;
};

}

#endif
