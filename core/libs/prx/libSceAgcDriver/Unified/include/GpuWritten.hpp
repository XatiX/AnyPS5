#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_GPUWRITTEN_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_GPUWRITTEN_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

namespace AgcDriver::Unified {

struct WrittenRange {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::uint64_t serial = 0;

    bool operator==(const WrittenRange&) const = default;
};

struct GpuWrittenCounts {
    std::uint64_t noted = 0;
    std::uint64_t notedBytes = 0;
    std::uint64_t taken = 0;
    std::uint64_t takenBytes = 0;
    std::uint64_t discardedBytes = 0;
    std::uint64_t pieces = 0;
    std::uint64_t bytes = 0;
};

enum class WritePolicy { Normal, SettleBeforeHostWrite };

class GpuWritten {
public:
    struct Snapshot {
        std::uint64_t completed = 0;
        std::uint64_t sequence = 0;
    };
    [[nodiscard]] Snapshot Capture(std::uint64_t completed) const;
    [[nodiscard]] std::unique_lock<SrwMutex> TakeForRead(std::uint64_t address, std::uint64_t size, Snapshot snapshot);
    std::uint64_t Note(std::uint64_t address, std::uint64_t size, std::uint64_t serial, WritePolicy policy = WritePolicy::Normal, bool* hadEarlierWrite = nullptr);
    [[nodiscard]] bool MayNeedHostSettle(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool NeedsHostSettle(std::uint64_t address, std::uint64_t size) const;
    std::uint64_t TakeNoted(std::uint64_t address, std::uint64_t size, std::uint64_t sequence);
    [[nodiscard]] std::uint64_t Pending(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool Empty() const { return !hasPieces.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t Sequence() const { return nextSequence.load(std::memory_order_acquire); }
    [[nodiscard]] bool Any(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool AnyAfter(std::uint64_t address, std::uint64_t size, std::uint64_t afterSequence) const;
    [[nodiscard]] std::vector<WrittenRange> In(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::vector<WrittenRange> InAfter(std::uint64_t address, std::uint64_t size, std::uint64_t afterSequence) const;
    std::vector<WrittenRange> Take(std::uint64_t address, std::uint64_t size, std::uint64_t completed);
    [[nodiscard]] std::unique_lock<SrwMutex> TakeOpen(std::uint64_t address, std::uint64_t size, Snapshot snapshot, std::vector<WrittenRange>& taken);
    std::uint64_t Discard(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] GpuWrittenCounts Counts() const;

private:
    struct Piece {
        std::uint64_t end = 0;
        std::uint64_t serial = 0;
        std::uint64_t lastNote = 0;
        std::uint64_t sequence = 0;
        WritePolicy policy = WritePolicy::Normal;
    };
    using Pieces = std::map<std::uint64_t, Piece>;

    template <std::uint32_t Shift, std::size_t Buckets>
    class Filter {
    public:
        [[nodiscard]] static bool Fits(std::uint64_t begin, std::uint64_t end) { return ((end - 1u) >> Shift) - (begin >> Shift) < Buckets; }
        void Mark(std::uint64_t begin, std::uint64_t end, std::int32_t delta) {
            for (auto at = begin >> Shift; at <= (end - 1u) >> Shift; ++at) {
                const auto bucket = static_cast<std::size_t>(at & (Buckets - 1u));
                const auto mask = std::uint64_t{1} << (bucket & 63u);
                if (delta > 0) {
                    if (counts[bucket]++ == 0u) bits[bucket >> 6u].fetch_or(mask, std::memory_order_release);
                } else if (--counts[bucket] == 0u) {
                    bits[bucket >> 6u].fetch_and(~mask, std::memory_order_release);
                }
            }
        }
        [[nodiscard]] bool MayOverlap(std::uint64_t begin, std::uint64_t end) const {
            const auto last = (end - 1u) >> Shift;
            for (auto at = begin >> Shift; at <= last;) {
                const auto bit = at & 63u;
                const auto many = std::min<std::uint64_t>(64u - bit, last - at + 1u);
                const auto mask = (many == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << many) - 1u) << bit;
                if ((bits[static_cast<std::size_t>((at & (Buckets - 1u)) >> 6u)].load(std::memory_order_acquire) & mask) != 0u) return true;
                at += many;
            }
            return false;
        }

    private:
        std::vector<std::uint32_t> counts = std::vector<std::uint32_t>(Buckets);
        std::array<std::atomic<std::uint64_t>, Buckets / 64u> bits{};
    };

    static constexpr std::uint64_t SmallPieceBytes = std::uint64_t{1} << 18u;

    Pieces::iterator firstOverlapping(std::uint64_t begin);
    Pieces::const_iterator firstOverlapping(std::uint64_t begin) const;
    std::uint64_t carve(std::uint64_t begin, std::uint64_t end, std::uint64_t completed, std::vector<WrittenRange>* removed, std::uint64_t onlySequence = 0, std::uint64_t through = ~std::uint64_t{0});
    void markRange(std::uint64_t begin, std::uint64_t end, std::int32_t delta);
    bool mayOverlap(std::uint64_t address, std::uint64_t end) const;

    mutable SrwMutex mutex;
    Pieces pieces;
    std::atomic<bool> hasPieces{false};
    std::atomic<bool> tracksHostWrites{false};
    Filter<18u, 4096u> regions;
    Filter<14u, 65536u> blocks;
    std::atomic<std::uint32_t> widePieces{0};
    std::atomic<std::uint64_t> nextSequence{0};
    std::uint64_t heldBytes = 0;
    GpuWrittenCounts counts;
};

}

#endif
