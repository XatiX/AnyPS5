#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

using namespace AgcDriver::Unified::CpuCacheProfile;

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        return false;
    }
    return true;
}

std::vector<CpuTopology::CpuSet> makeTopology(std::uint32_t cores, std::uint32_t threadsPerCore, std::uint8_t domainId = 0, std::uint8_t eff = 0, std::uint8_t startCore = 0, std::uint8_t startLogical = 0) {
    std::vector<CpuTopology::CpuSet> sets;
    for (std::uint32_t c = 0; c < cores; ++c) {
        for (std::uint32_t t = 0; t < threadsPerCore; ++t) {
            const auto log = static_cast<std::uint8_t>(startLogical + c * threadsPerCore + t);
            sets.push_back({log, 0, log, static_cast<std::uint8_t>(startCore + c), eff, domainId, false});
        }
    }
    return sets;
}

bool testSmallQuadCoreNoAvx2() {
    ProbeInput input{};
    input.l1dBytes = 32768;
    input.l2Bytes = 262144;
    input.l3Bytes = std::uint64_t{6} << 20u;
    input.physicalCores = 4;
    input.logicalCores = 4;
    input.isa = {true, false, true};
    input.cpuSets = makeTopology(4, 1);
    input.domains = {{0, input.l3Bytes, 4}};

    const auto profile = Derive(input, true);
    return expect(!profile.canPinStages, "4-core CPU should not pin stages") &&
           expect(profile.ntCopyIsa == NtCopyIsa::Sse2, "4-core SSE2-only should pick SSE2") &&
           expect(profile.ntCopyThresholdBytes == (std::size_t{256} << 10u), "4-core NT threshold 256 KiB") &&
           expect(profile.planCacheBudgetBytes == (std::size_t{4} << 20u), "4-core plan budget clamped to 4 MiB") &&
           expect(profile.prefetchDistance == 2u, "4-core prefetch enabled");
}

bool testSingleCcdX3d() {
    ProbeInput input{};
    input.l1dBytes = 32768;
    input.l2Bytes = std::uint64_t{1} << 20u;
    input.l3Bytes = std::uint64_t{96} << 20u;
    input.physicalCores = 8;
    input.logicalCores = 16;
    input.smt = true;
    input.isa = {true, true, true};
    input.cpuSets = makeTopology(8, 2);
    input.domains = {{0, input.l3Bytes, 8}};

    const auto profile = Derive(input, true);
    return expect(profile.canPinStages, "8-core X3D should pin stages") &&
           expect(profile.stageMasks[0] != 0 && profile.stageMasks[1] != 0 && profile.stageMasks[2] != 0, "X3D masks non-zero") &&
           expect((profile.stageMasks[0] & profile.stageMasks[1]) == 0 && (profile.stageMasks[1] & profile.stageMasks[2]) == 0 && (profile.stageMasks[0] & profile.stageMasks[2]) == 0, "X3D masks on distinct cores") &&
           expect((profile.stageMasks[0] & 0x3ull) == 0, "X3D avoids core 0") &&
           expect(profile.ntCopyIsa == NtCopyIsa::Avx2, "X3D picks AVX2") &&
           expect(profile.ntCopyThresholdBytes == (std::size_t{1} << 20u), "X3D NT threshold scales with L2 (1 MiB)") &&
           expect(profile.planCacheBudgetBytes == (std::size_t{24} << 20u), "X3D plan budget capped at 24 MiB");
}

bool testDualCcdAsymmetric() {
    ProbeInput input{};
    input.l1dBytes = 32768;
    input.l2Bytes = std::uint64_t{1} << 20u;
    input.l3Bytes = std::uint64_t{96} << 20u;
    input.physicalCores = 16;
    input.logicalCores = 32;
    input.smt = true;
    input.l3Domains = 2;
    input.isa = {true, true, true};
    auto ccd0 = makeTopology(8, 2, 0, 0, 0, 0);
    auto ccd1 = makeTopology(8, 2, 1, 0, 8, 16);
    input.cpuSets = std::move(ccd0);
    input.cpuSets.insert(input.cpuSets.end(), ccd1.begin(), ccd1.end());
    input.domains = {{0, std::uint64_t{32} << 20u, 8}, {1, std::uint64_t{96} << 20u, 8}};

    const auto profile = Derive(input, true);
    const std::uint64_t ccd1Mask = std::uint64_t{0xffff} << 16u;
    return expect(profile.canPinStages, "16-core dual-CCD should pin") &&
           expect((profile.stageMasks[0] & ccd1Mask) != 0 && (profile.stageMasks[1] & ccd1Mask) != 0 && (profile.stageMasks[2] & ccd1Mask) != 0, "dual-CCD pins inside larger 96 MiB L3 CCD");
}

