#include "prx/libSceAgcDriver/Execution/include/OverlayFrameStats.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <string_view>

namespace AgcDriver {

namespace {

// Layout units. The panel is 0.435 pixels a unit at 1080p and, unless asked for or forced by the target, not below 0.375.
constexpr float DesignScale = 0.435f;
constexpr float SmallestScale = 0.375f;
constexpr float Margin = 20;
constexpr float Padding = 30;
constexpr float Column = 706;
constexpr float ColumnGap = 63;
constexpr float Ascent = 0.969f;
constexpr std::string_view Separator = " · ";

using enum OverlayShade;
constexpr OverlayWeight Regular = OverlayWeight::Regular;
constexpr OverlayWeight SemiBold = OverlayWeight::SemiBold;

std::uint32_t shade(OverlayShade value) {
    return static_cast<std::uint32_t>(value);
}

std::string number(double value, int decimals) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.*f", decimals, std::isfinite(value) ? std::clamp(value, 0.0, 9999999.0) : 0.0);
    return text;
}

std::string grouped(std::uint64_t value) {
    std::string text = std::to_string(value);
    for (std::size_t at = text.size(); at > 3; at -= 3) text.insert(at - 3, ",");
    return text;
}

std::string bytes(std::uint64_t value) {
    constexpr double Megabyte = 1024.0 * 1024.0;
    const double megabytes = static_cast<double>(value) / Megabyte;
    return megabytes >= 1024 ? number(megabytes / 1024, 1) + " GB" : number(megabytes, 0) + " MB";
}

std::string join(const std::vector<std::string>& parts, std::string_view separator = Separator) {
    std::string text;
    for (const std::string& part : parts) {
        if (part.empty()) continue;
        if (!text.empty()) text += separator;
        text += part;
    }
    return text;
}

std::string size(const OverlaySize& extent) {
    if (extent.width == 0 || extent.height == 0) return {};
    return std::to_string(extent.width) + "×" + std::to_string(extent.height);
}

std::string footer(const OverlayFrameFigures& figures) {
    char time[32];
    std::snprintf(time, sizeof(time), "%02llu:%02llu:%02llu", static_cast<unsigned long long>(figures.runSeconds / 3600), static_cast<unsigned long long>(figures.runSeconds / 60 % 60),
                  static_cast<unsigned long long>(figures.runSeconds % 60));
    return join({figures.build, time, "frame " + grouped(figures.frame)});
}

struct Painter {
    OverlayCanvas& canvas;

    // y is the baseline.
    float Text(float x, float y, float size, OverlayShade color, std::string_view line, OverlayWeight weight = Regular, OverlayAlign align = OverlayAlign::Left) {
        return canvas.Text(x, y - Ascent * size, size, weight, shade(color), line, align);
    }
    // Text cut with an ellipsis to at most width.
    float Fitted(float x, float y, float size, float width, OverlayShade color, std::string line, OverlayWeight weight = Regular, OverlayAlign align = OverlayAlign::Left) {
        if (OverlayCanvas::Measure(line, size, weight) > width) {
            while (!line.empty() && OverlayCanvas::Measure(line + "...", size, weight) > width) {
                while (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xc0) == 0x80) line.pop_back();
                if (!line.empty()) line.pop_back();
            }
            line += "...";
        }
        return Text(x, y, size, color, line, weight, align);
    }
    void Box(float x, float y, float width, float height, float radius, OverlayShade color) { canvas.RoundRect(x, y, width, height, radius, shade(color)); }
    void Fill(float x, float y, float width, float height, OverlayShade color) { canvas.Rect(x, y, width, height, shade(color)); }
    void Dot(float x, float y, float diameter, OverlayShade color) { Box(x, y, diameter, diameter, diameter / 2, color); }
    void Dashes(float x, float y, float width, OverlayShade color) {
        for (float at = 0; at < width; at += 18) Fill(x + at, y - 1, std::min(10.0f, width - at), 2, color);
    }
    void Title(float x, float baseline, OverlayShade color, std::string_view title) {
        Box(x, baseline - 18, 6, 21, 3, color);
        Text(x + 19, baseline, 23, color, title, SemiBold);
    }
    // A label at the left, a value at the right.
    void Row(float x, float baseline, float width, std::string_view label, const std::string& value, OverlayShade color = OverlayShade::Text) {
        const float labelWidth = Fitted(x, baseline, 23, width / 2, Dim, std::string(label));
        Fitted(x + width, baseline, 23, width - labelWidth - 16, color, value, Regular, OverlayAlign::Right);
    }
    void Gauge(float x, float y, double percent, OverlayShade color, std::string_view label) {
        constexpr float Radius = 49;
        constexpr float Thickness = 9;
        const double fraction = percent > 0 ? std::min(percent / 100.0, 1.0) : 0.0;
        canvas.Gauge(x, y, Radius, Thickness, fraction, shade(Track), shade(color));
        const auto cap = [&](double at, OverlayShade capColor) {
            const double angle = (0.75 + 1.5 * at) * std::numbers::pi;
            const float middle = Radius - Thickness / 2;
            Dot(x + middle * static_cast<float>(std::cos(angle)) - Thickness / 2, y + middle * static_cast<float>(std::sin(angle)) - Thickness / 2, Thickness, capColor);
        };
        cap(1, fraction >= 1 ? color : Track);
        cap(0, fraction > 0 ? color : Track);
        if (fraction > 0) cap(fraction, color);
        Text(x, y + 9, 25, OverlayShade::Text, number(percent, 0) + "%", SemiBold, OverlayAlign::Center);
        Text(x, y + 53, 20, Dim, label, Regular, OverlayAlign::Center);
    }
};

