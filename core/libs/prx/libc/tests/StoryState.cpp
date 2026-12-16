#include "StoryState.hpp"

#include <cstdio>
#include <cstring>
#include <memory>

namespace {

int failures = 0;

void Expect(const StoryFrameSnapshot& frame, const StoryWait* wait, const char* part) {
    char lines[4096];
    StoryStateFormat_nid_no_patch(&frame, wait, 20.0, 10.0, lines, sizeof(lines));
    if (std::strstr(lines, part) != nullptr) return;
    std::fprintf(stderr, "failed: no \"%s\" in: %s", part, lines);
    ++failures;
}

}

int main() {
    const auto frame = std::make_unique<StoryFrameSnapshot>();
    frame->window.firstPictureT = -1.0;
    Expect(*frame, nullptr, "state=NO-FRAMES");
    Expect(*frame, nullptr, "first_picture=never");
    frame->window.presents = 600;
    Expect(*frame, nullptr, "state=UNSAMPLED");
    frame->window.sampled = 4;
    frame->window.black = 4;
    Expect(*frame, nullptr, "state=BLACK");
    StoryWait wait{};
    wait.mainFunction = "sceKernelWaitEventFlag";
    wait.mainObject = "IoDone";
    wait.mainSeconds = 12.0;
    Expect(*frame, &wait, "state=WAITING");
    Expect(*frame, &wait, "wait=sceKernelWaitEventFlag:IoDone:12.0");
    wait.readBytes = 4 * 1024 * 1024;
    Expect(*frame, &wait, "state=LOADING");
    frame->window.black = 3;
    Expect(*frame, &wait, "state=PICTURE");
    frame->displayCount = 1;
    frame->displays[0].address = frame->shownAddress = 0x1000;
    frame->displays[0].lastKind = StoryWriter::Clear;
    Expect(*frame, nullptr, "shown=0x1000");
    Expect(*frame, nullptr, "last=clear");
    char small[16];
    StoryStateFormat_nid_no_patch(frame.get(), nullptr, 20.0, 10.0, small, sizeof(small));
    if (std::strlen(small) != sizeof(small) - 1) ++failures;
    return failures == 0 ? 0 : 1;
}
