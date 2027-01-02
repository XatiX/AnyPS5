#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_DRAWCHAIN_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_DRAWCHAIN_HPP

#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::DrawChain {

enum class Mode : std::uint8_t { Off, On, Compare };

[[nodiscard]] Mode ModeOf(const char* value);
[[nodiscard]] Mode Chosen();
[[nodiscard]] std::uint32_t CompareEveryOf(const char* value);
[[nodiscard]] std::uint32_t CompareEvery();

inline constexpr std::size_t MaxHeld = 256;
[[nodiscard]] std::size_t HeldOf(const char* value);
[[nodiscard]] std::size_t Held();

enum class Miss : std::uint8_t {
    None,
    NotOpen,
    Broken,
    Submission,
    Stages,
    Program,
    Tables,
    Images,
    Layout,
    Pipeline,
    Targets,
    State,
    Pass,
    Surfaces,
    Depths,
    Clears,
    Residency,
    Queued,
    Work,
    Input,
    Index,
    Indirect,
    Known,
    KnownCopy,
    Written,
    Unmapped,
    SmallInput,
    LiveInput,
    Uploads,
    Stores,
    Ghosts,
    Feedback,
    Records,
    RingFull,
    ImageNotReady,
    Set,
    UnnamedReads,
    Failed,
    Count,
};

[[nodiscard]] std::string_view MissName(Miss miss);

using MissCounts = std::array<std::uint64_t, static_cast<std::size_t>(Miss::Count)>;

[[nodiscard]] std::string MissCostLine(const MissCounts& counts, const MissCounts& countsBefore, const MissCounts& costs, const MissCounts& costsBefore);

enum class Refusal : std::uint8_t {
    None,
    Pass,
    Shape,
    Incomplete,
    Bindings,
    Noted,
    Writes,
    Unattributed,
    UnnamedStores,
    GpuImages,
    Forced,
    Feedback,
    Pipeline,
    Memos,
    Diagnostics,
    Count,
};

[[nodiscard]] std::string_view RefusalName(Refusal refusal);
[[nodiscard]] bool LeavesSetups(Refusal refusal);

[[nodiscard]] Miss SameShape(const Resolve::ResolvedDraw& opener, const Resolve::ResolvedDraw& next);
[[nodiscard]] std::uint64_t ShapeOf(const Resolve::ResolvedDraw& draw);
[[nodiscard]] std::uint64_t ComputeShapeOf(const Resolve::ResolvedDraw& dispatch);
[[nodiscard]] Miss SamePass(const Graphics::State& open, const Graphics::State& next);
[[nodiscard]] std::uint64_t PassShapeOf(const Graphics::State& state);
[[nodiscard]] Mode ShortDispatches();
[[nodiscard]] std::uint32_t CompareDispatchEvery();
[[nodiscard]] bool ShortStores();
[[nodiscard]] bool ShortStarts();
[[nodiscard]] bool PlainStages(const Graphics::State& state);
[[nodiscard]] std::uint32_t MeshInputSize(const ShaderRecompiler::MeshConfiguration& mesh);
[[nodiscard]] std::uint32_t MeshInputStep(const ShaderRecompiler::MeshConfiguration& mesh);
[[nodiscard]] bool MeshRestarts(const Graphics::State& state, const Pm4::DrawParameters& parameters);
[[nodiscard]] bool MeshFits(const Graphics::State& state, const Pm4::DrawParameters& parameters);
void CollectReadPages(Resolve::ResolvedDraw& draw);
[[nodiscard]] Miss SameKeyedShape(const Resolve::ResolvedDraw& opener, const Resolve::ResolvedDraw& next);
[[nodiscard]] bool DiffersInData(const Resolve::ResolvedDraw& last, const Resolve::ResolvedDraw& next);
[[nodiscard]] bool NamesBuffers(const Resolve::ResolvedDraw& draw);

struct Served {
    std::uint64_t device = 0;
    std::uint64_t handle = 0;
    std::uint64_t offset = 0;
    bool operator==(const Served&) const = default;
};

enum class Level : std::uint8_t { Ordered, Current, Served };

class CheckedRanges {
public:
    static constexpr std::uint64_t Page = 4096;
    static constexpr std::uint64_t SmallPages = 4;
    static constexpr std::size_t Slots = 2048;
    static constexpr std::size_t LargeSpans = 32;
    static constexpr std::uint64_t SeenPages = 64;
    static constexpr std::size_t SeenBits = 32768;
    static constexpr std::size_t WideSpans = 256;
    static constexpr std::uint32_t WideShift = 21;
    static constexpr std::uint64_t WideParts = 128;
    static constexpr std::size_t WideBits = 4096;

    CheckedRanges() : pages(Slots) {}