constexpr float HeaderHeight = 400;

void drawHeader(Painter& paint, const OverlayFrameFigures& figures, float x) {
    const float fpsWidth = paint.Text(x, 89, 70, Text, number(figures.fps, figures.fps < 10 || figures.sections ? 1 : 0), SemiBold);
    paint.Text(x + fpsWidth + 14, 86, 24, Good, "FPS", SemiBold);
    const std::string frame = number(figures.frameMs, 1) + " ms";
    float taken = paint.Text(x + Column, 66, 36, Text, frame, SemiBold, OverlayAlign::Right);
    if (figures.gpuMs) taken = std::max(taken, paint.Text(x + Column, 98, 23, Dim, "GPU " + number(*figures.gpuMs, 1) + " ms", Regular, OverlayAlign::Right));
    if (const std::string bound = OverlayBound(figures); !bound.empty()) {
        const float width = OverlayCanvas::Measure(bound, 20, SemiBold) + 28;
        const float left = x + Column - taken - 18 - width;
        paint.Box(left, 72, width, 29, 14.5f, Track);
        paint.Text(left + 14, 93, 20, Violet, bound, SemiBold);
    }

    constexpr float Top = 122;
    constexpr float Height = 124;
    paint.Box(x, Top, Column, Height, 12, Track);
    const double longest = figures.graph.empty() ? 0.0 : *std::max_element(figures.graph.begin(), figures.graph.end());
    const double ceiling = 10 * std::ceil(std::max(100.0 / 3, std::isfinite(longest) ? 1.5 * longest : 0.0) / 10);
    const auto level = [&](double milliseconds) {
        return Top + 4 + (Height - 8) * static_cast<float>(1 - std::clamp(milliseconds / ceiling, 0.0, 1.0));
    };
    paint.canvas.Graph(x + 2, Top + 4, Column - 4, Height - 8, figures.graph, ceiling, 3, shade(Good), shade(Fill));
    paint.Text(x + 12, Top + 24, 19, Dim, number(ceiling, 0) + " ms");
    std::optional<float> refresh;
    if (figures.refreshHz && *figures.refreshHz > 0) {
        refresh = std::min(level(1000.0 / *figures.refreshHz), Top + Height - 10);
        const std::string label = number(*figures.refreshHz, 0) + " Hz";
        const float width = paint.Text(x + Column - 8, *refresh + 6, 19, Dim, label, Regular, OverlayAlign::Right);
        paint.Dashes(x + 8, *refresh, Column - 24 - width, Dim);
    }
    if (figures.summary.low1Fps && *figures.summary.low1Fps > 0) {
        float low = std::max(level(1000.0 / *figures.summary.low1Fps), Top + 14);
        if (refresh && std::abs(*refresh - low) < 20) low = *refresh - 20;
        const float width = paint.Text(x + Column - 8, low + 3, 19, Busy, "1%", SemiBold, OverlayAlign::Right);
        paint.Dashes(x + 8, low, Column - 24 - width, Busy);
    }

    const OverlayFrameSummary& summary = figures.summary;
    const bool measured = summary.averageMs > 0;
    const auto figure = [&](float left, float baseline, std::string_view label, std::optional<double> value, int decimals, std::size_t needed = 0) {
        if (value) paint.Text(x + left, baseline, 31, Text, number(*value, decimals), SemiBold);
        else if (needed) paint.Text(x + left, baseline, 24, Dim, std::to_string(figures.historyFrames) + " / " + std::to_string(needed), SemiBold);
        else paint.Box(x + left, baseline - 12, 30, 4, 2, Dim);
        paint.Text(x + left, baseline + 31, 22, Dim, label);
    };
    const auto ms = [measured](double value) { return measured ? std::optional<double>(value) : std::nullopt; };
    figure(0, 294, "Avg ms", ms(summary.averageMs), 1);
    figure(236, 294, "1% low fps", summary.low1Fps, 0, 100);
    figure(471, 294, "0.1% low fps", summary.low01Fps, 0, 1000);
    figure(0, 369, "Min ms", ms(summary.minimumMs), 1);
    figure(236, 369, "Max ms", ms(summary.maximumMs), 1);
    figure(471, 369, "99th pct ms", ms(summary.percentile99Ms), 1);
}

