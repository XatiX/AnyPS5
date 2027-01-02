#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_JOBS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_JOBS_HPP

#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/PassUnit.hpp"
#include "prx/libSceAgcDriver/Unified/src/Resolve/Shared.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

const char* swapLaneStage(std::uint32_t queue, const char* stage) {
    auto& watch = laneWatch(queue);
    watch.queue.store(queue, std::memory_order_relaxed);
    watch.since.store(watchNow(), std::memory_order_relaxed);
    return watch.stage.exchange(stage, std::memory_order_relaxed);
}

class LaneStage {
public:
    LaneStage(std::uint32_t queue, const char* stage) : queue(queue), previous(swapLaneStage(queue, stage)), stage(stage), started(FrameTimeline::Tracing() ? FrameTimeline::SteadyNow() : 0) {}
    ~LaneStage() {
        swapLaneStage(queue, previous);
        if (started == 0 || stage[0] != 'a') return;
        constexpr std::int64_t LongWait = 50000;
        if (const auto waited = FrameTimeline::SteadyNow() - started; waited >= LongWait) FrameTimeline::TraceNamed(FrameTimeline::Event::LaneWaited, static_cast<std::uint64_t>(waited), queue, stage);
    }
    LaneStage(const LaneStage&) = delete;
    LaneStage& operator=(const LaneStage&) = delete;

private:
    std::uint32_t queue;
    const char* previous;
    const char* stage;
    std::int64_t started;
};

struct SharedBank {
    std::uint64_t version = 0;
    std::shared_ptr<const Registers> registers;
    Plans::Recycled<Registers> copies;

    [[nodiscard]] bool Matches(std::uint64_t now) const { return now != 0u && registers != nullptr && version == now; }

    [[nodiscard]] const std::shared_ptr<const Registers>& Ref(const Registers& live, std::uint64_t now) {
        if (registers == nullptr || version != now) {
            registers.reset();
            auto copy = copies.Take();
            *copy = live;
            registers = std::move(copy);
            version = now;
        }
        return registers;
    }

    [[nodiscard]] std::shared_ptr<const Registers> Of(const Registers& live, std::uint64_t now) {
        if (now == 0u) return std::make_shared<const Registers>(live);
        return Ref(live, now);
    }
};

struct SharedBases {
    static constexpr std::size_t Slots = 2048;
    struct Slot {
        std::uint64_t content = 0;
        std::shared_ptr<const Registers> registers;
    };
    std::vector<Slot> slots = std::vector<Slot>(Slots);

    [[nodiscard]] const std::shared_ptr<const Registers>& Ref(const Registers& live, std::uint64_t content) {
        auto& slot = slots[static_cast<std::size_t>((content >> 1u) ^ (content >> 33u)) & (Slots - 1u)];
        if (slot.content != content || slot.registers == nullptr) slot = {content, std::make_shared<const Registers>(live)};
        return slot.registers;
    }

    [[nodiscard]] std::shared_ptr<const Registers> Of(const Registers& live, std::uint64_t content) {
        return Ref(live, content);
    }
};

struct SharedBanks {
    SharedBank context;
    SharedBank userConfig;
    SharedBank shaderFull;
    SharedBases shader;
};

struct BatchPin {
    struct SeenSlot {
        const Registers* ptr = nullptr;
        std::uint32_t gen = 0;
    };
    std::vector<std::shared_ptr<const Registers>> banks;
    std::vector<std::shared_ptr<const DriverDetail::Submission>> submissions;
    std::array<SeenSlot, 128> rawSeen{};
    std::uint32_t seenGen = 1;
    const Registers* lastContext = nullptr;
    const Registers* lastUserConfig = nullptr;
    const Registers* lastShaderFull = nullptr;
    const Registers* lastShaderBase = nullptr;
    const DriverDetail::Submission* lastSubmission = nullptr;

    void resetSeen() {
        if (++seenGen == 0u) {
            rawSeen.fill({});
            seenGen = 1u;
        }
    }

