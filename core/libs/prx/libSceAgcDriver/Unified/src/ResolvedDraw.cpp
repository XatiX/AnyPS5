#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <mutex>

namespace AgcDriver::Unified::Resolve {

namespace {

struct Slot {
    ResolvedDraw record;
    alignas(std::max_align_t) std::array<std::byte, 96> owners;
};

using Slots = std::vector<std::unique_ptr<Slot>>;

class SlotPool {
public:
    [[nodiscard]] Slot* Take() {
        auto& mine = own.Get();
        if (mine.empty()) {
            std::lock_guard lock(mutex);
            move(spare, mine);
            fewest = std::min(fewest, spare.size());
        }
        if (mine.empty()) return new Slot;
        auto* const slot = mine.back().release();
        mine.pop_back();
        return slot;
    }

    void Give(Slot* slot) noexcept {
        auto& mine = own.Get();
        mine.emplace_back(slot);
        if (mine.size() < 2u * Handful) return;
        Slots unused;
        std::lock_guard lock(mutex);
        move(mine, spare);
        if (++given % GivenPerLook != 0u) return;
        const auto idle = std::min(std::exchange(fewest, spare.size()), spare.size());
        if (idle > LeastKept) take(spare, unused, idle / 2u);
    }

private:
    static constexpr std::size_t Handful = 64;
    static constexpr std::size_t LeastKept = 512;
    static constexpr std::size_t GivenPerLook = 256;

    static void take(Slots& from, Slots& to, std::size_t count) {
        const auto first = from.end() - static_cast<std::ptrdiff_t>(count);
        to.insert(to.end(), std::make_move_iterator(first), std::make_move_iterator(from.end()));
        from.erase(first, from.end());
    }
    static void move(Slots& from, Slots& to) { take(from, to, std::min(from.size(), Handful)); }

    SrwMutex mutex;
    Slots spare;
    FastTls<Slots> own;
    std::size_t fewest = 0;
    std::size_t given = 0;
};

SlotPool& slots() {
    static auto& pool = *new SlotPool();
    return pool;
}

template <typename T>
struct OwnersRoom {
    using value_type = T;

    explicit OwnersRoom(Slot* slot) noexcept : slot(slot) {}
    template <typename TOther>
    OwnersRoom(const OwnersRoom<TOther>& other) noexcept : slot(other.slot) {}

    [[nodiscard]] T* allocate(std::size_t) noexcept {
        static_assert(sizeof(T) <= sizeof(slot->owners) && alignof(T) <= alignof(std::max_align_t));
        return reinterpret_cast<T*>(slot->owners.data());
    }
    void deallocate(T*, std::size_t) noexcept { slots().Give(slot); }
    template <typename TOther>
    [[nodiscard]] bool operator==(const OwnersRoom<TOther>& other) const noexcept { return slot == other.slot; }

    Slot* slot;
};

}

void ResolvedDraw::Renew(const Operation& next, std::size_t stageCount) {
    operation = next;
    stages.resize(stageCount);
    uses.clear();
    complete = true;
    writtenMoved = false;
    targetBegin = 0;
    targetEnd = 0;
    imageBegin = 0;
    state.reset();
    decodeReads.clear();
    lanePlan.reset();
    offsets = {};
    aheadPipeline.Clear();
    nonTargetWrite = {};
    awake = {};
    sleepersAsked = nullptr;
    readPages.decode.clear();
    readPages.others.clear();
    readPages.writes = false;
    readPages.prepared = false;
    touches.Clear();
    hasOverwriteDispatch = false;
}

void ResolvedDraw::LetGo() {
    for (auto& stage : stages) {
        stage.owners.clear();
        stage.tableMap.reset();
        stage.program.gpuKeys.reset();
        stage.program.tables.reset();
        stage.program.preparedTables.reset();
    }
    state.reset();
    sleepersAsked = nullptr;
    lanePlan.reset();
    aheadPipeline.Clear();
}

std::shared_ptr<ResolvedDraw> TakeRecord() {
    auto* const slot = slots().Take();
    return {&slot->record, [](ResolvedDraw* record) { record->LetGo(); }, OwnersRoom<ResolvedDraw>(slot)};
}

}