float drawLatency(Painter& paint, const OverlayLatencyFigures& latency, float x, float y) {
    double sum = 0;
    for (const OverlayLatencyStage& stage : latency.stages) sum += std::max(0.0, stage.ms);
    if (!latency.totalMs && !(sum > 0)) return y;
    paint.Text(x, y + 43, 23, Dim, "Latency");
    paint.Text(x + Column, y + 43, 23, Text, number(latency.totalMs.value_or(sum), 1) + " ms", SemiBold, OverlayAlign::Right);
    if (!(sum > 0)) return y + 43;
    constexpr std::array<OverlayShade, 6> Colors{Good, BlueLight, TealDark, BluePale, BlueDark, Violet};
    float left = x;
    float legend = x;
    float baseline = y + 109;
    for (std::size_t index = 0; index < latency.stages.size(); ++index) {
        const OverlayLatencyStage& stage = latency.stages[index];
        const OverlayShade color = Colors[index % Colors.size()];
        const float width = Column * static_cast<float>(std::max(0.0, stage.ms) / sum);
        paint.Fill(left, y + 62, std::max(0.0f, width - 2), 17, color);
        left += width;
        const float needed = 20 + OverlayCanvas::Measure(stage.name, 20, Regular);
        if (legend + needed > x + Column && legend > x) {
            legend = x;
            baseline += 29;
        }
        paint.Dot(legend, baseline - 13, 12, color);
        paint.Fitted(legend + 20, baseline, 20, Column - 20, Dim, stage.name);
        legend += needed + 18;
    }
    return baseline;
}

std::string topology(const OverlayCpuFigures& cpu) {
    std::string caches;
    for (const std::uint64_t cache : cpu.l3Bytes) caches += (caches.empty() ? "L3 " : " + ") + number(static_cast<double>(cache) / (1024.0 * 1024.0), 0);
    if (!caches.empty()) caches += " MB";
    std::vector<std::string> parts{cpu.cores ? std::to_string(*cpu.cores) + " cores" : std::string(), cpu.threads ? std::to_string(*cpu.threads) + " threads" : std::string(), caches};
    if (cpu.celsius) parts.push_back((join(parts).empty() ? "Temperature " : "") + std::to_string(*cpu.celsius) + " °C");
    return join(parts);
}

