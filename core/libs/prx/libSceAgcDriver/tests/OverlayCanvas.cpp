#include "prx/libSceAgcDriver/Execution/include/OverlayCanvas.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayFrameHistory.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayFrameStats.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using AgcDriver::OverlayAlign;
using AgcDriver::OverlayCanvas;
using AgcDriver::OverlayShape;
using AgcDriver::OverlayShapeKind;
using AgcDriver::OverlayWeight;

void require(bool condition, const std::string& reason) {
    if (!condition) throw std::runtime_error(reason);
}

bool near(float left, float right) {
    return std::fabs(left - right) < 0.01f;
}

void atlasTests() {
    const std::vector<std::uint8_t> pixels = AgcDriver::OverlayAtlasPixels();
    require(pixels.size() == static_cast<std::size_t>(AgcDriver::OverlayAtlasWidth) * AgcDriver::OverlayAtlasHeight, "the atlas has the wrong size");
    OverlayCanvas canvas(1);
    canvas.Text(0, 0, 24, OverlayWeight::Regular, 1, "8");
    canvas.Text(0, 0, 24, OverlayWeight::SemiBold, 1, "8");
    require(canvas.Shapes().size() == 2, "a digit is one shape per weight");
    for (const OverlayShape& shape : canvas.Shapes()) {
        bool inside = false;
        for (int v = 0; v < static_cast<int>(shape.params[3]); ++v) {
            for (int u = 0; u < static_cast<int>(shape.params[2]); ++u) {
                inside = inside || pixels[(static_cast<int>(shape.params[1]) + v) * AgcDriver::OverlayAtlasWidth + static_cast<int>(shape.params[0]) + u] > 8 * 17;
            }
        }
        require(inside, "a glyph cell holds no ink");
    }
    require(canvas.Shapes()[0].params[1] < 128 && canvas.Shapes()[1].params[1] >= 128, "SemiBold is not below Regular");
}

void textTests() {
    const float width = OverlayCanvas::Measure("60.0 FPS", 24, OverlayWeight::Regular);
    require(width > 0, "text has no width");
    require(near(OverlayCanvas::Measure("60.0 FPS", 48, OverlayWeight::Regular), 2 * width), "the width does not follow the size");
    for (const char* symbol : {"°", "·", "×", "→"}) {
        OverlayCanvas drawn(1);
        drawn.Text(0, 0, 24, OverlayWeight::Regular, 1, symbol);
        OverlayCanvas fallback(1);
        fallback.Text(0, 0, 24, OverlayWeight::Regular, 1, "?");
        require(drawn.Shapes().size() == 1 && (drawn.Shapes()[0].params[0] != fallback.Shapes()[0].params[0] || drawn.Shapes()[0].params[1] != fallback.Shapes()[0].params[1]),
                "an extra symbol falls back to a question mark");
    }
    for (const char* unknown : {"中", "\x80", "\xE2\x86"}) {
        require(near(OverlayCanvas::Measure(unknown, 24, OverlayWeight::Regular), OverlayCanvas::Measure("?", 24, OverlayWeight::Regular)), "an unknown byte sequence is not one question mark");
    }

    OverlayCanvas blank(1);
    blank.Text(0, 0, 24, OverlayWeight::Regular, 1, "  ");
    require(blank.Shapes().empty(), "a space draws nothing");

    OverlayCanvas left(2);
    OverlayCanvas right(2);
    left.Text(100, 10, 24, OverlayWeight::Regular, 3, "99");
    require(near(right.Text(100, 10, 24, OverlayWeight::Regular, 3, "99", OverlayAlign::Right), OverlayCanvas::Measure("99", 24, OverlayWeight::Regular)), "Text does not return the width");
    require(near(left.Shapes()[0].x - right.Shapes()[0].x, 2 * OverlayCanvas::Measure("99", 24, OverlayWeight::Regular)), "right alignment is off");
    require(left.Shapes()[0].color == 3 && left.Shapes()[0].kind == OverlayShapeKind::GlyphRegular, "the glyph lost its colour or weight");
    require(left.Shapes()[0].x < left.Shapes()[1].x, "glyphs do not advance");
    for (const OverlayShape& shape : left.Shapes()) {
        require(shape.y >= 2 * 10 - 8 && shape.y + shape.height <= 2 * (10 + OverlayCanvas::LineHeight(24)) + 8, "a digit leaves its line");
    }
    const float x = left.Shapes()[0].x;
    left.Translate(5, 7);
    require(near(left.Shapes()[0].x, x + 5), "Translate did not move");
}

