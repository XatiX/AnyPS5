#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Unified/include/MetadataClears.hpp"
#include <array>
#include <cstdint>
#include <cstdio>

using namespace AgcDriver;

namespace {

constexpr std::uint64_t TargetBytes = 0x3c0000u;
constexpr std::uint64_t CmaskBytes = 0x4000u;

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

VkResult VKAPI_CALL acceptCall() {
    return VK_SUCCESS;
}

PFN_vkVoidFunction VKAPI_CALL resolveCall(VkDevice, const char*) {
    return reinterpret_cast<PFN_vkVoidFunction>(&acceptCall);
}

Graphics::Context fakeContext() {
    Graphics::Context context{};
    context.deviceProc = &resolveCall;
    return context;
}

Graphics::ColorTarget cmaskTarget(std::uint64_t address, std::uint64_t cmask) {
    Graphics::ColorTarget color{};
    color.address = address;
    color.bytes = TargetBytes;
    color.cmaskAddress = cmask;
    color.cmaskBytes = CmaskBytes;
    color.cmaskFastClear = true;
    return color;
}

Graphics::ColorTarget dccTarget(std::uint64_t address, std::uint64_t dcc) {
    Graphics::ColorTarget color{};
    color.address = address;
    color.bytes = TargetBytes;
    color.dccAddress = dcc;
    return color;
}

void testClearBeforeTheTargetIsKnown() {
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    Expect(clears.Pending(0x4270580000u, TargetBytes), "a clear written before its target is known is pending on it");
}

void testClearOverAnAbandonedTarget() {
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteTarget(cmaskTarget(0x4270520000u, 0x4270940000u));
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    Expect(clears.Pending(0x4270580000u, TargetBytes), "a clear first matched to an abandoned target moves to the target that takes its CMASK");
    Expect(!clears.Pending(0x4270520000u, TargetBytes), "the abandoned target keeps no pending clear");
}

void testClearsUnderOneAbandonedDccSpan() {
    Unified::Images::MetadataClears clears(fakeContext());
    auto abandoned = dccTarget(0x4260000000u, 0x4270940000u);
    abandoned.bytes = TargetBytes * 8u;
    clears.NoteTarget(abandoned);
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    clears.NoteWrite(0x4270950000u, CmaskBytes);
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    clears.NoteTarget(cmaskTarget(0x4271000000u, 0x4270950000u));
    Expect(clears.Pending(0x4270580000u, TargetBytes), "the first clear under an abandoned DCC span reaches its target");
    Expect(clears.Pending(0x4271000000u, TargetBytes), "the second clear under an abandoned DCC span reaches its target");
}

void testClearSurvivesANewLayoutOfTheSameTarget() {
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    auto larger = cmaskTarget(0x4270580000u, 0x4270940000u);
    larger.bytes = TargetBytes * 2u;
    clears.NoteTarget(larger);
    Expect(clears.Pending(0x4270580000u, TargetBytes * 2u), "a pending clear survives a new size of its target");
}

void testUnclearedMemoryIsNotPending() {
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteTarget(cmaskTarget(0x4270520000u, 0x4270940000u));
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    clears.NoteTarget(cmaskTarget(0x4271000000u, 0x4270a40000u));
    Expect(!clears.Pending(0x4271000000u, TargetBytes), "a target whose CMASK nobody wrote has no pending clear");
    Expect(clears.Pending(0x4270520000u, TargetBytes), "a clear stays with its own target while that target holds the memory");
}

void testAClearSkipsRawComputeResults() {
    using Unified::Images::ClearIsStale;
    using Unified::Images::MetadataAccess;
    using Unified::Images::MetadataAccessOf;
    std::array<std::uint32_t, 8> descriptor{};
    Expect(MetadataAccessOf(descriptor) == MetadataAccess::Raw, "a descriptor without compression ignores the metadata");
    descriptor[6] = 1u << 21u;
    Expect(MetadataAccessOf(descriptor) == MetadataAccess::Compressed, "a descriptor with compression reads the metadata");
    Expect(ClearIsStale(true, MetadataAccess::Raw), "a clear does not cover results written without compression");
    Expect(!ClearIsStale(false, MetadataAccess::Raw), "a clear covers a surface last drawn as a target");
    Expect(!ClearIsStale(true, MetadataAccess::Target), "a clear applies when the surface is a target again");
    Expect(!ClearIsStale(true, MetadataAccess::Compressed), "a clear applies to a read through the metadata");
}

void testASkippedClearReachesTheNextTarget() {
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    clears.Forget(0x4270580000u);
    Expect(!clears.Pending(0x4270580000u, TargetBytes), "a skipped clear is not pending on the rewritten surface");
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    Expect(clears.Pending(0x4270580000u, TargetBytes), "a skipped clear is pending again when the surface becomes a target");
}

}

int main() {
    testAClearSkipsRawComputeResults();
    testASkippedClearReachesTheNextTarget();
    testClearBeforeTheTargetIsKnown();
    testClearOverAnAbandonedTarget();
    testClearsUnderOneAbandonedDccSpan();
    testClearSurvivesANewLayoutOfTheSameTarget();
    testUnclearedMemoryIsNotPending();
    if (failures != 0) return 1;
    std::puts("agc_unified_metadata_clears_tests passed");
    return 0;
}