float drawCpu(Painter& paint, const OverlayCpuFigures& cpu, float x, float y) {
    const std::string facts = topology(cpu);
    const bool dials = cpu.processPercent || cpu.systemPercent || !cpu.corePercent.empty();
    if (!dials && facts.empty() && cpu.model.empty() && !cpu.placement && cpu.roles.empty()) return y;
    const float title = y + 74;
    paint.Title(x, title, Violet, "CPU");
    paint.Fitted(x + Column, title, 22, Column - 110, Dim, cpu.model, Regular, OverlayAlign::Right);
    float end = title;
    if (dials) {
        float left = 0;
        const auto gauge = [&](const std::optional<double>& percent, std::string_view label) {
            if (!percent) return;
            paint.Gauge(x + left + 49, title + 75, *percent, Violet, label);
            left += 118;
        };
        gauge(cpu.processPercent, "Process");
        gauge(cpu.systemPercent, "System");
        if (left > 0) left += 12;
        if (const std::size_t count = cpu.corePercent.size(); count != 0) {
            const std::size_t rows = count <= 8 ? 1 : std::max<std::size_t>(2, (count + 31) / 32);
            const std::size_t perRow = (count + rows - 1) / rows;
            const float step = std::min(60.0f, (Column - left + 3) / perRow);
            const float height = (99.0f - 7 * (rows - 1)) / rows;
            for (std::size_t core = 0; core < count; ++core) {
                const float cellX = x + left + step * (core % perRow);
                const float cellY = title + 25 + (height + 7) * (core / perRow);
                const float load = height * static_cast<float>(cpu.corePercent[core] > 0 ? std::min(cpu.corePercent[core] / 100.0, 1.0) : 0.0);
                paint.Box(cellX, cellY, step - 3, height, 3, Track);
                paint.Box(cellX, cellY + height - load, step - 3, load, 3, Violet);
            }
        }
        end = title + 130;
    }
    const auto line = [&] { return end = end == title ? title + 38 : end + (end == title + 130 ? 36 : 33); };
    if (!facts.empty()) paint.Fitted(x, line(), 22, Column, Dim, facts);
    const auto role = [](const OverlayCpuRole& entry) { return entry.name + " " + entry.processors; };
    std::size_t next = 0;
    if (cpu.placement) {
        const float baseline = line();
        float width = paint.Text(x, baseline, 22, *cpu.placement ? Violet : Dim, *cpu.placement ? "Placement on" : "Placement off");
        if (!cpu.roles.empty()) paint.Fitted(x + width, baseline, 22, Column - width, Dim, std::string(Separator) + role(cpu.roles[next++]));
    }
    std::vector<std::string> rest;
    for (; next < cpu.roles.size(); ++next) rest.push_back(role(cpu.roles[next]));
    if (!rest.empty()) paint.Fitted(x, line(), 22, Column, Dim, join(rest));
    return end;
}

float drawGpu(Painter& paint, const OverlayGpuFigures& gpu, float x, float y) {
    std::vector<std::pair<std::string_view, std::string>> rows;
    if (gpu.clockMhz) rows.emplace_back("Clock", grouped(static_cast<std::uint64_t>(std::max(0.0, *gpu.clockMhz))) + " MHz");
    if (gpu.celsius) rows.emplace_back("Temperature", number(*gpu.celsius, 0) + " °C");
    if (gpu.powerWatts) rows.emplace_back("Power", number(*gpu.powerWatts, 0) + (gpu.powerLimitWatts ? " / " + number(*gpu.powerLimitWatts, 0) : std::string()) + " W");
    if (gpu.fanPercent) rows.emplace_back("Fan", number(*gpu.fanPercent, 0) + "%");
    const std::string specs = join({gpu.vramBytes ? number(static_cast<double>(*gpu.vramBytes) / (1024.0 * 1024.0 * 1024.0), 0) + " GB" : std::string(), gpu.driver.empty() ? std::string() : "driver " + gpu.driver});
    const std::string resolution = join({size(gpu.render), size(gpu.output)}, " → ");
    if (!gpu.loadPercent && rows.empty() && gpu.name.empty() && specs.empty() && resolution.empty() && gpu.upscaler.empty()) return y;
    const float title = y + 75;
    paint.Title(x, title, Violet, "GPU");
    paint.Fitted(x + Column, title, 22, Column - 110, Dim, gpu.name, Regular, OverlayAlign::Right);
    float end = title;
    const float left = gpu.loadPercent ? 137.0f : 0.0f;
    for (std::size_t index = 0; index < rows.size(); ++index) {
        end = title + 48 + 35 * index;
        paint.Row(x + left, end, Column - left, rows[index].first, rows[index].second);
    }
    if (gpu.loadPercent) {
        paint.Gauge(x + 49, title + 74, *gpu.loadPercent, Pink, "Load");
        end = std::max(end, title + 127);
    }
    if (!specs.empty()) paint.Fitted(x, end += 38, 22, Column, Dim, specs);
    if (!resolution.empty() || !gpu.upscaler.empty()) {
        end += 36;
        const float width = resolution.empty() ? 0 : paint.Text(x, end, 23, Text, resolution);
        paint.Fitted(x + Column, end, 23, Column - width - 20, Violet, gpu.upscaler, SemiBold, OverlayAlign::Right);
    }
    return end;
}

