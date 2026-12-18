#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYFRAMESTATS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYFRAMESTATS_HPP

#include "prx/libSceAgcDriver/Execution/include/OverlayCanvas.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayFrameHistory.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace AgcDriver {

// Palette indices of the frame statistics panel.
enum class OverlayShade : std::uint32_t { Panel = 0, Text, Dim, Good, Busy, Track, Fill, BlueLight, BluePale, BlueDark, Violet, Pink, PinkDeep, Teal, TealLight, TealDark, Count };

using OverlayShadeTable = std::array<std::array<float, 4>, static_cast<std::size_t>(OverlayShade::Count)>;

// The panel's colours in sRGB, indexed by OverlayShade.
OverlayShadeTable OverlayBaseShades();

// Every optional or empty field is one the host could not read: its row or section is left out.
struct OverlayLatencyStage {
    std::string name;
    double ms = 0;
};

struct OverlayLatencyFigures {
    // Absent: the sum of the stages.
    std::optional<double> totalMs;
    std::vector<OverlayLatencyStage> stages;
};

// The logical processors one kind of thread is placed on, for example {"Frame", "0, 2, 4"}.
struct OverlayCpuRole {
    std::string name;
    std::string processors;
};

struct OverlayCpuFigures {
    std::optional<double> processPercent;
    std::optional<double> systemPercent;
    // One load per logical processor.
    std::vector<double> corePercent;
    std::string model;
    std::optional<std::uint32_t> cores;
    std::optional<std::uint32_t> threads;
    // One size per L3 cache.
    std::vector<std::uint64_t> l3Bytes;
    std::optional<int> celsius;
    std::optional<bool> placement;
    std::vector<OverlayCpuRole> roles;
};

struct OverlaySize {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct OverlayGpuFigures {
    std::optional<double> loadPercent;
    std::optional<double> clockMhz;
    std::optional<double> celsius;
    std::optional<double> powerWatts;
    std::optional<double> powerLimitWatts;
    std::optional<double> fanPercent;
    std::string name;
    std::optional<std::uint64_t> vramBytes;
    std::string driver;
    // 0x0 while unknown.
    OverlaySize render;
    OverlaySize output;
    // For example "FSR Quality".
    std::string upscaler;
};

struct OverlayPool {
    std::string name;
    std::uint64_t bytes = 0;
};

struct OverlayMemoryFigures {
    std::optional<std::uint64_t> processBytes;
    std::optional<std::uint64_t> commitBytes;
    std::optional<std::uint64_t> systemUsedBytes;
    std::optional<std::uint64_t> systemTotalBytes;
    std::optional<std::uint64_t> vramUsedBytes;
    std::optional<std::uint64_t> vramBudgetBytes;
    std::optional<std::uint64_t> vramTotalBytes;
    std::vector<OverlayPool> pools;
};

struct OverlayByteUse {
    std::uint64_t used = 0;
    std::uint64_t capacity = 0;
};

// One kind of asset being loaded; with every figure absent it reads "idle".
struct OverlayLoadRate {
    std::string name;
    std::optional<double> perSecond;
    std::optional<double> megabytesPerSecond;
    std::optional<double> milliseconds;
    std::optional<std::uint64_t> maximum;
};

struct OverlayLoadFigures {
    std::optional<OverlayByteUse> streamPool;
    std::vector<OverlayLoadRate> rates;
    std::optional<double> storageMegabytesPerSecond;
    std::optional<std::uint32_t> decoding;
    std::optional<std::uint32_t> decodingSlots;
    std::optional<std::uint32_t> queued;
};

struct OverlayRuntimeFigures {
    std::optional<std::uint64_t> pipelinesMaking;
    std::optional<std::uint64_t> pipelinesMade;
    std::optional<std::uint64_t> drawsSkipped;
    std::optional<std::uint64_t> translationsPending;
    std::optional<std::uint64_t> translationMisses;
    std::optional<std::uint64_t> refusedShaders;
};

struct OverlayDetailRow {
    std::string label;
    std::string value;
};

struct OverlayDetailSection {
    std::string title;
    OverlayShade color;
    std::vector<OverlayDetailRow> rows;
};

using OverlayDetailSections = std::vector<OverlayDetailSection>;

struct OverlayFrameFigures {
    double fps = 0;
    double frameMs = 0;
    // Absent while the GPU is not being timed.
    std::optional<double> gpuMs;
    // 0 means no limit.
    double fpsLimit = 0;
    std::optional<double> refreshHz;
    OverlayFrameSummary summary;
    std::size_t historyFrames = 0;
    std::vector<double> graph;
    OverlayLatencyFigures latency;
    OverlayCpuFigures cpu;
    OverlayGpuFigures gpu;
    OverlayMemoryFigures memory;
    OverlayLoadFigures loading;
    OverlayRuntimeFigures runtime;
    std::string build;
    std::uint64_t runSeconds = 0;
    std::uint64_t frame = 0;
    // The run settings, one "NAME=value" each, drawn under the sections; absent: no block.
    std::optional<std::vector<std::string>> flags;
    std::shared_ptr<const OverlayDetailSections> sections;
    std::vector<std::string> details;
};

struct OverlayPanel {
    std::vector<OverlayShape> shapes;
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct OverlayFrameLayout {
    OverlayPanel panel;
    float scale = 0;
    float footerY = 0;
    float textWidth = 0;
    OverlayPanel Compose(const OverlayFrameFigures& figures) const;
};

OverlayFrameLayout LayoutOverlayFrameStats(const OverlayFrameFigures& figures, std::uint32_t targetWidth, std::uint32_t targetHeight, bool right, bool bottom, std::int32_t scaleRequest);

// What limits the frame rate, as far as the measured figures can tell; empty without GPU time.
std::string OverlayBound(const OverlayFrameFigures& figures);

// scaleRequest is ANYPS5_OVERLAY_SCALE (0 follows the target height; 3 is the size at 1080p). The panel is shrunk to fit the target,
// and is laid out in one column where that leaves it larger than two.
OverlayPanel ComposeOverlayFrameStats(const OverlayFrameFigures& figures, std::uint32_t targetWidth, std::uint32_t targetHeight, bool right, bool bottom, std::int32_t scaleRequest);

}

#endif
