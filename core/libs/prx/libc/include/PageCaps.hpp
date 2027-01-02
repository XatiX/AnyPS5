#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_PAGECAPS_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_PAGECAPS_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>

namespace GuestArena {

class PageCaps {
public:
    static constexpr std::size_t PageBytes = 0x1000;

    [[nodiscard]] std::uint8_t At(std::uintptr_t address) const {
        const auto* const chunk = chunkOf(address);
        return chunk == nullptr ? std::uint8_t{0} : static_cast<std::uint8_t>((*chunk)[wordOf(address)].load(std::memory_order_acquire) >> fieldOf(address) & 3u);
    }

    [[nodiscard]] bool AnyIn(std::uintptr_t begin, std::uintptr_t end) const { return begin < end && firstUnlike(begin, end, 0u) < end; }

    [[nodiscard]] std::uintptr_t RunEnd(std::uintptr_t begin, std::uintptr_t end) const { return firstUnlike(begin, end, At(begin)); }

    [[nodiscard]] std::size_t Count(std::uintptr_t begin, std::uintptr_t end) const {
        std::size_t count = 0;
        for (auto at = begin; at < end;) {
            const auto* const chunk = chunkOf(at);
            if (chunk == nullptr) {
                at = pastEmpty(at);
                continue;
            }
            const auto stop = std::min(end, past(at, WordBytes));
            const auto held = (*chunk)[wordOf(at)].load(std::memory_order_acquire) & maskOf(at, stop);
            count += static_cast<std::size_t>(std::popcount((held | held >> 1u) & patternOf(1u)));
            at = stop;
        }
        return count;
    }

    void Set(std::uintptr_t begin, std::uintptr_t end, std::uint8_t cap) {
        for (auto at = begin; at < end;) {
            auto* const chunk = cap != 0u ? madeChunk(at) : chunkOf(at);
            if (chunk == nullptr) {
                at = pastEmpty(at);
                continue;
            }
            const auto stop = std::min(end, past(at, WordBytes));
            const auto mask = maskOf(at, stop);
            const auto wanted = patternOf(cap) & mask;
            auto& word = (*chunk)[wordOf(at)];
            auto held = word.load(std::memory_order_acquire);
            for (;;) {
                const auto next = (held & ~mask) | wanted;
                if (next == held) break;
                if (word.compare_exchange_weak(held, next, std::memory_order_acq_rel, std::memory_order_acquire)) break;
            }
            at = stop;
        }
    }

private:
    static constexpr std::size_t WordPages = 32;
    static constexpr std::size_t WordBytes = WordPages * PageBytes;
    static constexpr std::size_t ChunkBytes = 0x200000;
    static constexpr std::size_t RegionBytes = std::size_t{1} << 34u;
    static constexpr std::size_t AddressBytes = std::size_t{1} << 47u;
    using Chunk = std::array<std::atomic<std::uint64_t>, ChunkBytes / WordBytes>;
    using Region = std::array<std::atomic<Chunk*>, RegionBytes / ChunkBytes>;

    static std::uintptr_t past(std::uintptr_t address, std::size_t bytes) { return (address | (bytes - 1u)) + 1u; }
    static std::size_t wordOf(std::uintptr_t address) { return address % ChunkBytes / WordBytes; }
    static unsigned fieldOf(std::uintptr_t address) { return static_cast<unsigned>(address / PageBytes % WordPages * 2u); }
    static std::uint64_t patternOf(std::uint8_t cap) { return 0x5555555555555555ull * cap; }
    static std::uint64_t maskOf(std::uintptr_t begin, std::uintptr_t end) { return ~std::uint64_t{0} << fieldOf(begin) & ~std::uint64_t{0} >> (62u - fieldOf(end - 1u)); }

    Chunk* chunkOf(std::uintptr_t address) const {
        if (address >= AddressBytes) return nullptr;
        const auto* const region = regions[address / RegionBytes].load(std::memory_order_acquire);
        return region == nullptr ? nullptr : (*region)[address % RegionBytes / ChunkBytes].load(std::memory_order_acquire);
    }

    std::uintptr_t pastEmpty(std::uintptr_t address) const {
        if (address >= AddressBytes) return ~std::uintptr_t{0};
        return past(address, regions[address / RegionBytes].load(std::memory_order_acquire) == nullptr ? RegionBytes : ChunkBytes);
    }

    Chunk* madeChunk(std::uintptr_t address) {
        if (auto* const held = chunkOf(address); held != nullptr || address >= AddressBytes) return held;
        const std::lock_guard lock(making);
        auto& place = regions[address / RegionBytes];
        auto* region = place.load(std::memory_order_acquire);
        if (region == nullptr) {
            region = &regionStorage.emplace_back();
            place.store(region, std::memory_order_release);
        }
        auto& slot = (*region)[address % RegionBytes / ChunkBytes];
        auto* chunk = slot.load(std::memory_order_acquire);
        if (chunk == nullptr) {
            chunk = &chunkStorage.emplace_back();
            slot.store(chunk, std::memory_order_release);
        }
        return chunk;
    }

    std::uintptr_t firstUnlike(std::uintptr_t begin, std::uintptr_t end, std::uint8_t cap) const {
        for (auto at = begin; at < end;) {
            const auto* const chunk = chunkOf(at);
            if (chunk == nullptr) {
                if (cap != 0u) return at;
                at = pastEmpty(at);
                continue;
            }
            const auto stop = std::min(end, past(at, WordBytes));
            const auto unlike = ((*chunk)[wordOf(at)].load(std::memory_order_acquire) ^ patternOf(cap)) & maskOf(at, stop);
            if (unlike != 0u) return std::max(begin, (at & ~(WordBytes - 1u)) + static_cast<std::size_t>(std::countr_zero(unlike)) / 2u * PageBytes);
            at = stop;
        }
        return end;
    }

    std::array<std::atomic<Region*>, AddressBytes / RegionBytes> regions{};
    std::mutex making;
    std::deque<Region> regionStorage;
    std::deque<Chunk> chunkStorage;
};

}

#endif