void shapeTests() {
    OverlayCanvas canvas(2);
    canvas.Rect(1, 2, 0, 5, 1);
    canvas.RoundRect(1, 2, 5, 0, 3, 1);
    require(canvas.Shapes().empty(), "an empty rectangle was drawn");
    canvas.RoundRect(1, 2, 10, 4, 9, 1);
    require(near(canvas.Shapes()[0].x, 2) && near(canvas.Shapes()[0].width, 20) && near(canvas.Shapes()[0].params[0], 4), "the corner radius is not scaled and clamped");

    for (const double fraction : {-1.0, 0.0, std::numeric_limits<double>::quiet_NaN()}) {
        OverlayCanvas empty(1);
        empty.Bar(0, 0, 100, 6, fraction, 1, 2);
        empty.Gauge(50, 50, 20, 4, fraction, 1, 2);
        require(empty.Shapes().size() == 2, "an empty bar or gauge drew a fill");
    }
    OverlayCanvas full(1);
    full.Bar(0, 0, 100, 6, 7.0, 1, 2);
    full.Gauge(50, 50, 20, 4, 0.5, 1, 2);
    require(near(full.Shapes()[1].width, 100), "the bar fill is not clamped");
    require(near(full.Shapes()[3].params[3], full.Shapes()[2].params[3] / 2), "half a gauge is not half the sweep");
    require(near(full.Shapes()[2].x, 30) && near(full.Shapes()[2].width, 40), "the gauge is not centred");
}

void graphTests() {
    std::vector<double> values(600, 16.0);
    values[301] = 50.0;
    values[5] = std::numeric_limits<double>::infinity();
    OverlayCanvas canvas(1);
    canvas.Graph(10, 20, 200, 60, values, 50.0, 2, 4);
    require(canvas.Shapes().size() == 100, "the graph does not have one column per line width");
    float highest = 1000;
    for (const OverlayShape& shape : canvas.Shapes()) {
        require(shape.x >= 10 - 0.01f && shape.x + shape.width <= 210 + 0.01f && shape.y >= 20 - 0.01f && shape.y + shape.height <= 80 + 0.01f, "the graph leaves its box");
        highest = std::min(highest, shape.y);
    }
    require(near(highest, 20), "downsampling lost the spike");
    for (std::size_t column = 1; column < canvas.Shapes().size(); ++column) {
        const OverlayShape& before = canvas.Shapes()[column - 1];
        const OverlayShape& after = canvas.Shapes()[column];
        require(before.y <= after.y + after.height && after.y <= before.y + before.height, "the line has a gap");
    }
    OverlayCanvas nothing(1);
    nothing.Graph(0, 0, 100, 40, std::vector<double>{1.0}, 10, 2, 1);
    nothing.Graph(0, 0, 100, 40, values, 0, 2, 1);
    require(nothing.Shapes().empty(), "a graph without data drew");
}

