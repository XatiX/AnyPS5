#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PENDINGRANGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PENDINGRANGES_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Labels {

class PendingRanges {
public:
    static constexpr std::uint64_t UnitBytes = 64;
    static constexpr std::uint64_t NarrowUnits = 64;
    static constexpr std::uint32_t BucketBits = 12;
    static constexpr std::size_t BucketCount = std::size_t{1} << BucketBits;

    PendingRanges() : heads(BucketCount, None) {}
    PendingRanges(const PendingRanges&) = delete;
    PendingRanges& operator=(const PendingRanges&) = delete;

    void Note(std::uint64_t address, std::uint64_t bytes);
    void NoteBatch(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    bool Drop(std::uint64_t address, std::uint64_t bytes);
    void Drop(std::span<const std::pair<std::uint64_t, std::uint64_t>> dropped);
    [[nodiscard]] bool Overlaps(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] std::size_t Size() const noexcept { return count.load(std::memory_order_acquire); }

private:
    static constexpr std::uint32_t None = ~std::uint32_t{0};

    struct Range {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;

        bool operator==(const Range&) const = default;
        [[nodiscard]] bool Meets(const Range& other) const noexcept { return begin < other.end && end > other.begin; }
    };
    struct Node {
        Range range;
        std::uint32_t next = None;
        std::uint32_t refs = 0;
    };

    static std::uint32_t bucketOf(std::uint64_t unit) noexcept { return static_cast<std::uint32_t>((unit * 0x9e3779b97f4a7c15ull) >> (64u - BucketBits)); }
    static bool isWide(const Range& range) noexcept { return (range.end - 1u) / UnitBytes - range.begin / UnitBytes >= NarrowUnits; }
    [[nodiscard]] bool marked(std::uint32_t bucket) const noexcept { return (filter[bucket >> 6u].load(std::memory_order_acquire) >> (bucket & 63u) & 1u) != 0u; }
    void hold(std::uint32_t bucket, const Range& range);
    bool release(std::uint32_t bucket, const Range& range);
    bool drop(const Range& range);

    mutable SrwMutex mutex;
    std::vector<Node> nodes;
    std::vector<std::uint32_t> heads;
    std::vector<Range> wide;
    std::uint32_t spare = None;
    alignas(64) std::atomic<std::size_t> count{0};
    std::atomic<std::size_t> wideCount{0};
    alignas(64) std::array<std::atomic<std::uint64_t>, BucketCount / 64u> filter{};
};

}

#endif
