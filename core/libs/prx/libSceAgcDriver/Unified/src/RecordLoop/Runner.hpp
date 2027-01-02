#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_RUNNER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_RUNNER_HPP

#include "prx/libSceAgcDriver/Unified/src/RecordLoop/LandingList.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

class Runner {
public:
    explicit Runner(std::uint32_t queue) : queue(queue) {}
#ifdef AGC_LABEL_SEQUENCE_TEST
    void StoreForTest(const Graphics::Context& context, std::uint64_t address, std::uint32_t value) {
        storeOpcode = 0x37u;
        storeBytes(context, address, std::as_bytes(std::span(&value, 1)));
    }
#endif
    ~Runner() {
        setDispatchPipelineWait(false);
        setPipelineHostStall(false);
        setPipelineClockPause(false);
    }
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;
    void Attach(bool sharedThread = false);
    void Report();
    void Step(Item&& item, bool inPlace = false);

    [[nodiscard]] bool Parked() const {
        return parked.has_value();
    }

    [[nodiscard]] bool LockMissed() const {
        return lockMissed;
    }

    [[nodiscard]] bool AwaitsOwnWork() const;
    void TraceStep(std::int64_t nanoseconds) const;

    [[nodiscard]] std::uint32_t Queue() const {
        return queue;
    }

    bool Resume();
    bool resumeParked();
    void noteGapWait(const Item& item);
    void Idle(bool settleRecorder = true);
    void SettleSharedIdle();
    void EndBurst();

private:
    std::vector<Item> retiredItems;
    void retireItem(Item&& item);
    void finish(const Item& item);
    void reportIdle();
    void honourSubmitRequest();
    void keepRecorderMoving();
    void settleIdle();
    bool renderingReady(const Item& item);
    void handle(const Item& item);

    struct Decided {
        std::uint64_t submission = 0;
        std::size_t start = 0;
        bool condition = false;
        bool passes = true;
    };
    bool guardsPass(const Item& item);
    void noteGuard(const Item& item, const OperationGuard& guard, bool passes) const;
    void settle(VulkanDevice& device, const char* why = "settling recorded work");
    void awaitLandings(VulkanDevice& device, std::uint64_t address, std::uint64_t bytes);
    bool evaluate(const OperationGuard& guard);
    void releaseFlip(const Item& item);

    static std::uint64_t codeOf(const Item& item) {
        return item.resolved != nullptr && !item.resolved->stages.empty() ? item.resolved->stages.back().program.codeAddress : 0u;
    }

    void startAhead(VulkanDevice& device);
    void prebuildDrawsAhead(VulkanDevice& device);

    struct EncoderBatchGuard {
        bool active;
        explicit EncoderBatchGuard(bool enabled) : active(enabled) {
            if (active) CommandEncoder::BeginBatch();
        }
        ~EncoderBatchGuard() {
            if (active) CommandEncoder::EndBatch();
        }
    };
    void convertArgumentsAhead(VulkanDevice& device, const Item& item);
    class Row;
    void passInRow(VulkanDevice& device, const Item& item);
    void passRowLabels(VulkanDevice& device, const RecordQueue& waiting, std::size_t place, std::size_t end);
    void flushRowLabels();
    bool drawChained(VulkanDevice& device, const Item& item);
    void draw(VulkanDevice& device, const Item& item);
    void sealPassWrites(VulkanDevice& device);
    void parkForBuild(VulkanDevice& device);
    [[nodiscard]] Record::DispatchesAhead dispatchesAhead(const Item& item);
    bool shortDispatch(const Graphics::Context& context, const Item& item);
    void dispatch(VulkanDevice& device, const Item& item);
    void storeBytes(const Graphics::Context& context, std::uint64_t address, std::span<const std::byte> bytes, bool inStream = false, std::unique_lock<RecordMutexType>* heldLock = nullptr);
    static std::optional<Pm4::MemoryCopy> memoryCopyOf(std::span<const std::uint32_t> words);
    void submitSoon(Graphics::Recorder& recorder, bool urgent = false);
    void sendCounters();
    static void writeCopy(std::uint64_t destination, std::span<const std::byte> bytes);
    static bool imagesBeside(VulkanDevice& device, const Pm4::MemoryCopy& copy);
    static std::shared_ptr<Graphics::Buffer> readForCopy(VulkanDevice& device, const Pm4::MemoryCopy& copy);
    static bool copyOnGpu(VulkanDevice& device, const Pm4::MemoryCopy& copy, bool besideImages);
    void landNow(VulkanDevice& device, std::span<const std::uint32_t> words);
    void timestamp(VulkanDevice& device, const Pm4::TimestampWrite& write);
    void raise(const Graphics::Context& context, std::uint32_t interrupt);
    void store(VulkanDevice& device, const Item& item);
    void wait(VulkanDevice& device, const Item& item);
    static std::uint64_t guestValue(const Operation& operation);
    bool probeWait(const Operation& operation, TickClock::time_point started);
    struct Answer {
        std::uint64_t floor = 0;
        std::uint64_t value = 0;
        char source = 0;
        bool heldBack = false;
    };
    std::optional<Answer> findAnswer(const Operation& operation);
    bool takeOver(const Operation& operation);
    void captureLoopEvent(const char* what, const Operation& operation, std::uint64_t address, std::uint64_t value, char source) const;
    void noteWait(const auto& operation, char source, std::uint64_t guest, TickClock::time_point started) const;

