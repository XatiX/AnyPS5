#include "prx/libSceAgcDriver/Execution/include/OverlayFrameLog.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayRunInfo.hpp"
#include "prx/libc/include/HostThread.hpp"
#include <cinttypes>
#include <cstdlib>
#include <memory>
#include <stdexcept>

namespace AgcDriver {

OverlayFrameLog::OverlayFrameLog(const std::string& path, const std::string& firstLine, const std::string& secondLine) : file(std::fopen(path.c_str(), "w")) {
    if (file == nullptr) throw std::runtime_error("ANYPS5_OVERLAY_LOG cannot be opened for writing");
    try {
        writer = Libc::StartHostJThread([this, firstLine, secondLine](std::stop_token stop) {
            std::fprintf(file, "%s\n%s\nfps,frametime,elapsed,gpu_vram_used,frame,gputime\n", firstLine.c_str(), secondLine.c_str());
            std::fflush(file);
            writeRows(stop);
        });
    } catch (...) {
        std::fclose(file);
        throw;
    }
}

OverlayFrameLog::~OverlayFrameLog() {
    writer.request_stop();
    writer.join();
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
    std::optional<std::uint64_t> gpuNs;
    if (gpuNanoseconds && gpuBefore && *gpuNanoseconds >= *gpuBefore) gpuNs = *gpuNanoseconds - *gpuBefore;
    rows.push_back({frameMs, elapsed, vram, frame - 1, gpuNs, due});
    if (due) flushed = at;
    if (!pending && (due || rows.size() >= 64)) {
        pending = true;
        ready.notify_one();
    }
}

void OverlayFrameLog::writeRows(std::stop_token stop) {
    std::vector<Row> batch;
    std::unique_lock lock(mutex);
    for (;;) {
        ready.wait(lock, stop, [this] { return pending; });
        if (rows.empty() && stop.stop_requested()) return;
        rows.swap(batch);
        pending = false;
        lock.unlock();
        for (const auto& row : batch) {
            std::fprintf(file, "%.3f,%.4f,%" PRId64 ",%.4f,%" PRIu64 ",", 1000.0 / row.frameMs, row.frameMs, row.elapsed, static_cast<double>(row.vram) / (1024.0 * 1024.0 * 1024.0), row.frame);
            if (row.gpuNs) std::fprintf(file, "%.4f", static_cast<double>(*row.gpuNs) / 1e6);
            std::fputc('\n', file);
            if (row.flush) std::fflush(file);
        }
        batch.clear();
        lock.lock();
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
