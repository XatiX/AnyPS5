#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYFRAMEHISTORY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYFRAMEHISTORY_HPP

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

namespace AgcDriver {

struct OverlayFrameSummary {
    std::size_t frames = 0;
    double averageMs = 0;
    double minimumMs = 0;
    double maximumMs = 0;
    double percentile99Ms = 0;
    // The frame rate over the slowest 1% and 0.1% of frames; absent with too few frames to have any.
    std::optional<double> low1Fps;
    std::optional<double> low01Fps;
};

// The last minute of frame times at 60 fps.
class OverlayFrameHistory {
public:
    static constexpr std::size_t Capacity = 3600;
    // A frame this long is a load, not play: it and the frames before it are dropped.
    static constexpr double LoadMs = 2000;

    void Add(double milliseconds);
    void Reset();
    std::size_t Size() const { return size; }
    // Oldest first.
    std::vector<double> Recent(std::size_t count) const;
    // Sorts a copy of the history: call it at the refresh rate of the figures, not every frame.
    OverlayFrameSummary Summarize() const;

private:
    std::array<double, Capacity> times{};
    std::size_t size = 0;
    std::size_t next = 0;
};

}

#endif