    [[nodiscard]] const Registers* Pin(const std::shared_ptr<const Registers>& ptr, const Registers*& last) {
        const auto* raw = ptr.get();
        if (raw != last) {
            last = raw;
            auto& slot = rawSeen[static_cast<std::size_t>(((reinterpret_cast<std::uintptr_t>(raw) >> 6u) * 0x9e3779b97f4a7c15ull) >> 57u)];
            if (slot.gen == seenGen && slot.ptr == raw) return raw;
            slot = {raw, seenGen};
            if (banks.capacity() == 0u) banks.reserve(32u);
            banks.push_back(ptr);
        }
        return raw;
    }

    void PinSubmission(const std::shared_ptr<const DriverDetail::Submission>& ptr) {
        const auto* raw = ptr.get();
        if (raw != nullptr && raw != lastSubmission) {
            lastSubmission = raw;
            submissions.push_back(ptr);
        }
    }

    [[nodiscard]] const Registers* Own(std::shared_ptr<const Registers> ptr) {
        const auto* raw = ptr.get();
        banks.push_back(std::move(ptr));
        return raw;
    }

    void MoveInto(std::vector<std::shared_ptr<const Registers>>& dstBanks, std::vector<std::shared_ptr<const DriverDetail::Submission>>& dstSubmissions) {
        resetSeen();
        lastContext = nullptr;
        lastUserConfig = nullptr;
        lastShaderFull = nullptr;
        lastShaderBase = nullptr;
        lastSubmission = nullptr;
        if (!banks.empty()) {
            dstBanks.clear();
            dstBanks.insert(dstBanks.end(), std::make_move_iterator(banks.begin()), std::make_move_iterator(banks.end()));
            banks.clear();
        }
        if (!submissions.empty()) {
            dstSubmissions.clear();
            dstSubmissions.insert(dstSubmissions.end(), std::make_move_iterator(submissions.begin()), std::make_move_iterator(submissions.end()));
            submissions.clear();
        }
    }

    void Clear() {
        resetSeen();
        lastContext = nullptr;
        lastUserConfig = nullptr;
        lastShaderFull = nullptr;
        lastShaderBase = nullptr;
        lastSubmission = nullptr;
        if (!banks.empty()) banks.clear();
        if (!submissions.empty()) submissions.clear();
    }
};

