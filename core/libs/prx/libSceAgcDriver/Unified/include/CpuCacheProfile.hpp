#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CPUCACHEPROFILE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CPUCACHEPROFILE_HPP

#include "prx/libc/include/CpuTopology.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace AgcDriver::Unified::CpuCacheProfile {

enum class NtCopyIsa : std::uint8_t { Memcpy, Sse2, Avx2 };
enum class StageThread : std::uint8_t { Record = 0, Lane = 1, Encoder = 2, Count = 3 };

struct IsaFlags {
    bool sse2 = false;
    bool avx2 = false;
    bool prefetchT0 = false;
};

struct L3Domain {
    std::uint8_t id = 0;
    std::uint64_t bytes = 0;
    std::uint32_t physicalCores = 0;
};

struct ProbeInput {
    std::uint64_t l1dBytes = 32768;
    std::uint64_t l2Bytes = 262144;
    std::uint64_t l3Bytes = 8388608;
    std::uint32_t cacheLineBytes = 64;
    std::uint32_t physicalCores = 0;
    std::uint32_t logicalCores = 0;
    bool smt = false;
    std::uint32_t l3Domains = 1;
    bool hybrid = false;
    IsaFlags isa{};
    std::vector<CpuTopology::CpuSet> cpuSets;
    std::vector<L3Domain> domains;
};

struct Profile {
    ProbeInput hardware;
    bool enabled = true;
    bool canPinStages = false;
    std::array<std::uint64_t, 3> stageMasks{};
    std::size_t ntCopyThresholdBytes = std::size_t{256} << 10u;
    NtCopyIsa ntCopyIsa = NtCopyIsa::Memcpy;
    std::uint32_t prefetchDistance = 0;
    std::size_t planCacheBudgetBytes = std::size_t{8} << 20u;
};

[[nodiscard]] Profile Derive(const ProbeInput& input, bool enabled = true);
[[nodiscard]] const Profile& Current();
[[nodiscard]] bool OptEnabled();
[[nodiscard]] bool CacheLocalityEnabled();
[[nodiscard]] bool StagePinEnabled();
[[nodiscard]] bool NtUploadEnabled();
[[nodiscard]] bool SimdEnabled();
std::uint64_t PinStageThread(StageThread role, const char* name);
void PinPipelineBuilder(const char* name);
void CopyNonTemporal(void* dst, const void* src, std::size_t bytes);
void CopyNonTemporalWith(void* dst, const void* src, std::size_t bytes, NtCopyIsa isa, std::size_t thresholdBytes);
[[nodiscard]] bool AllBytesEqual(const void* data, std::size_t bytes, std::uint8_t value) noexcept;
[[nodiscard]] bool AnyBitSet64(const std::uint64_t* words, std::size_t count) noexcept;
[[nodiscard]] bool AnyBitSetAndNot64(const std::uint64_t* bits, const std::uint64_t* maskOut, std::size_t count) noexcept;
[[nodiscard]] bool AllBytesEqualWith(const void* data, std::size_t bytes, std::uint8_t value, bool avx2) noexcept;
[[nodiscard]] bool AnyBitSet64With(const std::uint64_t* words, std::size_t count, bool avx2) noexcept;
[[nodiscard]] bool AnyBitSetAndNot64With(const std::uint64_t* bits, const std::uint64_t* maskOut, std::size_t count, bool avx2) noexcept;

inline void PrefetchRead(const void* ptr) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(ptr, 0, 3);
#else
    static_cast<void>(ptr);
#endif
}

}

#endif
