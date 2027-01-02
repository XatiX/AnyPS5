#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDQUEUE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDQUEUE_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/Operation.hpp"
#include "prx/libSceAgcDriver/Unified/include/OperationGuard.hpp"
#include "prx/libSceAgcDriver/Unified/include/Touches.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace AgcDriver::DriverDetail {
struct Submission;
}

namespace AgcDriver::Graphics {
struct ColorMetadataPass;
struct DepthExpandPass;
}

namespace AgcDriver::Unified::Resolve {
struct ResolvedDraw;
struct EarlyDispatch;
}

namespace AgcDriver::Unified::DrawPacks {
struct Pack;
}

namespace AgcDriver::Unified::Loop {

struct Item {
    Operation operation;
    std::shared_ptr<const Resolve::ResolvedDraw> resolved;
    std::shared_ptr<const DriverDetail::Submission> submission;
    std::optional<Pm4::DrawParameters> parameters;
    std::array<std::uint32_t, 3> groups{};
    std::vector<std::uint32_t> words;
    std::vector<OperationGuard> guards;
    std::uint32_t sampleDumpBlocks = 0;
    std::vector<std::byte> payload;
    std::shared_ptr<const Graphics::ColorMetadataPass> colorMetadataPass;
    const char* offsetRefusal = nullptr;
    bool follows = false;
    std::shared_ptr<const Graphics::DepthExpandPass> depthExpandPass;
    std::shared_ptr<Resolve::EarlyDispatch> early;
    std::shared_ptr<const DrawPacks::Pack> pack;
    std::uint32_t packDraw = 0;
    [[nodiscard]] bool ReplacesDraw() const { return colorMetadataPass != nullptr || depthExpandPass != nullptr; }
    void Reset();
};

using ItemPtr = std::unique_ptr<Item>;

inline constexpr std::size_t FinishedTogether = 256;

[[nodiscard]] ItemPtr NewItem();
void RetireItems(std::vector<ItemPtr>& batch);
void KeepFinished(std::vector<std::vector<ItemPtr>>& batches);
[[nodiscard]] bool AnyFinished();
bool RetireFinished();

struct QueueCounts {
    std::uint64_t pushed = 0;
    std::uint64_t popped = 0;
    std::uint64_t waited = 0;
    std::size_t deepest = 0;
};

class EarlierWork {
public:
    explicit EarlierWork(std::chrono::microseconds limit) : limit(limit) {}
    [[nodiscard]] bool Holds(std::uint64_t awaited, std::chrono::steady_clock::time_point now);
    void Clear() { since.reset(); }
    [[nodiscard]] std::uint64_t Holding() const { return holds; }
    [[nodiscard]] std::uint64_t GivenUp() const { return givenUp; }

private:
    std::chrono::microseconds limit;
    std::optional<std::chrono::steady_clock::time_point> since;
    std::uint64_t awaiting = 0;
    std::chrono::microseconds spent{0};
    std::uint64_t holds = 0;
    std::uint64_t givenUp = 0;
};

class RecordQueue {
public:
    static constexpr std::uint64_t NoSubmission = ~std::uint64_t{0};

    void Expect(std::uint64_t submission);
    void Push(Item item) { Push(std::make_unique<Item>(std::move(item))); }
    void Push(ItemPtr item);
    void Push(std::vector<ItemPtr>& batch);
    [[nodiscard]] std::optional<Item> Pop(std::chrono::milliseconds wait);
    [[nodiscard]] std::optional<Item> TryPop(Touches::Upcoming* upcoming = nullptr);
    [[nodiscard]] Item* Next(Touches::Upcoming* upcoming = nullptr);
    static constexpr std::size_t MostInRow = 1024;

    [[nodiscard]] std::size_t Following(const Item& first, std::span<const Item*> out, bool crosses = true, std::span<std::uint32_t> places = {}) const;
    [[nodiscard]] const Item& At(std::size_t place) const { return *taken[cursor + place]; }
    [[nodiscard]] static bool StaysInRow(const Item& item);
    [[nodiscard]] bool IndirectWithin(std::size_t count) const;
    void Skip(std::size_t count);
    void LookAhead(Touches::Upcoming& upcoming, std::size_t skip) const;
    [[nodiscard]] std::vector<std::vector<ItemPtr>>& Passed() { return passed; }
    void ForEachLeading(const std::function<bool(const Item&)>& visitor) const;
    bool TryForEachLeading(const std::function<bool(const Item&)>& visitor) const;
    std::size_t CollectLeadingDraws(std::size_t skip, std::size_t limit, std::vector<std::shared_ptr<const Resolve::ResolvedDraw>>& out) const;
    std::size_t CollectLeadingPipelineOps(std::size_t skip, std::size_t limit, std::vector<std::pair<bool, std::shared_ptr<const Resolve::ResolvedDraw>>>& out) const;
    void Close();
    [[nodiscard]] std::size_t Size() const;
    [[nodiscard]] std::optional<std::uint64_t> FrontSubmission() const;
    [[nodiscard]] std::optional<std::uint64_t> ExpectedSubmission() const;
    [[nodiscard]] std::uint64_t Popped() const;
    [[nodiscard]] QueueCounts Counts() const;

private:
    [[nodiscard]] Item& takeNext();
    void noteTaken(std::size_t count);
    template <typename Visit>
    std::size_t collectLeading(std::size_t skip, std::size_t limit, Visit&& visit) const;
    void pushLocked(ItemPtr item);
    void takeWaitingLocked();
    void syncExpectedLocked();
    void noteTakenLocked(const Item& item);

    mutable SrwMutex mutex;
    SrwCondVar ready;
    std::vector<ItemPtr> items;
    std::vector<ItemPtr> taken;
    std::size_t cursor = 0;
    std::vector<std::vector<ItemPtr>> passed;
    std::deque<std::uint64_t> expected;
    std::deque<std::uint64_t> indirects;
    QueueCounts counts;
    std::atomic<std::uint64_t> popped{0};
    std::atomic<std::uint64_t> nextIndirect{NoSubmission};
    std::atomic<std::size_t> left{0};
    bool closed = false;
    std::uint32_t popWaiters = 0;
    std::atomic<bool> hasFront{false};
    std::atomic<std::uint64_t> frontSubmission{0};
    std::atomic<std::uint64_t> expectedSubmission{NoSubmission};
};

[[nodiscard]] bool OwnsLoop();
[[nodiscard]] bool QueuesFlipsFirst();
[[nodiscard]] bool ReleasesRecordedFlips();
[[nodiscard]] RecordQueue& QueueFor(std::uint32_t queue);
[[nodiscard]] std::uint64_t WakeSerial();
void Wake();
void NoteMemoryCollected();
void WaitForWake(std::uint64_t seen, std::chrono::microseconds limit);

}

#endif