void historyTests() {
    AgcDriver::OverlayFrameHistory history;
    require(history.Summarize().frames == 0 && !history.Summarize().low1Fps && history.Recent(10).empty(), "an empty history has figures");
    history.Add(0);
    history.Add(-1);
    history.Add(std::numeric_limits<double>::quiet_NaN());
    require(history.Size() == 0, "an impossible frame time was kept");
    for (int frame = 0; frame < 99; ++frame) history.Add(10);
    require(!history.Summarize().low1Fps, "a 1% low of fewer than 100 frames");
    history.Add(40);
    AgcDriver::OverlayFrameSummary summary = history.Summarize();
    require(near(static_cast<float>(summary.averageMs), 10.3f) && summary.minimumMs == 10 && summary.maximumMs == 40 && summary.percentile99Ms == 40, "the summary of 100 frames is wrong");
    require(summary.low1Fps && near(static_cast<float>(*summary.low1Fps), 25) && !summary.low01Fps, "the lows of 100 frames are wrong");
    history.Add(12);
    require(history.Recent(2) == std::vector<double>({40, 12}), "the recent frames are not oldest first");
    for (std::size_t frame = 0; frame < AgcDriver::OverlayFrameHistory::Capacity; ++frame) history.Add(frame < 3 ? 100 : 20);
    summary = history.Summarize();
    require(summary.frames == AgcDriver::OverlayFrameHistory::Capacity && summary.minimumMs == 20 && summary.maximumMs == 100, "old frames were not dropped");
    require(summary.low01Fps && near(static_cast<float>(*summary.low01Fps), 10), "the 0.1% low is not the slowest three frames");
    history.Reset();
    require(history.Size() == 0 && history.Recent(5).empty(), "Reset kept frames");
    history.Add(16);
    history.Add(AgcDriver::OverlayFrameHistory::LoadMs);
    require(history.Size() == 0, "a load frame or a frame before it was kept");
    history.Add(AgcDriver::OverlayFrameHistory::LoadMs - 1);
    require(history.Size() == 1, "a slow frame was taken for a load");
}

AgcDriver::OverlayFrameFigures everyFigure() {
    constexpr std::uint64_t GiB = 1024ull * 1024 * 1024;
    constexpr std::uint64_t MiB = 1024ull * 1024;
    AgcDriver::OverlayFrameFigures figures;
    figures.fps = 33;
    figures.frameMs = 29.9;
    figures.gpuMs = 25.7;
    figures.refreshHz = 240;
    figures.summary = {3600, 29.9, 20.2, 38.9, 34.9, 28.0, std::nullopt};
    for (int frame = 0; frame < 600; ++frame) figures.graph.push_back(29.9 + 2.5 * std::sin(frame * 0.9) + 1.5 * std::sin(frame * 0.37));
    figures.latency = {100.4, {{"Sim", 9.2}, {"Submit", 18.1}, {"Present", 0.4}, {"Driver", 14.5}, {"Queue", 31.4}, {"GPU", 26.2}}};
    figures.cpu.processPercent = 17;
    figures.cpu.systemPercent = 32;
    for (int core = 0; core < 32; ++core) figures.cpu.corePercent.push_back(15 + (core * 37) % 55);
    figures.cpu.model = "AMD Ryzen 9 7950X3D 16-Core Processor";
    figures.cpu.cores = 16;
    figures.cpu.threads = 32;
    figures.cpu.l3Bytes = {96 * MiB, 32 * MiB};
    figures.cpu.celsius = 61;
    figures.cpu.placement = true;
    figures.cpu.roles = {{"Frame", "0, 2, 4, 6, 8, 10, 12, 14"}, {"Support", "1, 3, 5, 7, 9, 11, 13, 15"}, {"Background", "16-31"}};
    figures.gpu = {90.0, 2917.0, 58.0, 321.0, 540.0, 30.0, "NVIDIA GeForce RTX 5090", 31 * GiB, "621.40", {2560, 1440}, {3840, 2160}, "FSR Quality"};
    figures.memory = {11571 * MiB, 22835 * MiB, 32563 * MiB, 65229 * MiB, 11674 * MiB, 31437 * MiB, 32154 * MiB,
                      {{"Title textures", 1536 * MiB}, {"Render targets", 1020 * MiB}, {"Title buffers", 1843 * MiB}, {"Streamed textures", 2253 * MiB}, {"Retired textures", 55 * MiB}, {"Alias heaps", 781 * MiB},
                       {"Ray tracing", 345 * MiB}, {"Runtime", 327 * MiB}, {"Upscaler", 630 * MiB}, {"Unused heap room", 1126 * MiB}, {"Driver & other", 1741 * MiB}}};
    figures.loading.streamPool = AgcDriver::OverlayByteUse{3686 * MiB, 6246 * MiB};
    figures.loading.rates = {{"Textures", {}, {}, {}, {}}, {"Models", 21.0, 42.1, 82.0, 173}, {"Texture mips", 673.0, 9.0, 22.0, 31}, {"Other", 16.0, 5.1, 14.0, 49}};
    figures.loading.storageMegabytesPerSecond = 56.5;
    figures.loading.decoding = 0;
    figures.loading.decodingSlots = 16;
    figures.loading.queued = 0;
    figures.runtime = {0, 6840, 15, 0, 0};
    figures.build = "1f6d8cac00+";
    figures.runSeconds = 110;
    figures.frame = 4163;
    return figures;
}

