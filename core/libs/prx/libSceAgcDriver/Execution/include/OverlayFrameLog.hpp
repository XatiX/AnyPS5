#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYFRAMELOG_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYFRAMELOG_HPP

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace AgcDriver {

// One CSV row per presented frame, in MangoHud's column names so its scorers read it: two lines of free text, the header, then rows.
// Rows are flushed once a second, so a killed run keeps them. It records whether or not the overlay is drawn.
class OverlayFrameLog {
public:
    using Clock = std::chrono::steady_clock;

    OverlayFrameLog(const std::string& path, const std::string& firstLine, const std::string& secondLine);
    ~OverlayFrameLog();
    OverlayFrameLog(const OverlayFrameLog&) = delete;
    OverlayFrameLog& operator=(const OverlayFrameLog&) = delete;

    // gpuNanoseconds is the running total of GPU time, absent while the GPU is not timed. vramBytes is asked once a second.
    void AddPresent(Clock::time_point at, std::optional<std::uint64_t> gpuNanoseconds, const std::function<std::optional<std::uint64_t>()>& vramBytes);

    // The log named by ANYPS5_OVERLAY_LOG, or null when it is unset.
    static OverlayFrameLog* Configured();

private:
    struct Row {
        double frameMs;
        std::int64_t elapsed;
        std::uint64_t vram;
        std::uint64_t frame;
        std::optional<std::uint64_t> gpuNs;
        bool flush;
    };

    void writeRows(std::stop_token stop);

    std::mutex mutex;
    std::condition_variable_any ready;
    std::vector<Row> rows;
    bool pending = false;
    std::FILE* file = nullptr;
    std::optional<Clock::time_point> previous;
    std::optional<Clock::time_point> firstRow;
    std::optional<Clock::time_point> flushed;
    std::optional<std::uint64_t> previousGpu;
    std::uint64_t vram = 0;
    std::uint64_t frame = 0;
    std::jthread writer;
};

}

#endif
