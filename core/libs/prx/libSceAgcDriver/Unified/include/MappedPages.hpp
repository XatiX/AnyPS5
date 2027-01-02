#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_MAPPEDPAGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_MAPPEDPAGES_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/Residency.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace AgcDriver::Unified {

class MappedPages {
public:
    static constexpr std::uint32_t PagesEach = static_cast<std::uint32_t>(ChunkBytes / PageBytes);

    void Open(std::uint64_t windowStart, std::uint64_t windowBytes) {
        Clear();
        if (leaves != nullptr) return;
        start = windowStart;
        leafCount = static_cast<std::size_t>((windowBytes + LeafBytes - 1u) / LeafBytes);
        leaves = std::make_unique<std::atomic<Leaf*>[]>(leafCount);
    }

    [[nodiscard]] std::uint64_t LearnedAt() const { return learnedAt.load(std::memory_order_acquire); }

    void Renew() {
        const auto epoch = Residency::UnbindEpoch();
        if ((epoch & 1u) != 0u) return;
        if (learnedAt.load(std::memory_order_acquire) == epoch) return;
        std::lock_guard lock(leafMutex);
        if (learnedAt.load(std::memory_order_relaxed) == epoch) return;
        clearLocked();
        learnedAt.store(epoch, std::memory_order_release);
    }

    [[nodiscard]] bool Holds(std::uint64_t address, std::uint64_t size) const {
        for (auto chunk = address / ChunkBytes; chunk <= (address + size - 1u) / ChunkBytes; ++chunk) {
            const auto needed = pagesOf(chunk, address, address + size);
            if ((heldOf(chunk) & needed) != needed) return holdsSpan(address, size);
        }
        return true;
    }

    [[nodiscard]] bool HoldsWhole(std::uint64_t chunkAddress) const { return heldOf(chunkAddress / ChunkBytes) == Whole; }

    template <typename THeldPrefix>
    bool Learn(std::uint64_t chunkAddress, THeldPrefix&& heldPrefix) {
        const auto begin = chunkAddress & ~(ChunkBytes - 1u);
        const auto end = begin + ChunkBytes;
        const auto leaf = static_cast<std::size_t>((begin - start) / LeafBytes);
        if (begin < start || leaf >= leafCount) return false;
        std::uint32_t held = 0;
        for (auto at = begin; at < end;) {
            const auto stop = (at + heldPrefix(at, end - at)) & ~(PageBytes - 1u);
            if (stop <= at) {
                at += PageBytes;
                continue;
            }
            held |= pagesOf(begin / ChunkBytes, at, stop);
            at = stop;
        }
        auto* place = leaves[leaf].load(std::memory_order_acquire);
        if (place == nullptr) {
            std::lock_guard lock(leafMutex);
            place = leaves[leaf].load(std::memory_order_relaxed);
            if (place == nullptr) {
                place = owned.emplace_back(std::make_unique<Leaf>()).get();
                leaves[leaf].store(place, std::memory_order_release);
            }
        }
        (*place)[(begin - start) / ChunkBytes % LeafChunks].store(static_cast<std::uint16_t>(held), std::memory_order_release);
        return held == Whole;
    }

    void LearnSpan(std::uint64_t address, std::uint64_t size) {
        if (const auto span = spanOf(address, size); span != 0u) spans[placeOf(span)].store(span, std::memory_order_release);
    }

    void Clear() {
        std::lock_guard lock(leafMutex);
        clearLocked();
    }

private:
    void clearLocked() {
        for (auto& span : spans) span.store(0u, std::memory_order_relaxed);
        for (const auto& leaf : owned) {
            for (auto& held : *leaf) held.store(0u, std::memory_order_relaxed);
        }
    }
    static constexpr std::size_t SpanPlaces = 16384;
    static constexpr std::size_t LeafChunks = 1024;
    static constexpr std::uint64_t LeafBytes = LeafChunks * ChunkBytes;
    static constexpr std::uint32_t Whole = (std::uint32_t{1} << PagesEach) - 1u;
    static_assert(PagesEach == 16u);
    using Leaf = std::array<std::atomic<std::uint16_t>, LeafChunks>;

    [[nodiscard]] static std::uint32_t pagesOf(std::uint64_t chunk, std::uint64_t begin, std::uint64_t end) {
        const auto from = chunk * ChunkBytes;
        const auto first = static_cast<std::uint32_t>((std::max(begin, from) - from) / PageBytes);
        const auto last = static_cast<std::uint32_t>((std::min(end, from + ChunkBytes) - 1u - from) / PageBytes);
        return ((std::uint32_t{2} << last) - 1u) & ~((std::uint32_t{1} << first) - 1u);
    }
    [[nodiscard]] static std::uint64_t spanOf(std::uint64_t address, std::uint64_t size) {
        if (((address | size) & 3u) != 0u || size >= (std::uint64_t{1} << 21u) || address >= (std::uint64_t{1} << 47u)) return 0u;
        return (address >> 2u) << 19u | size >> 2u;
    }
    [[nodiscard]] static std::size_t placeOf(std::uint64_t span) { return static_cast<std::size_t>((span * 0x9e3779b97f4a7c15ull) >> 50u); }
    [[nodiscard]] bool holdsSpan(std::uint64_t address, std::uint64_t size) const {
        const auto span = spanOf(address, size);
        return span != 0u && spans[placeOf(span)].load(std::memory_order_acquire) == span;
    }
    [[nodiscard]] std::uint32_t heldOf(std::uint64_t chunk) const {
        const auto at = chunk - start / ChunkBytes;
        if (at / LeafChunks >= leafCount) return 0u;
        const auto* leaf = leaves[at / LeafChunks].load(std::memory_order_acquire);
        return leaf != nullptr ? (*leaf)[at % LeafChunks].load(std::memory_order_acquire) : std::uint32_t{0};
    }

    mutable SrwMutex leafMutex;
    std::atomic<std::uint64_t> learnedAt{0};
    std::uint64_t start = 0;
    std::size_t leafCount = 0;
    std::unique_ptr<std::atomic<Leaf*>[]> leaves;
    std::vector<std::unique_ptr<Leaf>> owned;
    std::array<std::atomic<std::uint64_t>, SpanPlaces> spans{};
};

}

#endif