void panelStaysInside(const AgcDriver::OverlayFrameFigures& figures, std::size_t limit) {
    for (const auto [width, height] : {std::pair{1920u, 1080u}, std::pair{1280u, 720u}, std::pair{3840u, 2160u}, std::pair{720u, 1280u}, std::pair{320u, 200u}}) {
        for (const int request : {0, 1, 8}) {
            for (int corner = 0; corner < 4; ++corner) {
                const AgcDriver::OverlayPanel panel = AgcDriver::ComposeOverlayFrameStats(figures, width, height, (corner & 1) != 0, (corner & 2) != 0, request);
                require(panel.x >= 0 && panel.y >= 0 && panel.x + panel.width <= width && panel.y + panel.height <= height, "the panel leaves the target");
                require(!panel.shapes.empty() && panel.shapes.size() <= limit, "the panel has an unexpected number of shapes: " + std::to_string(panel.shapes.size()));
                for (const OverlayShape& shape : panel.shapes) {
                    const float slack = panel.width / 40.0f;
                    require(shape.x >= panel.x - slack && shape.y >= panel.y - slack && shape.x + shape.width <= panel.x + panel.width + slack && shape.y + shape.height <= panel.y + panel.height + slack,
                            "a shape leaves the panel");
                }
            }
        }
    }
}

void frameStatsTests() {
    AgcDriver::OverlayFrameFigures figures;
    figures.fps = 60;
    figures.frameMs = 16.7;
    require(AgcDriver::OverlayBound(figures).empty(), "a bound without GPU time");
    figures.gpuMs = 16.0;
    require(AgcDriver::OverlayBound(figures) == "GPU-bound", "a busy GPU is not the bound");
    figures.gpuMs = 5.0;
    require(AgcDriver::OverlayBound(figures) == "CPU-bound", "an idle GPU is the bound");
    figures.fpsLimit = 60;
    require(AgcDriver::OverlayBound(figures) == "At FPS limit", "the limit is not reported");

    figures.graph.assign(600, 16.7);
    figures.build = "0123456789";
    figures.runSeconds = 3 * 3600 + 25 * 60 + 7;
    figures.frame = 123456789;
    figures.summary.low1Fps = 48.5;
    panelStaysInside(figures, 2048);
    const AgcDriver::OverlayPanel bare = AgcDriver::ComposeOverlayFrameStats(figures, 1920, 1080, false, false, 0);
    require(bare.x == 11 && bare.width == 444, "without a right column 1080p is not one column at the design size");
    require(AgcDriver::ComposeOverlayFrameStats(figures, 1920, 1080, false, false, 6).width > bare.width, "ANYPS5_OVERLAY_SCALE does not scale");

    const AgcDriver::OverlayFrameFigures full = everyFigure();
    panelStaysInside(full, 4096);
    const AgcDriver::OverlayPanel wide = AgcDriver::ComposeOverlayFrameStats(full, 1920, 1080, false, false, 0);
    require(wide.width == 890, "1080p is not two columns at the design size");
    const AgcDriver::OverlayPanel small = AgcDriver::ComposeOverlayFrameStats(full, 1280, 720, false, false, 0);
    require(small.width == 767, "720p is not two columns at the smallest legible size");
    require(AgcDriver::ComposeOverlayFrameStats(full, 720, 1280, false, false, 0).width < 720 * 3 / 4, "a narrow target is not one column");

    AgcDriver::OverlayFrameFigures closed = full;
    closed.latency = {};
    closed.loading = {};
    const AgcDriver::OverlayPanel shorter = AgcDriver::ComposeOverlayFrameStats(closed, 1920, 1080, false, false, 0);
    require(shorter.height < wide.height && shorter.shapes.size() < wide.shapes.size(), "absent sections keep their room");
}

}

int main() {
    try {
        atlasTests();
        textTests();
        shapeTests();
        graphTests();
        historyTests();
        frameStatsTests();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::puts("overlay canvas tests passed");
    return 0;
}