float drawMemory(Painter& paint, const OverlayMemoryFigures& memory, float x, float y) {
    const auto text = [](const std::optional<std::uint64_t>& value, std::string_view prefix) { return value ? std::string(prefix) + bytes(*value) : std::string(); };
    const auto part = [](std::uint64_t value, std::uint64_t whole) { return whole == 0 ? 0.0f : static_cast<float>(std::min(1.0, static_cast<double>(value) / whole)); };
    std::string system = text(memory.systemUsedBytes, "system ");
    if (memory.systemTotalBytes) system = (system.empty() ? "system " : system + " / ") + bytes(*memory.systemTotalBytes);
    const std::string ram = join({text(memory.processBytes, ""), text(memory.commitBytes, "commit "), system});
    const std::string vram = join({text(memory.vramUsedBytes, ""), text(memory.vramBudgetBytes, "budget "), text(memory.vramTotalBytes, "")});
    std::uint64_t pooled = 0;
    for (const OverlayPool& pool : memory.pools) pooled += pool.bytes;
    if (ram.empty() && vram.empty() && memory.pools.empty()) return y;
    paint.Title(x, y + 83, Pink, "Memory");
    float end = y + 83;
    const auto heading = [&](std::string_view label, const std::string& value) {
        end += 47;
        const float width = paint.Text(x, end, 23, Text, label, SemiBold);
        paint.Fitted(x + Column, end, 22, Column - width - 16, Dim, value, Regular, OverlayAlign::Right);
    };
    if (!ram.empty()) {
        heading("RAM", ram);
        if (const std::uint64_t total = memory.systemTotalBytes.value_or(0); total != 0) {
            paint.Box(x, end + 17, Column, 12, 6, Track);
            if (memory.systemUsedBytes) paint.Box(x, end + 17, Column * part(*memory.systemUsedBytes, total), 12, 6, PinkDeep);
            if (memory.processBytes) paint.Box(x, end + 17, Column * part(*memory.processBytes, total), 12, 6, Pink);
            end += 26;
        }
    }
    if (!vram.empty()) {
        heading("VRAM", vram);
        const std::uint64_t whole = memory.vramTotalBytes.value_or(memory.vramBudgetBytes.value_or(0));
        if (memory.vramUsedBytes && whole != 0) {
            paint.Box(x, end + 17, Column, 12, 6, Track);
            paint.Box(x, end + 17, Column * part(*memory.vramUsedBytes, whole), 12, 6, Teal);
            if (memory.vramTotalBytes && memory.vramBudgetBytes) paint.Box(x + (Column - 4) * part(*memory.vramBudgetBytes, whole), end + 12, 4, 22, 2, Text);
            end += 26;
        }
    }
    if (!memory.pools.empty()) {
        heading("VRAM pools", bytes(pooled) + (memory.vramBudgetBytes ? " / " + bytes(*memory.vramBudgetBytes) : std::string()));
        constexpr std::array<OverlayShade, 4> Colors{Teal, TealLight, TealDark, BluePale};
        const std::uint64_t whole = std::max(pooled, memory.vramBudgetBytes.value_or(0));
        paint.Box(x, end + 17, Column, 15, 3, Track);
        float left = x;
        for (std::size_t index = 0; index < memory.pools.size(); ++index) {
            const float width = Column * part(memory.pools[index].bytes, whole);
            paint.Fill(left, end + 17, std::max(0.0f, width - 2), 15, Colors[index % Colors.size()]);
            left += width;
        }
        const float first = end + 71;
        for (std::size_t index = 0; index < memory.pools.size(); ++index) {
            const float cell = x + (index % 2) * 368;
            end = first + 31.5f * (index / 2);
            paint.Dot(cell, end - 13, 12, Colors[index % Colors.size()]);
            const float width = paint.Text(cell + 338, end, 20, Text, bytes(memory.pools[index].bytes), Regular, OverlayAlign::Right);
            paint.Fitted(cell + 20, end, 20, 338 - 20 - width - 12, Dim, memory.pools[index].name);
        }
    }
    return end;
}