class JobState {
public:
    void Take(const QueueState& live, const BankVersions& versions, SharedBanks& shared, std::uint64_t base = 0u, BatchPin* pin = nullptr) {
        if (whole != nullptr) whole.reset();
        if (pin != nullptr) {
            if (shaderFull != nullptr) shaderFull.reset();
            if (shaderBase != nullptr) shaderBase.reset();
            if (context != nullptr) context.reset();
            if (userConfig != nullptr) userConfig.reset();
            if (shared.shaderFull.Matches(versions.shader)) {
                shaderFullPtr = pin->Pin(shared.shaderFull.Ref(live.shader, versions.shader), pin->lastShaderFull);
                shaderBasePtr = nullptr;
            } else if (base != 0u) {
                shaderFullPtr = nullptr;
                shaderBasePtr = pin->Pin(shared.shader.Ref(live.shader, base), pin->lastShaderBase);
            } else if (versions.shader != 0u) {
                shaderFullPtr = pin->Pin(shared.shaderFull.Ref(live.shader, versions.shader), pin->lastShaderFull);
                shaderBasePtr = nullptr;
            } else {
                shaderFullPtr = nullptr;
                shaderBasePtr = nullptr;
                shader.CopyValues(live.shader);
            }
            contextPtr = versions.context != 0u ? pin->Pin(shared.context.Ref(live.context, versions.context), pin->lastContext) : pin->Own(std::make_shared<const Registers>(live.context));
            userConfigPtr = versions.userConfig != 0u ? pin->Pin(shared.userConfig.Ref(live.userConfig, versions.userConfig), pin->lastUserConfig) : pin->Own(std::make_shared<const Registers>(live.userConfig));
        } else {
            if (shared.shaderFull.Matches(versions.shader)) {
                shaderFull = shared.shaderFull.Of(live.shader, versions.shader);
                shaderFullPtr = shaderFull.get();
                if (shaderBase != nullptr) shaderBase.reset();
                shaderBasePtr = nullptr;
            } else if (base != 0u) {
                if (shaderFull != nullptr) shaderFull.reset();
                shaderFullPtr = nullptr;
                shaderBase = shared.shader.Of(live.shader, base);
                shaderBasePtr = shaderBase.get();
            } else if (versions.shader != 0u) {
                shaderFull = shared.shaderFull.Of(live.shader, versions.shader);
                shaderFullPtr = shaderFull.get();
                if (shaderBase != nullptr) shaderBase.reset();
                shaderBasePtr = nullptr;
            } else {
                if (shaderFull != nullptr) shaderFull.reset();
                if (shaderBase != nullptr) shaderBase.reset();
                shaderFullPtr = nullptr;
                shaderBasePtr = nullptr;
                shader.CopyValues(live.shader);
            }
            context = shared.context.Of(live.context, versions.context);
            contextPtr = context.get();
            userConfig = shared.userConfig.Of(live.userConfig, versions.userConfig);
            userConfigPtr = userConfig.get();
        }
        indexBase = live.indexBase;
        drawIndirectBase = live.drawIndirectBase;
        dispatchIndirectBase = live.dispatchIndirectBase;
        indexBufferSize = live.indexBufferSize;
        indexType = live.indexType;
        instanceCount = live.instanceCount;
        predication = live.predication;
        sampleDumpBlocks = live.sampleDumpBlocks;
        splitRenderExtent = live.splitRenderExtent;
        splitPrepare = live.splitPrepare;
    }

    void Release() {
        contextPtr = nullptr;
        userConfigPtr = nullptr;
        shaderFullPtr = nullptr;
        shaderBasePtr = nullptr;
        if (context != nullptr) context.reset();
        if (userConfig != nullptr) userConfig.reset();
        if (shaderFull != nullptr) shaderFull.reset();
        if (shaderBase != nullptr) shaderBase.reset();
        if (whole != nullptr) whole.reset();
    }

    [[nodiscard]] const Registers& Shader(std::span<const PatchWord> patch) {
        if (shaderFullPtr != nullptr) return *shaderFullPtr;
        if (shaderBasePtr == nullptr) return shader;
        shader.CopyValues(*shaderBasePtr);
        shaderBasePtr = nullptr;
        if (shaderBase != nullptr) shaderBase.reset();
        for (const auto& [first, count] : {std::pair{0x00cu, 32u}, std::pair{0x04cu, 16u}, std::pair{0x082u, 2u}, std::pair{0x08cu, 32u}, std::pair{0x102u, 2u}, std::pair{0x10cu, 32u}}) {
            for (std::uint32_t index = 0; index < count; ++index) shader.erase(first + index);
        }
        for (const auto& word : patch) {
            if (word.Source() == PatchSource::Shader) shader.insert_or_assign(word.Index(), word.value);
        }
        return shader;
    }

