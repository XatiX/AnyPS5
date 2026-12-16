#include "StoryWait.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace {

void require(bool condition, const char* what, const std::string& report) {
    if (condition) return;
    std::fprintf(stderr, "story wait: %s\n%s", what, report.c_str());
    std::exit(1);
}

std::string report(WaitStory& snapshot) {
    static char text[16384];
    const auto length = StoryWaitReport_nid_no_patch(text, sizeof(text), &snapshot);
    return {text, length};
}

bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

}  // namespace

int main(int argc, char** argv) {
    const bool off = argc > 1 && std::strcmp(argv[1], "off") == 0;
    WaitStory snapshot{};
    StoryThread_nid_no_patch("main", true);
    if (off) {
        { StoryWaitScope wait("sceKernelWaitSema"); }
        StoryError_nid_no_patch("sceKernelOpen", static_cast<std::int32_t>(0x80020002u));
        const auto text = report(snapshot);
        require(text.empty() && snapshot.threadCount == 0 && snapshot.errors == 0, "off still records", text);
        std::puts("story wait: off passed");
        return 0;
    }

    std::atomic<bool> waiting{false}, release{false};
    std::thread worker([&] {
        StoryThread_nid_no_patch("Render\"Thread\n", false);
        for (int index = 0; index < 3; ++index) StoryWaitScope sleep("sceKernelUsleep");
        {
            StoryWaitScope wait("sceKernelWaitSema", reinterpret_cast<const void*>(0x1230), "IoDone");
            waiting.store(true);
            while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        StoryThreadExit_nid_no_patch();
    });
    while (!waiting.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    std::atomic<int> pooled{0};
    std::thread pool[3];
    for (int index = 0; index < 3; ++index) {
        pool[index] = std::thread([&, index] {
            StoryThread_nid_no_patch(("PoolThread " + std::to_string(index + 9)).c_str(), false);
            {
                StoryWaitScope wait("scePthreadCondWait");
                pooled.fetch_add(1);
                while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            StoryThreadExit_nid_no_patch();
        });
    }
    while (pooled.load() != 3) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    StoryFileOpen_nid_no_patch("sceKernelOpen", "/app0/data.pak", false);
    StoryFileOpen_nid_no_patch("sceKernelOpen", "/app0/missing", true);
    StoryFileRead_nid_no_patch("sceKernelPread", 4096);
    for (int index = 0; index < 2; ++index) StoryError_nid_no_patch("sceKernelOpen", static_cast<std::int32_t>(0x80020002u));
    for (int index = 0; index < 5; ++index) StoryError_nid_no_patch("sceKernelWaitSema", static_cast<std::int32_t>(0x8002003cu));

    auto text = report(snapshot);
    require(has(text, "thread=\"main\" now=running"), "main thread line missing", text);
    require(has(text, "thread=\"Render?Thread?\" now=sceKernelWaitSema obj=0x1230 name=\"IoDone\""), "wait line wrong", text);
    require(has(text, "last=sceKernelUsleep,sceKernelWaitSema\n"), "call ring wrong", text);
    require(has(text, "opens=1 failed=1 reads=1 bytes=4096 last=\"/app0/data.pak\""), "file line wrong", text);
    require(has(text, "fn=sceKernelOpen code=0x80020002 count=2"), "error line wrong", text);
    require(has(text, "now=scePthreadCondWait") && has(text, " n=3\n"), "a pool is not folded into one line", text);
    require(snapshot.threadCount == 3 && snapshot.threads[0].main && !snapshot.threads[1].main, "snapshot threads wrong", text);
    require(std::strcmp(snapshot.threads[1].fn, "sceKernelWaitSema") == 0 && std::strcmp(snapshot.threads[1].object, "IoDone") == 0, "snapshot wait wrong", text);
    require(snapshot.errors == 2 && snapshot.topErrorCode == static_cast<std::int32_t>(0x80020002u), "a timeout counts as an error", text);
    require(snapshot.opens == 1 && snapshot.readBytes == 4096, "snapshot files wrong", text);

    release.store(true);
    worker.join();
    for (auto& thread : pool) thread.join();
    text = report(snapshot);
    require(snapshot.threadCount == 1, "an exited thread stays listed", text);
    require(has(text, "opens=0 failed=0 reads=0 bytes=0"), "the window did not restart", text);
    std::puts("story wait: all cases passed");
    return 0;
}