float drawRows(Painter& paint, float x, float y, OverlayShade color, std::string_view title, const std::vector<std::pair<std::string, std::pair<std::string, OverlayShade>>>& rows) {
    if (rows.empty()) return y;
    const float baseline = y + 82;
    paint.Title(x, baseline, color, title);
    float end = baseline;
    for (std::size_t index = 0; index < rows.size(); ++index) {
        end = baseline + 49 + 35 * index;
        paint.Row(x, end, Column, rows[index].first, rows[index].second.first, rows[index].second.second);
    }
    return end;
}

float drawLoading(Painter& paint, const OverlayLoadFigures& loading, float x, float y) {
    std::vector<std::pair<std::string, std::pair<std::string, OverlayShade>>> rows;
    if (loading.streamPool) rows.push_back({"Stream pool", {bytes(loading.streamPool->used) + " / " + bytes(loading.streamPool->capacity), Text}});
    for (const OverlayLoadRate& rate : loading.rates) {
        const std::string value = join({rate.perSecond ? number(*rate.perSecond, 0) + "/s" : std::string(), rate.megabytesPerSecond ? number(*rate.megabytesPerSecond, 1) + " MB/s" : std::string(),
                                        rate.milliseconds ? number(*rate.milliseconds, 0) + " ms" : std::string(), rate.maximum ? "max " + grouped(*rate.maximum) : std::string()});
        rows.push_back({rate.name, value.empty() ? std::pair{std::string("idle"), Dim} : std::pair{value, Text}});
    }
    std::string decoding = loading.decoding ? std::to_string(*loading.decoding) : std::string();
    if (!decoding.empty()) decoding += (loading.decodingSlots ? " / " + std::to_string(*loading.decodingSlots) : std::string()) + " decoding";
    const std::string storage = join({loading.storageMegabytesPerSecond ? number(*loading.storageMegabytesPerSecond, 1) + " MB/s" : std::string(), decoding,
                                      loading.queued ? std::to_string(*loading.queued) + " queued" : std::string()});
    if (!storage.empty()) rows.push_back({"Storage", {storage, Text}});
    return drawRows(paint, x, y, Pink, "Loading", rows);
}

float drawRuntime(Painter& paint, const OverlayRuntimeFigures& runtime, float x, float y) {
    std::vector<std::pair<std::string, std::pair<std::string, OverlayShade>>> rows;
    const auto counted = [](const std::optional<std::uint64_t>& value, std::string_view unit) { return value ? grouped(*value) + " " + std::string(unit) : std::string(); };
    if (const std::string pipelines = join({counted(runtime.pipelinesMaking, "making"), counted(runtime.pipelinesMade, "made")}); !pipelines.empty()) rows.push_back({"Pipelines", {pipelines, Text}});
    if (runtime.drawsSkipped) rows.push_back({"Draws skipped (unmade)", {grouped(*runtime.drawsSkipped), *runtime.drawsSkipped != 0 ? Busy : Text}});
    if (const std::string translations = join({counted(runtime.translationsPending, "pending"), counted(runtime.translationMisses, "misses")}); !translations.empty()) rows.push_back({"Translations", {translations, Text}});
    if (runtime.refusedShaders) rows.push_back({"Refused shaders", {grouped(*runtime.refusedShaders), *runtime.refusedShaders != 0 ? Busy : Text}});
    return drawRows(paint, x, y, Dim, "Runtime", rows);
}