    void Clear();
    void See(std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] bool Seen(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool Holds(std::uint64_t address, std::uint64_t bytes, Level level) const;
    [[nodiscard]] bool Find(std::uint64_t address, std::uint64_t bytes, Served& out) const;
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> Unchecked(std::uint64_t address, std::uint64_t bytes, Level level) const;
    void Add(std::uint64_t address, std::uint64_t bytes, Level level, const Served& at = {});
    bool Remove(std::uint64_t address, std::uint64_t bytes);

private:
    struct Slot {
        std::uint64_t page = 0;
        std::uint64_t stamp = 0;
        Served at;
        Level level = Level::Ordered;
    };
    struct Large {
        std::uint64_t first = 0;
        std::uint64_t last = 0;
        Served at;
        Level level = Level::Ordered;
    };

    [[nodiscard]] static std::size_t slotOf(std::uint64_t page) { return static_cast<std::size_t>((page * 0x9e3779b97f4a7c15ull) >> 53u); }
    [[nodiscard]] const Slot* slotFor(std::uint64_t page) const {
        const auto& slot = pages[slotOf(page)];
        return slot.stamp == stamp && slot.page == page ? &slot : nullptr;
    }

    [[nodiscard]] static std::size_t seenBitOf(std::uint64_t page) { return static_cast<std::size_t>((page * 0x9e3779b97f4a7c15ull) >> 49u); }
    [[nodiscard]] static std::size_t wideBitOf(std::uint64_t part) { return static_cast<std::size_t>((part * 0x9e3779b97f4a7c15ull) >> 52u); }
    [[nodiscard]] bool wideMarked(std::uint64_t first, std::uint64_t last) const;
    [[nodiscard]] bool markWide(std::uint64_t first, std::uint64_t last);

    std::vector<Slot> pages;
    std::array<std::uint64_t, SeenBits / 64u> seen{};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> wide;
    std::array<std::uint64_t, WideBits / 64u> wideMarks{};
    bool wideEverywhere = false;
    bool seenPages = false;
    bool seenAll = false;
    std::array<Large, LargeSpans> large{};
    std::size_t largeCount = 0;
    std::size_t largeNext = 0;
    std::uint64_t stamp = 1;
};

class PageIndex {
public:
    static constexpr std::uint64_t Page = 4096;
    static constexpr std::uint32_t None = 0xffffffffu;

    void Clear() { ++stamp; }
    [[nodiscard]] std::uint32_t Find(std::uint64_t page) const {
        const auto& held = slots[slotOf(page)];
        return held.stamp == stamp && held.page == page ? held.index : None;
    }
    void Add(std::uint64_t page, std::uint32_t index) { slots[slotOf(page)] = {page, stamp, index}; }

private:
    struct Slot {
        std::uint64_t page = 0;
        std::uint64_t stamp = 0;
        std::uint32_t index = 0;
    };

    [[nodiscard]] static std::size_t slotOf(std::uint64_t page) { return static_cast<std::size_t>((page * 0x9e3779b97f4a7c15ull) >> 54u); }

    std::array<Slot, 1024> slots{};
    std::uint64_t stamp = 1;
};

class CopiedRanges {
public:
    static constexpr std::uint64_t Page = 4096;
    static constexpr std::size_t Slots = 4096;

    CopiedRanges() : copies(Slots), pages(Slots) {}

    void Clear() { ++stamp; }
    [[nodiscard]] std::uint64_t Find(std::uint64_t address, std::uint64_t bytes) const {
        const auto& held = copies[slotOf(address ^ (bytes << 40u))];
        return held.stamp == stamp && held.address == address && held.bytes == bytes ? held.device : 0u;
    }
    void Add(std::uint64_t address, std::uint64_t bytes, std::uint64_t device) { copies[slotOf(address ^ (bytes << 40u))] = {address, bytes, device, stamp}; }
    [[nodiscard]] bool Plain(std::uint64_t address, std::uint64_t bytes) const;
    void AddPlain(std::uint64_t address, std::uint64_t bytes);

private:
    struct Copy {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t device = 0;
        std::uint64_t stamp = 0;
    };
    struct PlainPage {
        std::uint64_t page = 0;
        std::uint64_t stamp = 0;
    };

    [[nodiscard]] static std::size_t slotOf(std::uint64_t value) { return static_cast<std::size_t>((value * 0x9e3779b97f4a7c15ull) >> 52u); }

    std::vector<Copy> copies;
    std::vector<PlainPage> pages;
    std::uint64_t stamp = 1;
};

struct Counts {
    std::uint64_t chained = 0;
    std::uint64_t opened = 0;
    std::uint64_t direct = 0;
    std::uint64_t directTables = 0;
    std::uint64_t openedInRuns = 0;
    std::uint64_t fromPass = 0;
    std::uint64_t unnamed = 0;
    std::uint64_t switched = 0;
    std::uint64_t followed = 0;
    std::uint64_t keptOver = 0;
    std::uint64_t cleared = 0;
    std::uint64_t storesPassed = 0;
    std::uint64_t storesStopped = 0;
    std::uint64_t checkedDraws = 0;
    std::uint64_t knownAwake = 0;
    std::uint64_t lookedForSleepers = 0;
    std::uint64_t checkedRanges = 0;
    std::uint64_t readsNamed = 0;
    std::uint64_t readsAsked = 0;
    std::uint64_t consumed = 0;
    std::uint64_t knownServed = 0;
    std::uint64_t knownCopied = 0;
    std::uint64_t knownMapped = 0;
    std::uint64_t knownRepeated = 0;
    std::uint64_t knownPlain = 0;
    std::uint64_t compared = 0;
    std::uint64_t compareCopies = 0;
    std::uint64_t compareLater = 0;
    std::uint64_t compareGeneral = 0;
    std::uint64_t compareSets = 0;
    std::uint64_t differed = 0;
    std::uint64_t nanoseconds = 0;
    std::uint64_t missedNanoseconds = 0;
    std::array<std::uint64_t, static_cast<std::size_t>(Miss::Count)> misses{};
    std::array<std::uint64_t, static_cast<std::size_t>(Miss::Count)> missCosts{};
    std::array<std::uint64_t, static_cast<std::size_t>(Refusal::Count)> refusals{};
};

[[nodiscard]] std::string Line(const Counts& now, const Counts& before);

void SortReads(std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads, std::size_t sorted);

}

#endif
