#include "prx/libSceAgcDriver/Execution/include/OverlayFrameHistory.hpp"
#include "prx/libc/include/RunReport.hpp"
#include <algorithm>
#include <cmath>
#include <numeric>

namespace AgcDriver {

void OverlayFrameHistory::Add(double milliseconds) {
    if (!std::isfinite(milliseconds) || milliseconds <= 0) return;
    if (milliseconds >= LoadMs) {
        Reset();
        return;
    }
    times[next] = milliseconds;
    next = (next + 1) % Capacity;
    size = std::min(size + 1, Capacity);
}

void OverlayFrameHistory::Reset() {
    size = 0;
    next = 0;
}

std::vector<double> OverlayFrameHistory::Recent(std::size_t count) const {
    count = std::min(count, size);
    std::vector<double> recent(count);
    for (std::size_t index = 0; index < count; ++index) recent[index] = times[(next + Capacity - count + index) % Capacity];
    return recent;
}

OverlayFrameSummary OverlayFrameHistory::Summarize() const {
    OverlayFrameSummary summary;
    summary.frames = size;
    if (size == 0) return summary;
    std::vector<double> sorted = Recent(size);
    std::sort(sorted.begin(), sorted.end());
    summary.averageMs = std::accumulate(sorted.begin(), sorted.end(), 0.0) / static_cast<double>(size);
    summary.minimumMs = sorted.front();
    summary.maximumMs = sorted.back();
    summary.percentile99Ms = RunReport::FramePercentile(sorted, 0.99);
    const auto low = [&sorted](std::size_t divisor) -> std::optional<double> {
        const std::size_t count = sorted.size() / divisor;
        if (count == 0) return std::nullopt;
        return 1000.0 * static_cast<double>(count) / std::accumulate(sorted.end() - static_cast<std::ptrdiff_t>(count), sorted.end(), 0.0);
    };
    summary.low1Fps = low(100);
    summary.low01Fps = low(1000);
    return summary;
}

}