bool hasRightColumn(const OverlayFrameFigures& figures) {
    if (figures.sections && !figures.sections->empty()) return true;
    OverlayCanvas canvas(1);
    Painter paint{canvas};
    float y = drawMemory(paint, figures.memory, 0, 0);
    y = drawLoading(paint, figures.loading, 0, y);
    return drawRuntime(paint, figures.runtime, 0, y) > 0;
}

constexpr std::size_t FlagLines = 6;

// Flags packed into lines of the given width; the ones that do not fit are counted, never cut silently.
std::vector<std::string> flagLines(const std::vector<std::string>& flags, float width) {
    if (flags.empty()) return {"Flags: none"};
    std::vector<std::string> lines{"Flags:"};
    std::size_t shown = 0;
    for (; shown < flags.size(); ++shown) {
        const std::string joined = lines.back() + " " + flags[shown];
        if (OverlayCanvas::Measure(joined, 19, Regular) <= width) {
            lines.back() = joined;
            continue;
        }
        if (lines.size() == FlagLines) break;
        lines.push_back(flags[shown]);
    }
    if (shown < flags.size()) lines.push_back("+" + std::to_string(flags.size() - shown) + " more");
    return lines;
}

struct Extent {
    float width;
    float height;
    float footerY;
};

Extent drawPanel(OverlayCanvas& canvas, const OverlayFrameFigures& figures, bool twoColumns) {
    Painter paint{canvas};
    float left = HeaderHeight;
    left = drawLatency(paint, figures.latency, Padding, left);
    left = drawCpu(paint, figures.cpu, Padding, left);
    left = drawGpu(paint, figures.gpu, Padding, left);
    const float x = twoColumns ? Padding + Column + ColumnGap : Padding;
    // The first section of the right column has its title at 54.
    float right = twoColumns ? 54.0f - 83 : left;
    right = drawMemory(paint, figures.memory, x, right);
    right = drawLoading(paint, figures.loading, x, right);
    right = drawRuntime(paint, figures.runtime, x, right);
    if (figures.sections) {
        for (const auto& section : *figures.sections) {
            paint.Title(x, right += 60, section.color, section.title);
            right += 10;
            for (const auto& row : section.rows) paint.Row(x, right += 35, Column, row.label, row.value);
        }
    }
    const float width = twoColumns ? 2 * Column + ColumnGap : Column;
    const float columns = std::max({left, right, 0.0f});
    float end = columns;
    for (const std::string& line : figures.details) paint.Fitted(Padding, end += 27, 19, width, Text, line);
    end += 40;
    const float footerY = end;
    if (figures.flags) {
        for (const std::string& line : flagLines(*figures.flags, width)) paint.Fitted(Padding, end += 27, 19, width, Dim, line);
    }
    const Extent extent{2 * Padding + width, end + Padding, footerY};
    if (twoColumns) paint.Fill(Padding + Column + ColumnGap / 2, Padding, 2, columns - Padding, Track);
    return extent;
}

}

OverlayShadeTable OverlayBaseShades() {
    OverlayShadeTable colors{};
    const auto set = [&colors](OverlayShade color, float red, float green, float blue, float alpha = 1.0f) { colors[shade(color)] = {red, green, blue, alpha}; };
    set(Panel, 0.10f, 0.10f, 0.12f, 0.90f);
    set(Text, 1.0f, 1.0f, 1.0f);
    set(Dim, 0.62f, 0.64f, 0.68f);
    set(Good, 0.22f, 0.74f, 0.97f);
    set(Busy, 0.98f, 0.75f, 0.14f);
    set(Track, 0.18f, 0.19f, 0.22f);
    set(Fill, 0.22f, 0.74f, 0.97f, 0.14f);
    set(BlueLight, 0.55f, 0.84f, 0.99f);
    set(BluePale, 0.76f, 0.93f, 0.97f);
    set(BlueDark, 0.11f, 0.33f, 0.45f);
    set(Violet, 0.53f, 0.55f, 0.97f);
    set(Pink, 0.96f, 0.45f, 0.71f);
    set(PinkDeep, 0.62f, 0.28f, 0.47f);
    set(Teal, 0.18f, 0.83f, 0.75f);
    set(TealLight, 0.51f, 0.90f, 0.83f);
    set(TealDark, 0.09f, 0.52f, 0.48f);
    return colors;
}