    [[nodiscard]] const QueueState& Whole(std::span<const PatchWord> patch) {
        if (whole != nullptr) return *whole;
        whole = std::make_unique<QueueState>();
        auto& into = *whole;
        into.shader = Shader(patch);
        into.context = *contextPtr;
        into.userConfig = *userConfigPtr;
        into.indexBase = indexBase;
        into.drawIndirectBase = drawIndirectBase;
        into.dispatchIndirectBase = dispatchIndirectBase;
        into.indexBufferSize = indexBufferSize;
        into.indexType = indexType;
        into.instanceCount = instanceCount;
        into.predication = predication;
        into.sampleDumpBlocks = sampleDumpBlocks;
        into.splitRenderExtent = splitRenderExtent;
        into.splitPrepare = splitPrepare;
        return into;
    }

private:
    Registers shader;
    const Registers* shaderFullPtr = nullptr;
    const Registers* shaderBasePtr = nullptr;
    const Registers* contextPtr = nullptr;
    const Registers* userConfigPtr = nullptr;
    std::shared_ptr<const Registers> shaderFull;
    std::shared_ptr<const Registers> shaderBase;
    std::shared_ptr<const Registers> context;
    std::shared_ptr<const Registers> userConfig;
    std::unique_ptr<QueueState> whole;
    std::uint64_t indexBase = 0;
    std::uint64_t drawIndirectBase = 0;
    std::uint64_t dispatchIndirectBase = 0;
    std::optional<std::uint32_t> indexBufferSize;
    std::uint32_t indexType = 0;
    std::uint32_t instanceCount = 1;
    Predication predication;
    std::uint32_t sampleDumpBlocks = AllSampleDumpBlocks;
    std::optional<std::array<std::uint32_t, 2>> splitRenderExtent;
    bool splitPrepare = false;
};

constexpr std::size_t PendingLimit = 12288;

std::size_t poolWorkers() {
    static const std::size_t workers = [] {
        return static_cast<std::size_t>(std::max<std::uint32_t>(CpuCacheProfile::Current().builderWorkers, 2u));
    }();
    return workers;
}

std::size_t pooledReplayBatch() {
    if (!RecordAhead::OnBuilders()) return std::size_t{0};
    return DrawPacks::Pack::Draws;
}

struct CatchUp {
    SrwMutex mutex;
    std::map<std::uint32_t, std::pair<std::uint64_t, std::uint32_t>> lastPushed;
    std::atomic<std::uint64_t> waits{0}, timeouts{0};
};

CatchUp& catchUp() {
    static auto& state = *new CatchUp();
    return state;
}

constexpr std::uint32_t LaneQueues = QueueNumbers;

bool orderingWait(const Operation& operation) {
    if (operation.kind != OpKind::Wait || operation.address == 0u || operation.function == 0u) return false;
    return operation.function != 5u || operation.value != 0u;
}

void notePushed(const Operation& operation) {
    if (operation.queue == 0u || !orderingWait(operation)) return;
    auto& state = catchUp();
    std::lock_guard lock(state.mutex);
    state.lastPushed[operation.queue] = {operation.submission, operation.packetOffset};
}

template <typename Stages, typename Program>
std::vector<EarlyResolve::Range> readsOf(const std::vector<EarlyResolve::Range>& decoded, const Stages& stages, Program program) {
    auto reads = decoded;
    for (const auto& stage : stages) {
        const StageProgram& built = program(stage);
        if (built.capture != nullptr) reads.insert(reads.end(), built.capture->snapshot.tables.ranges.begin(), built.capture->snapshot.tables.ranges.end());
    }
    return reads;
}

std::vector<EarlyResolve::Range> readsOf(const ProgramSet& programs) {
    return readsOf(programs.decodeReads, programs.stages, [](const StageProgram& stage) -> const StageProgram& { return stage; });
}

std::vector<EarlyResolve::Range> readsOf(const ResolvedDraw& resolved) {
    return readsOf(resolved.decodeReads, resolved.stages, [](const ResolvedStage& stage) -> const StageProgram& { return stage.program; });
}

struct BuildTargets {
    std::shared_ptr<const Graphics::Context> contextOwner;
    const Graphics::Context* context = nullptr;
    ShaderRecompiler::SpirvTarget graphics;
    ShaderRecompiler::SpirvTarget wave32;
    ShaderRecompiler::SpirvTarget wave64;
    TemplateTable* templates = nullptr;
    bool fixedSlots = false;
};

struct BuiltDrawJob;

