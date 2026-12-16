#include "prx/libSceAgcDriver/Execution/include/OverlayFrameLog.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayRunInfo.hpp"
#include <cinttypes>
#include <cstdlib>
#include <memory>
#include <stdexcept>

namespace AgcDriver {

OverlayFrameLog::OverlayFrameLog(const std::string& path, const std::string& firstLine, const std::string& secondLine) : file(std::fopen(path.c_str(), "w")) {
    if (file == nullptr) throw std::runtime_error("ANYPS5_OVERLAY_LOG cannot be opened for writing");
    std::fprintf(file, "%s\n%s\nfps,frametime,elapsed,gpu_vram_used,frame,gputime\n", firstLine.c_str(), secondLine.c_str());
    std::fflush(file);
}

OverlayFrameLog::~OverlayFrameLog() {
    std::fclose(file);
}

void OverlayFrameLog::AddPresent(Clock::time_point at, std::optional<std::uint64_t> gpuNanoseconds, const std::function<std::optional<std::uint64_t>()>& vramBytes) {
    std::lock_guard lock(mutex);
    const auto before = previous;
    const auto gpuBefore = previousGpu;
    previous = at;
    previousGpu = gpuNanoseconds;
    ++frame;
    if (!before || at <= *before) return;
    if (!firstRow) firstRow = at;
    const bool due = !flushed || at - *flushed >= std::chrono::seconds(1);
    if (due) vram = vramBytes().value_or(0);
    const double frameMs = std::chrono::duration<double, std::milli>(at - *before).count();
    const auto elapsed = static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(at - *firstRow).count());
    std::fprintf(file, "%.3f,%.4f,%" PRId64 ",%.4f,%" PRIu64 ",", 1000.0 / frameMs, frameMs, elapsed, static_cast<double>(vram) / (1024.0 * 1024.0 * 1024.0), frame - 1);
    if (gpuNanoseconds && gpuBefore && *gpuNanoseconds >= *gpuBefore) std::fprintf(file, "%.4f", static_cast<double>(*gpuNanoseconds - *gpuBefore) / 1e6);
    std::fputc('\n', file);
    if (due) {
        std::fflush(file);
        flushed = at;
    }
}

OverlayFrameLog* OverlayFrameLog::Configured() {
    static const std::unique_ptr<OverlayFrameLog> log = []() -> std::unique_ptr<OverlayFrameLog> {
        const char* path = std::getenv("ANYPS5_OVERLAY_LOG");
        if (path == nullptr || path[0] == '\0') return nullptr;
        std::string flags = "flags";
        for (const std::string& flag : CurrentOverlayRunFlags()) flags += " " + flag;
        return std::make_unique<OverlayFrameLog>(path, "build " + OverlayBuildText(), flags);
    }();
    return log.get();
}

}
