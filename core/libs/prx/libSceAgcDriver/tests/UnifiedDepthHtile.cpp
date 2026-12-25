#include "prx/libSceAgcDriver/Unified/include/DepthRecords.hpp"
#include "prx/libSceAgcDriver/Unified/include/HtileClears.hpp"
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace AgcDriver::Unified::Images;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

HtileState read(const std::vector<std::uint32_t>& words, bool depthOnly, bool stencil, float clearDepth) {
    return ReadHtile(reinterpret_cast<std::uint64_t>(words.data()), words.size() * 4u, depthOnly, stencil, clearDepth);
}

void testZeroWordsProveAClearToZero() {
    const std::vector<std::uint32_t> words(1024, 0u);
    Expect(read(words, false, true, 0.0f) == HtileState::Cleared, "zero HTILE words prove a clear to depth 0");
    Expect(read(words, false, true, 1.0f) == HtileState::Written, "zero HTILE words do not prove a clear to depth 1");
}

void testFullRangeWordsProveAClearToOne() {
    const std::vector<std::uint32_t> words(1024, 0xfffc0000u);
    Expect(read(words, false, false, 1.0f) == HtileState::Cleared, "0xfffc0000 proves a clear to depth 1");
    const std::vector<std::uint32_t> depthOnly(1024, 0xfffffff0u);
    Expect(read(depthOnly, true, false, 1.0f) == HtileState::Cleared, "a depth-only 0xfffffff0 proves a clear to depth 1");
}

void testOneExpandedTileMeansWritten() {
    std::vector<std::uint32_t> words(1024, 0u);
    words[700] = 0x0000000fu;
    Expect(read(words, false, false, 0.0f) == HtileState::Written, "one expanded tile means the plane holds drawn depth");
    words[700] = 0x00012340u;
    Expect(read(words, false, false, 0.0f) == HtileState::Written, "one compressed tile means the plane holds drawn depth");
}

void testStencilBitsCountOnlyWithStencil() {
    const std::vector<std::uint32_t> words(1024, 0x00000100u);
    Expect(read(words, false, true, 0.0f) == HtileState::Written, "stencil not cleared when the record has stencil");
    Expect(read(words, false, false, 0.0f) == HtileState::Cleared, "stencil bits ignored without stencil");
}

void testNoAddressIsUnknown() {
    Expect(ReadHtile(0u, 4096u, false, false, 0.0f) == HtileState::Unknown, "no HTILE address is unknown");
    const std::vector<std::uint32_t> words(1, 0u);
    Expect(ReadHtile(reinterpret_cast<std::uint64_t>(words.data()), 2u, false, false, 0.0f) == HtileState::Unknown, "fewer than four bytes is unknown");
}

void testMetadataSizeFollowsBlocks() {
    Expect(HtileBlockBytes(1920u, 1080u) == 0x30000u, "a 1920x1080 target has six HTILE blocks");
    Expect(HtileBlockBytes(256u, 256u) == 0x8000u, "a 256x256 target has one HTILE block");
    Expect(HtileBlockBytes(3840u, 2160u) == 0xa0000u, "a 3840x2160 target has twenty HTILE blocks");
}

void testExpandedWordsNeverProveAClear() {
    for (const bool stencilInTiles : {false, true}) {
        const std::vector<std::uint32_t> words(1024, ExpandedHtileWord(stencilInTiles));
        Expect((words[0] & 15u) == 15u, "an expanded word has every sample mask bit set");
        Expect(read(words, false, stencilInTiles, 0.0f) == HtileState::Written, "expanded words are no clear to depth 0");
        Expect(read(words, false, stencilInTiles, 1.0f) == HtileState::Written, "expanded words are no clear to depth 1");
    }
}

void testHtileFillsAreFoundByAddress() {
    DepthRecords depths;
    constexpr std::uint64_t Htile = 0x4250200000ull;
    Expect(!depths.HtileFilled(Htile, 0x10000u), "HTILE nothing has filled does not count as filled");
    static_cast<void>(depths.NoteGpuHtileWrites(Htile, 0x10000u));
    Expect(depths.HtileFilled(Htile, 0x10000u), "a GPU fill of the whole HTILE is found");
    Expect(!depths.HtileFilled(Htile, 0x20000u), "a fill smaller than the HTILE does not prove a clear");
    Expect(!depths.HtileFilled(Htile + 0x1000u, 0x1000u), "a fill counts only for HTILE that starts where it does");
    static_cast<void>(depths.NoteGpuHtileWrites(Htile, 0x800u));
    Expect(depths.HtileFilled(Htile, 0x10000u), "a small write inside filled HTILE keeps the fill");
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges{{Htile + 0x400000u, 0x8000u}};
    static_cast<void>(depths.NoteGpuHtileWritesIn(ranges));
    Expect(depths.HtileFilled(Htile + 0x400000u, 0x8000u), "fills noted in one batch are found");
}

void testOneNonZeroClearEndsReadsAsZero() {
    DepthRecords depths;
    Expect(depths.ClearsToZero(), "without any target the clear depth is taken as 0");
    depths.NoteClearDepth(0.0f);
    Expect(depths.ClearsToZero(), "a clear to 0 keeps reads as zero");
    depths.NoteClearDepth(1.0f);
    depths.NoteClearDepth(0.0f);
    Expect(!depths.ClearsToZero(), "one clear to another depth ends reads as zero for good");
}

void testEachDrawnPlaneIsSavedOnce() {
    constexpr VkImageAspectFlags depth = VK_IMAGE_ASPECT_DEPTH_BIT;
    constexpr VkImageAspectFlags stencil = VK_IMAGE_ASPECT_STENCIL_BIT;
    DrawnPlanes planes;
    Expect(planes.Take(depth | stencil) == 0u, "a record nothing drew into has no plane to save");
    planes.Mark(depth | stencil);
    Expect(planes.Take(depth) == depth, "the first writer over the depth plane saves it");
    Expect(planes.Take(depth) == 0u, "a second writer over the depth plane finds it saved");
    Expect(planes.Held(depth | stencil) == stencil, "the stencil plane is still unsaved");
    planes.Mark(depth);
    Expect(planes.Take(depth | stencil) == (depth | stencil), "drawing again makes the depth plane unsaved again");
    Expect(planes.Held(depth | stencil) == 0u, "both planes are saved");
}

}

int main() {
    testHtileFillsAreFoundByAddress();
    testOneNonZeroClearEndsReadsAsZero();
    testEachDrawnPlaneIsSavedOnce();
    testMetadataSizeFollowsBlocks();
    testExpandedWordsNeverProveAClear();
    testZeroWordsProveAClearToZero();
    testFullRangeWordsProveAClearToOne();
    testOneExpandedTileMeansWritten();
    testStencilBitsCountOnlyWithStencil();
    testNoAddressIsUnknown();
    if (failures != 0) return 1;
    std::puts("agc_unified_depth_htile_tests passed");
    return 0;
}