bool testIntelHybrid() {
    ProbeInput input{};
    input.l1dBytes = 49152;
    input.l2Bytes = std::uint64_t{2} << 20u;
    input.l3Bytes = std::uint64_t{30} << 20u;
    input.physicalCores = 14;
    input.logicalCores = 20;
    input.smt = true;
    input.hybrid = true;
    input.isa = {true, true, true};
    auto pCores = makeTopology(6, 2, 0, 1, 0, 0);
    auto eCores = makeTopology(8, 1, 0, 0, 6, 12);
    input.cpuSets = std::move(pCores);
    input.cpuSets.insert(input.cpuSets.end(), eCores.begin(), eCores.end());
    input.domains = {{0, input.l3Bytes, 14}};

    const auto profile = Derive(input, true);
    const std::uint64_t pCoreMask = 0xfffull;
    return expect(profile.canPinStages, "Intel hybrid 6P+8E should pin") &&
           expect((profile.stageMasks[0] & pCoreMask) != 0 && (profile.stageMasks[1] & pCoreMask) != 0 && (profile.stageMasks[2] & pCoreMask) != 0, "Intel hybrid pins only onto P-cores");
}

bool testDisabledFlag() {
    ProbeInput input{};
    input.physicalCores = 8;
    input.logicalCores = 16;
    input.l3Bytes = std::uint64_t{96} << 20u;
    input.isa = {true, true, true};
    input.cpuSets = makeTopology(8, 2);
    input.domains = {{0, input.l3Bytes, 8}};

    const auto profile = Derive(input, false);
    return expect(!profile.canPinStages, "disabled disables pinning") &&
           expect(profile.ntCopyIsa == NtCopyIsa::Memcpy, "disabled forces memcpy") &&
           expect(profile.prefetchDistance == 0u, "disabled disables prefetch");
}

bool testNonTemporalCopy() {
    constexpr std::size_t bytes = (std::size_t{256} << 10u) + 77u;
    std::vector<std::uint8_t> src(bytes + 64u);
    std::vector<std::uint8_t> dst(bytes + 64u, 0u);
    for (std::size_t i = 0; i < src.size(); ++i) src[i] = static_cast<std::uint8_t>((i * 131u + 7u) & 0xffu);

    CopyNonTemporalWith(dst.data() + 5, src.data() + 3, bytes, NtCopyIsa::Sse2, 1024u);
    for (std::size_t i = 0; i < bytes; ++i) {
        if (dst[5 + i] != src[3 + i]) return expect(false, "SSE2 non-temporal copy mismatch");
    }

    if (Current().hardware.isa.avx2) {
        std::fill(dst.begin(), dst.end(), 0u);
        CopyNonTemporalWith(dst.data() + 13, src.data() + 9, bytes, NtCopyIsa::Avx2, 1024u);
        for (std::size_t i = 0; i < bytes; ++i) {
            if (dst[13 + i] != src[9 + i]) return expect(false, "AVX2 non-temporal copy mismatch");
        }
    }
    return true;
}

bool testSimdScans() {
    constexpr std::size_t size = 259;
    std::vector<std::uint8_t> bytes(size + 32u, 0x3cu);
    for (const bool avx2 : {false, true}) {
        if (avx2 && !Current().hardware.isa.avx2) continue;
        if (!expect(AllBytesEqualWith(bytes.data(), size, 0x3cu, avx2), "AllBytesEqual match")) return false;
        if (!expect(AllBytesEqualWith(bytes.data() + 7, size - 7u, 0x3cu, avx2), "AllBytesEqual unaligned match")) return false;
        bytes[0] = 0x11u;
        if (!expect(!AllBytesEqualWith(bytes.data(), size, 0x3cu, avx2), "AllBytesEqual first byte mismatch")) return false;
        bytes[0] = 0x3cu;
        bytes[130] = 0x22u;
        if (!expect(!AllBytesEqualWith(bytes.data(), size, 0x3cu, avx2), "AllBytesEqual middle mismatch")) return false;
        bytes[130] = 0x3cu;
        bytes[size - 1u] = 0x44u;
        if (!expect(!AllBytesEqualWith(bytes.data(), size, 0x3cu, avx2), "AllBytesEqual last byte mismatch")) return false;
        bytes[size - 1u] = 0x3cu;
    }

    std::vector<std::uint64_t> words(19, 0ull);
    for (const bool avx2 : {false, true}) {
        if (avx2 && !Current().hardware.isa.avx2) continue;
        if (!expect(!AnyBitSet64With(words.data(), words.size(), avx2), "AnyBitSet64 all zero")) return false;
        words[11] = 1ull << 42u;
        if (!expect(AnyBitSet64With(words.data(), words.size(), avx2), "AnyBitSet64 middle bit")) return false;
        words[11] = 0ull;
        words[18] = 1ull;
        if (!expect(AnyBitSet64With(words.data(), words.size(), avx2), "AnyBitSet64 tail bit")) return false;
        words[18] = 0ull;
    }
    return true;
}

}

int main() {
    if (!testSmallQuadCoreNoAvx2()) return 1;
    if (!testSingleCcdX3d()) return 1;
    if (!testDualCcdAsymmetric()) return 1;
    if (!testIntelHybrid()) return 1;
    if (!testDisabledFlag()) return 1;
    if (!testNonTemporalCopy()) return 1;
    if (!testSimdScans()) return 1;
    return 0;
}
