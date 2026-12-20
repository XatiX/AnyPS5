#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_READBACKAHEAD_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_READBACKAHEAD_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Unified::ReadbackAhead {

inline constexpr std::uint64_t BlockBytes = 64u * 1024u;

enum class FenceKind : std::uint8_t { None, Label, Interrupt, Flip };

struct Fence {
    FenceKind kind = FenceKind::None;
    std::uint32_t operation = 0;
    std::uint64_t address = 0;
    std::uint64_t value = 0;
};

[[nodiscard]] std::uint64_t KeyOf(const Fence& fence);
[[nodiscard]] std::string Describe(const Fence& fence);
[[nodiscard]] constexpr std::uint64_t BlockOf(std::uint64_t address) { return address & ~(BlockBytes - 1u); }

struct Settings {
    std::size_t maxFences = 1024;
    std::size_t maxBlocksPerFence = 128;
    std::size_t landBlocksPerFence = 32;
    std::uint64_t bytesPerFrame = 16u * 1024u * 1024u;
    std::uint64_t ageFrames = 8;
    std::uint64_t probeFrames = 32;
    std::uint64_t hitFrames = 2;
    std::size_t maxLandedTracked = 8192;
    std::size_t maxTallies = 4096;
};

struct LearnedBlock {
    std::uint64_t block = 0;
    std::uint16_t pageMask = 0;
};

struct LandResult {
    std::vector<std::uint64_t> blocks;
    std::uint64_t bytes = 0;
    std::uint64_t overBudget = 0;
};

using Lander = std::function<LandResult(std::span<const std::uint64_t> blocks, std::uint64_t budgetBytes)>;

struct Tally {
    std::string name;
    std::uint64_t faults = 0;
    std::uint64_t nanoseconds = 0;
};

struct Census {
    std::uint64_t frames = 0;
    std::uint64_t faults = 0;
    std::uint64_t reads = 0;
    std::uint64_t writes = 0;
    std::uint64_t parkNanoseconds = 0;
    std::uint64_t unfenced = 0;
    std::uint64_t repeated = 0;
    std::uint64_t releases = 0;
    std::uint64_t releasesHeld = 0;
    std::uint64_t landedBlocks = 0;
    std::uint64_t landedBytes = 0;
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t overBudget = 0;
    std::uint64_t probes = 0;
    std::uint64_t delayMedianNanoseconds = 0;
    std::uint64_t delayMaxNanoseconds = 0;
    std::size_t learnedFences = 0;
    std::size_t learnedBlocks = 0;
    std::vector<Tally> threads;
    std::vector<Tally> blocks;
    std::vector<Tally> fences;
};

class Learner {
public:
    explicit Learner(Settings settings = {});

    void Released(const Fence& fence);
    void NoteFault(std::uint64_t address, bool write, std::uint64_t parkNanoseconds, std::string_view thread);
    [[nodiscard]] std::vector<std::uint64_t> Plan(std::span<const Fence> fences, std::uint64_t* budgetBytes = nullptr);
    std::uint64_t LandFor(std::span<const Fence> fences, const Lander& lander);
    [[nodiscard]] Census TakeCensus();
    [[nodiscard]] std::size_t LearnedBlocks(const Fence& fence) const;
    [[nodiscard]] bool Learned(const Fence& fence, std::uint64_t address) const;
    [[nodiscard]] bool HasLearnedBlocks() const noexcept { return learnedBlockCount.load(std::memory_order_acquire) != 0u; }
    void CopyLearnedBlocks(std::vector<LearnedBlock>& out, std::size_t maxBlocks = 256u) const;
    void NoteInlineLanded(std::span<const std::uint64_t> blocks, std::uint64_t bytes = 0u);
    [[nodiscard]] std::uint64_t Frame() const;
    [[nodiscard]] std::uint64_t FrameBytes() const;
    [[nodiscard]] bool Due(std::chrono::steady_clock::time_point now);

private:
    struct BlockAge {
        std::uint64_t block = 0;
        std::uint64_t lastFault = 0;
        std::uint64_t lastLanded = 0;
        std::uint64_t parkNanoseconds = 0;
        std::uint32_t faultCount = 0;
        std::uint16_t pageMask = 0;
    };
    struct Entry {
        Fence fence;
        std::vector<BlockAge> blocks;
        std::uint64_t lastUsed = 0;
    };
    struct Window {
        Census census;
        std::vector<std::uint64_t> delays;
        std::unordered_map<std::string, Tally> threads;
        std::unordered_map<std::uint64_t, Tally> blocks;
        std::unordered_map<std::uint64_t, Tally> fences;
    };

    void advanceFrame();
    std::vector<std::uint64_t> planLocked(std::span<const Fence> fences, std::uint64_t& budgetBytes);
    void tally(std::unordered_map<std::string, Tally>& tallies, const std::string& name, std::uint64_t nanoseconds) const;
    void tally(std::unordered_map<std::uint64_t, Tally>& tallies, std::uint64_t key, const std::string& name, std::uint64_t nanoseconds) const;
    Entry& entryFor(std::uint64_t key, const Fence& fence);
    void updateLearnedBlockCount();
    [[nodiscard]] std::uint64_t lastSeen(const BlockAge& age) const;

    Settings settings;
    mutable SrwMutex mutex;
    std::unordered_map<std::uint64_t, Entry> learned;
    std::atomic<std::size_t> learnedBlockCount{0};
    std::unordered_map<std::uint64_t, std::uint64_t> landed;
    Fence last;
    std::uint64_t lastKey = 0;
    bool anyReleased = false;
    std::uint64_t frame = 0;
    std::uint64_t frameBytes = 0;
    Window window;
    std::chrono::steady_clock::time_point reported = std::chrono::steady_clock::now();
};

[[nodiscard]] std::string Line(const Census& census);

[[nodiscard]] bool Enabled();
[[nodiscard]] bool CensusOn();
void Configure(bool readbackAhead, bool census);
[[nodiscard]] Learner& Shared();

void NoteFault(std::uint64_t address, bool write, std::uint64_t parkNanoseconds);
void Released(const Fence& fence);
void BeforeRelease(std::span<const Fence> fences);
void LandBeforeRelease(std::span<const Fence> fences);
[[nodiscard]] bool HasLearnedBlocks();
void CopyLearnedBlocks(std::vector<LearnedBlock>& out, std::size_t maxBlocks = 256u);
void NoteInlineLanded(std::span<const std::uint64_t> blocks, std::uint64_t bytes = 0u);

}

#endif
