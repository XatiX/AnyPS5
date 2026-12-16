#include "prx/libc/include/StoryState.hpp"
#include "prx/libc/include/StoryWait.hpp"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

constexpr std::uint64_t LoadingBytes = 1024 * 1024;

class Text {
public:
    Text(char* out, std::size_t size) : out(out), size(size) {
        if (size != 0) out[0] = '\0';
    }

    void Add(const char* format, ...) noexcept {
        if (used + 1 >= size) return;
        va_list arguments;
        va_start(arguments, format);
        const int written = std::vsnprintf(out + used, size - used, format, arguments);
        va_end(arguments);
        if (written > 0) used = std::min(size - 1, used + static_cast<std::size_t>(written));
    }

private:
    char* out;
    std::size_t size;
    std::size_t used = 0;
};

struct Latest {
    std::mutex mutex;
    std::string lines;
};

// Never destroyed: the printer thread may still be running while the process exits.
Latest& Last() {
    static auto* latest = new Latest;
    return *latest;
}

const char* Word(const StoryFrameWindow& window, const StoryWait* wait, double period) {
    if (window.presents == 0) return "NO-FRAMES";
    if (window.sampled == 0) return "UNSAMPLED";
    if (window.black < window.sampled) return "PICTURE";
    if (wait != nullptr && wait->readBytes >= LoadingBytes) return "LOADING";
    if (wait != nullptr && wait->mainFunction != nullptr && wait->mainSeconds >= period) return "WAITING";
    return "BLACK";
}

const char* KindName(StoryWriter kind) {
    switch (kind) {
    case StoryWriter::Draw: return "draw";
    case StoryWriter::Dispatch: return "dispatch";
    case StoryWriter::Clear: return "clear";
    case StoryWriter::Copy: return "copy";
    default: return "none";
    }
}

unsigned long long U(std::uint64_t value) {
    return static_cast<unsigned long long>(value);
}

}

extern "C" void StoryStateFormat_nid_no_patch(const StoryFrameSnapshot* frame, const StoryWait* wait, double time, double period, char* out, std::size_t size) noexcept {
    Text text(out, size);
    if (frame == nullptr) return;
    const auto& window = frame->window;
    text.Add("[story] state t=%.1f state=%s presents=%llu sampled=%llu black=%llu draws=%llu dispatches=%llu skipped=%llu refused=%llu", time, Word(window, wait, period), U(window.presents), U(window.sampled), U(window.black), U(window.draws), U(window.dispatches), U(window.skipped), U(window.refused));
    if (window.firstPictureT < 0.0) text.Add(" first_picture=never");
    else text.Add(" first_picture=%.1f", window.firstPictureT);
    const auto& pipelines = frame->pipelines;
    text.Add(" compiles=%u/%.0fms longest=%.0fms", pipelines.compiles, pipelines.totalMs, pipelines.longestMs);
    for (std::uint32_t index = 0; index < std::min<std::uint32_t>(pipelines.parkedCount, 3); ++index) text.Add(" parked=0x%x:%.1f", pipelines.parked[index].queue, pipelines.parked[index].seconds);
    if (wait != nullptr) {
        text.Add(" read=%llu errors=%llu", U(wait->readBytes), U(wait->errors));
        if (wait->mainFunction != nullptr) text.Add(" wait=%s:%s:%.1f", wait->mainFunction, wait->mainObject != nullptr ? wait->mainObject : "", wait->mainSeconds);
    }
    text.Add("\n");
    for (std::uint32_t index = 0; index < std::min<std::uint32_t>(frame->displayCount, 16); ++index) {
        const auto& display = frame->displays[index];
        if (display.address != frame->shownAddress) continue;
        text.Add("[story] frame t=%.1f shown=0x%llx size=%ux%u from=%s writes=%llu last=%s program=0x%llx", time, U(display.address), display.width, display.height, frame->shownSource != nullptr ? frame->shownSource : "unknown", U(display.writes), KindName(display.lastKind), U(display.lastProgram));
        for (std::uint32_t source = 0; source < std::min<std::uint32_t>(display.sources, 4); ++source) text.Add(" source=0x%llx:%llu", U(display.source[source]), U(display.sourceWrites[source]));
        text.Add("\n");
    }
    for (std::uint32_t index = 0; index < std::min<std::uint32_t>(frame->skipCount, 8); ++index) text.Add("[story] frame t=%.1f skip=\"%s\" count=%llu\n", time, frame->skips[index].reason, U(frame->skips[index].count));
}

extern "C" void StoryPrinterStart_nid_no_patch() noexcept {
    static const bool started = [] {
        const double period = StoryEvery_nid_no_patch();
        try {
            std::thread([period] {
                constexpr std::size_t WaitLines = 16384;
                const auto waits = std::make_unique<char[]>(WaitLines);
                const auto snapshot = std::make_unique<WaitStory>();
                const auto frame = std::make_unique<StoryFrameSnapshot>();
                const auto lines = std::make_unique<char[]>(8192);
                for (auto next = std::chrono::steady_clock::now();;) {
                    next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(period));
                    std::this_thread::sleep_until(next);
                    StoryFrameTake_nid_no_patch(frame.get());
                    waits[0] = '\0';
                    StoryWaitReport_nid_no_patch(waits.get(), WaitLines, snapshot.get());
                    StoryWait wait{snapshot->readBytes, snapshot->errors, nullptr, nullptr, 0.0};
                    for (std::uint32_t index = 0; index < std::min<std::uint32_t>(snapshot->threadCount, 4); ++index) {
                        const auto& thread = snapshot->threads[index];
                        if (!thread.main) continue;
                        wait.mainFunction = thread.fn;
                        wait.mainObject = thread.object;
                        wait.mainSeconds = thread.seconds;
                    }
                    StoryStateFormat_nid_no_patch(frame.get(), &wait, StorySeconds_nid_no_patch(), period, lines.get(), 8192);
                    std::fputs(lines.get(), stderr);
                    std::fputs(waits.get(), stderr);
                    std::fflush(stderr);
                    {
                        std::lock_guard lock(Last().mutex);
                        Last().lines = lines.get();
                    }
                }
            }).detach();
        } catch (...) {
            return false;
        }
        return true;
    }();
    static_cast<void>(started);
}

extern "C" void StoryStateLatest_nid_no_patch(char* out, std::size_t size) noexcept {
    if (out == nullptr || size == 0) return;
    std::lock_guard lock(Last().mutex);
    out[Last().lines.copy(out, size - 1)] = '\0';
}