struct JobFacts {
    const DriverDetail::Submission* submission = nullptr;
    const BuildTargets* targets = nullptr;
    std::shared_ptr<EarlyDispatch> early;
    std::function<void(BuiltDrawJob&)> renew;
    bool (*replay)(void*, BuiltDrawJob&) = nullptr;
    void (*finish)(void*, BuiltDrawJob&) = nullptr;
    void* resolver = nullptr;
    std::vector<std::shared_ptr<BuiltDrawJob>> followers;
    std::vector<std::shared_ptr<const Registers>> pinnedBanks;
    std::vector<std::shared_ptr<const DriverDetail::Submission>> pinnedSubmissions;
    std::vector<Plans::StageLearn> learned;
    std::unique_ptr<ProgramSet> programSet;
    std::string reason;
    std::uint64_t buildNanoseconds = 0;
    std::uint64_t memoryTicket = 0;
    std::int64_t submittedAt = 0;
    bool dispatch = false;
    bool passthrough = false;
    bool replayed = false;
    bool learn = false;
    bool built = false;
    bool usedForWork = true;
};

struct BuiltDrawJob : JobFacts {
    Loop::ItemPtr held;
    JobState state;
    std::vector<PatchWord> patch;
    std::atomic<bool> done{false};
    std::atomic<std::uint32_t> doneWaiters{0};
    SrwMutex doneMutex;
    SrwCondVar doneCv;

    BuiltDrawJob() = default;
    BuiltDrawJob(const BuiltDrawJob&) = delete;
    BuiltDrawJob& operator=(const BuiltDrawJob&) = delete;

    void RenewPassthrough() {
        if (usedForWork) {
            Renew();
            usedForWork = false;
        }
        passthrough = true;
        replayed = false;
        done.store(true, std::memory_order_release);
    }

    void Renew() {
        usedForWork = true;
        submission = nullptr;
        targets = nullptr;
        if (early != nullptr) early.reset();
        if (renew) renew = nullptr;
        replay = nullptr;
        finish = nullptr;
        resolver = nullptr;
        if (!followers.empty()) followers.clear();
        if (!pinnedBanks.empty()) pinnedBanks.clear();
        if (!pinnedSubmissions.empty()) pinnedSubmissions.clear();
        if (!learned.empty()) learned.clear();
        if (programSet != nullptr) programSet.reset();
        if (!reason.empty()) reason.clear();
        buildNanoseconds = 0;
        memoryTicket = 0;
        submittedAt = 0;
        dispatch = false;
        passthrough = false;
        replayed = false;
        learn = false;
        built = false;
        if (!patch.empty()) patch.clear();
        done.store(false, std::memory_order_relaxed);
        doneWaiters.store(0u, std::memory_order_relaxed);
    }

    void Release() {
        state.Release();
        early.reset();
        programSet.reset();
        learned.clear();
    }

    [[nodiscard]] Loop::Item& Item() { return *held; }
    [[nodiscard]] Operation& Op() { return held->operation; }
    [[nodiscard]] const Registers& Shader() { return state.Shader(patch); }
    [[nodiscard]] const QueueState& Whole() { return state.Whole(patch); }
    [[nodiscard]] ProgramSet& Programs() {
        if (programSet == nullptr) programSet = std::make_unique<ProgramSet>();
        return *programSet;
    }
    [[nodiscard]] const ProgramSet& Programs() const { return *programSet; }
};

struct CommitBatch {
    static constexpr std::size_t Most = 16;

    std::vector<std::shared_ptr<BuiltDrawJob>> jobs;
    std::vector<Loop::ItemPtr> items;
};

inline const Registers& ResolveInput::Shader() const {
    return job != nullptr ? job->Shader() : state->shader;
}

}

struct EarlyDispatch {
    std::uint64_t program = 0;
    EarlyResolve::Witness witness;
    std::shared_ptr<BuiltDrawJob> again;
    std::shared_ptr<const ResolvedDraw> renewed;
    std::atomic<bool> done{false};
};

}

#endif