    struct Stored {
        std::uint64_t address = 0;
        std::size_t bytes = 0;
        std::uint64_t value = 0;
    };
    void stage(const char* name);
    void settleStage();

    static std::size_t stageSlot(const char* name) {
        return static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(name) * 0x9e3779b97f4a7c15ull) >> 58u);
    }

    std::string stageLine();

    std::uint32_t queue;
    Progress* busy = nullptr;
    bool drawnSinceSeal = false;
    TickClock::time_point lastSubmit{};
    TickClock::time_point lastReap{};
    TickClock::time_point lastUrgentSubmit{};
    std::uint32_t opsSinceKeep = 0;
    bool inRow = false;
    bool rowBrokeDispatch = false;
    bool owesSubmit = false;
    bool owesWake = false;
    std::uint32_t rowLabels = 0;
    std::uint32_t rowSampleDumps = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> rowSampleRanges;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> rowPendingBatch;
    std::vector<Labels::SmallLabel> rowLabelBatch;
    std::uint64_t countersSerial = 0;
    std::uint64_t lastSubmission = 0;
    std::uint64_t handedFloor = 0;
    std::optional<Answer> answer;
    bool waitBlocked = false;
    const char* stageName = "idle";
    std::uint64_t tracedSubmission = ~std::uint64_t{0};
    const Item* reached = nullptr;
    TickClock::time_point stageSince = TickClock::now();
    std::array<std::pair<const char*, std::uint64_t>, 64> stageTimes{};
    std::array<Decided, 8> decided{};
    std::size_t decidedNext = 0;
    Labels::WaitSources waitSources;
    std::array<Stored, 6> recent{};
    std::size_t recentNext = 0;
    TickClock::time_point lastWork{};
    TickClock::time_point lastWaitSubmit{};
    TickClock::time_point lastIdleReport{};
    TickClock::time_point reported = TickClock::now();
    enum class Joining : std::uint8_t { Samples, Label, Urgent };
    LandingList* landingList(const Graphics::Context& context, Joining joining, std::size_t payload = 0u);

    std::shared_ptr<LandingList> openList;
    std::uint32_t storeOpcode = 0;
    std::uint64_t openListRecorder = 0;
    std::pair<std::uint64_t, std::size_t> openListTail{};
    bool parkable = false;
    bool lockMissed = false;
    bool parkNext = false;
    bool burstNeedsFence = false;
    std::optional<Item> parked;
    std::future<void> renderingDone;
    bool renderingStopped = false;
    void setDispatchPipelineWait(bool active);
    void setPipelineClockPause(bool active);
    void setPipelineHostStall(bool active);

    std::uint64_t pipelineHostStall = 0;
    bool parkedForPipeline = false;
    bool dispatchPipelineWaitNoted = false;
    bool pipelineClockPaused = false;
    std::size_t aheadScanned = 0;
    std::uint64_t aheadPending = 0;
    TickClock::time_point parkedSince{};
    bool stallGateOpen = false;
    TickClock::time_point parkedWarned{};
};

std::map<std::uint32_t, std::thread> runners;

struct SharedThread {
    std::mutex mutex;
    std::vector<std::unique_ptr<Runner>> runners;
    std::atomic<std::uint64_t> registered{0};
    std::atomic<std::uint64_t> operations{0};
    std::atomic<std::uint64_t> parks{0};
    std::atomic<std::uint64_t> resumes{0};
    std::atomic<std::uint64_t> yields{0};
    std::atomic<std::uint64_t> idles{0};
    std::atomic<std::uint64_t> stallReleases{0};
    bool started = false;
};

SharedThread& sharedThread() {
    static auto& shared = *new SharedThread();
    return shared;
}

std::atomic<void (*)(bool)> parkedStallHook{nullptr};

void ensureShared(std::uint32_t queue);

}

}

#endif
