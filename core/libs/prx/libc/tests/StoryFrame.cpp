#include "StoryFrame.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "failed: %s\n", what);
    ++failures;
}

}

// Run with APS5_STORY=1; with the argument "off" run without it.
int main(int argc, char** argv) {
    static StoryFrameSnapshot snapshot;
    StoryDisplayRegister_nid_no_patch(0x1000, 0x100, 4, 4, 10);
    if (argc > 1 && std::strcmp(argv[1], "off") == 0) {
        StoryPresented_nid_no_patch(0x1000, "gpu-image");
        StoryFrameTake_nid_no_patch(&snapshot);
        Check(!StoryEnabled_nid_no_patch() && snapshot.window.presents == 0 && snapshot.displayCount == 0, "off records nothing");
        return failures == 0 ? 0 : 1;
    }
    const std::uint64_t sources[] = {0x2000, 0x3000};
    StoryWrite_nid_no_patch(StoryWriter::Draw, 0x2000, 0x40, 7, nullptr, 0, true);
    StoryWrite_nid_no_patch(StoryWriter::Draw, 0x1040, 0x40, 9, sources, 2, true);
    StoryWrite_nid_no_patch(StoryWriter::Draw, 0x5000, 0x40, 9, nullptr, 0, false);
    StorySkipped_nid_no_patch("no colour effect", false);
    StorySkipped_nid_no_patch("no colour effect", false);
    StoryPresented_nid_no_patch(0x1000, "gpu-image");
    Check(StoryWantsLuma_nid_no_patch(), "first present is sampled");
    Check(!StoryWantsLuma_nid_no_patch(), "one sample per 64 presents");
    StoryLuma_nid_no_patch(0.0f, 0.0f);
    StoryPipelineCompiled_nid_no_patch(5.0);
    StoryPipelineCompiled_nid_no_patch(30.0);
    StoryQueueParked_nid_no_patch(0x20, true);
    StoryFrameTake_nid_no_patch(&snapshot);
    Check(snapshot.window.draws == 2 && snapshot.window.presents == 1, "draws and presents");
    Check(snapshot.window.black == 1 && snapshot.window.sampled == 1 && snapshot.window.firstPictureT < 0.0, "black sample");
    Check(snapshot.window.skipped == 2 && snapshot.skipCount == 1 && snapshot.skips[0].count == 2, "skip reasons");
    const auto& display = snapshot.displays[0];
    Check(display.writes == 1 && display.lastProgram == 9 && display.sources == 2, "display writer");
    Check(display.sourceWrites[0] == 1 && display.sourceWrites[1] == 0, "one hop back");
    Check(snapshot.pipelines.compiles == 2 && snapshot.pipelines.longestMs == 30.0 && snapshot.pipelines.parkedCount == 1, "pipelines");
    StoryLuma_nid_no_patch(0.5f, 1.0f);
    StoryQueueParked_nid_no_patch(0x20, false);
    StoryFrameTake_nid_no_patch(&snapshot);
    Check(snapshot.window.draws == 0 && snapshot.skipCount == 0 && snapshot.displays[0].writes == 0, "a new window starts empty");
    Check(snapshot.window.firstPictureT >= 0.0 && snapshot.pipelines.parkedCount == 0, "first picture and unpark");
    return failures == 0 ? 0 : 1;
}