std::string OverlayBound(const OverlayFrameFigures& figures) {
    if (figures.fpsLimit > 0 && figures.fps >= figures.fpsLimit * 0.97) return "At FPS limit";
    if (!figures.gpuMs || !(figures.frameMs > 0)) return {};
    return *figures.gpuMs >= figures.frameMs * 0.9 ? "GPU-bound" : "CPU-bound";
}

OverlayFrameLayout LayoutOverlayFrameStats(const OverlayFrameFigures& figures, std::uint32_t targetWidth, std::uint32_t targetHeight, bool right, bool bottom, std::int32_t scaleRequest) {
    const float wanted = scaleRequest > 0 ? scaleRequest / 3.0f * DesignScale : std::max(targetHeight / 1080.0f * DesignScale, SmallestScale);
    OverlayCanvas measure(1);
    const auto scaleFor = [&](const Extent& extent) { return std::min({wanted, targetWidth / (extent.width + 2 * Margin), targetHeight / (extent.height + 2 * Margin)}); };
    bool twoColumns = hasRightColumn(figures);
    Extent extent = drawPanel(measure, figures, twoColumns);
    if (twoColumns && scaleFor(extent) < wanted) {
        const Extent narrow = drawPanel(measure, figures, false);
        if (scaleFor(narrow) > scaleFor(extent)) {
            extent = narrow;
            twoColumns = false;
        }
    }
    const float scale = scaleFor(extent);
    OverlayCanvas canvas(scale);
    canvas.RoundRect(0, 0, extent.width, extent.height, 24, shade(Panel));
    drawPanel(canvas, figures, twoColumns);

    OverlayPanel panel;
    panel.width = static_cast<std::uint32_t>(std::floor(extent.width * scale));
    panel.height = static_cast<std::uint32_t>(std::floor(extent.height * scale));
    const auto margin = static_cast<std::int32_t>(Margin * scale);
    panel.x = right ? static_cast<std::int32_t>(targetWidth - panel.width) - margin : margin;
    panel.y = bottom ? static_cast<std::int32_t>(targetHeight - panel.height) - margin : margin;
    canvas.Translate(static_cast<float>(panel.x), static_cast<float>(panel.y));
    panel.shapes = canvas.Shapes();
    return {std::move(panel), scale, extent.footerY, extent.width - 2 * Padding};
}

OverlayPanel OverlayFrameLayout::Compose(const OverlayFrameFigures& figures) const {
    OverlayCanvas canvas(scale);
    Painter paint{canvas};
    drawHeader(paint, figures, Padding);
    paint.Fitted(Padding, footerY, 19, textWidth, Dim, footer(figures));
    canvas.Translate(static_cast<float>(panel.x), static_cast<float>(panel.y));
    OverlayPanel result{{}, panel.x, panel.y, panel.width, panel.height};
    result.shapes.reserve(panel.shapes.size() + canvas.Shapes().size());
    result.shapes.insert(result.shapes.end(), panel.shapes.begin(), panel.shapes.end());
    result.shapes.insert(result.shapes.end(), canvas.Shapes().begin(), canvas.Shapes().end());
    return result;
}

OverlayPanel ComposeOverlayFrameStats(const OverlayFrameFigures& figures, std::uint32_t targetWidth, std::uint32_t targetHeight, bool right, bool bottom, std::int32_t scaleRequest) {
    return LayoutOverlayFrameStats(figures, targetWidth, targetHeight, right, bottom, scaleRequest).Compose(figures);
}

}
