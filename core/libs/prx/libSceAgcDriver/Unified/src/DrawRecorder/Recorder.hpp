#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_RECORDER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_RECORDER_HPP

#include "prx/libSceAgcDriver/Unified/include/Sleepers.hpp"
#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Pipelines.hpp"

namespace AgcDriver::Unified::Record {

namespace {

class DrawRecorder {
public:
#ifdef AGC_LOOP_GUARD_TEST
    void ConsumeForTest(std::span<std::byte> bytes) {
        std::lock_guard lock(mutex);
        readFaults(bytes, 1u);
    }

    bool ConsumeWatchedForTest(std::span<std::byte> bytes, bool replace, bool validate) {
        std::lock_guard lock(mutex);
        struct Batch {
            void OweHostRead() { ++barriers; }
            void OnValidated(std::function<void()> action) { validations.push_back(std::move(action)); }
            void OnDiscard(std::function<void()> action) { discards.push_back(std::move(action)); }
            unsigned barriers = 0;
            std::vector<std::function<void()>> validations, discards;
        } batch;
        FaultBuffer slot{nullptr, 1u};
        const auto watch = [&] { slot.Watch(batch, [bytes] { readFaultHeader(bytes, true); }); };
        watch();
        if (replace) {
            for (auto& discard : batch.discards) discard();
            batch = {};
            watch();
        }
        watch();
        if (batch.barriers != 1u || batch.validations.size() != 1u) return false;
        if (validate) batch.validations.front()();
        const auto observed = slot.Observed();
        readFaults(bytes, slot.serial, observed);
        return observed == validate;
    }
#endif
    bool Precheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::vector<std::pair<std::uint64_t, std::uint64_t>>* reads, std::string& reason);

    void PrebuildDraw(const Context& context, const Resolve::ResolvedDraw& draw) {
        static_cast<void>(drawPipeline(context, draw, false));
    }

    bool DrawPipelinePending(const Context& context, const Resolve::ResolvedDraw& draw, bool prioritize = false);
    bool drawPipeline(const Context& context, const Resolve::ResolvedDraw& draw, bool deferred, bool prioritize = false);
    static bool prepatchPagesSafe(std::uint64_t address, std::uint64_t bytes);
    static bool uploadsPendingOver(std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] static std::array<std::uint32_t, 10> meshRuleWords(const Graphics::MeshArgumentRules& rules);
    [[nodiscard]] bool indicesReadable(const Graphics::Recorder& recorder, std::uint64_t address, std::size_t bytes);
    struct RestartTable {
        std::shared_ptr<Graphics::Buffer> buffer;
        std::uint64_t address = 0;
        std::uint32_t indexCount = 0;
        std::uint32_t indexSize = 0;
        std::uint32_t primitiveSize = 3;
        std::uint64_t stamp = 0;
        std::uint64_t keptSerial = 0;
        bool settled = false;
    };
    static constexpr std::size_t RestartTableBytesKept = std::size_t{64} << 20u;
    std::unordered_map<std::uint64_t, RestartTable> restartTables;
    std::size_t restartTableBytes = 0;
    [[nodiscard]] static std::uint64_t restartKeyOf(std::uint64_t address, std::uint32_t indexCount, std::uint32_t indexSize, std::uint32_t primitiveSize);
    [[nodiscard]] RestartTable* currentRestarts(Graphics::Recorder& recorder, std::uint64_t address, std::uint32_t indexCount, std::uint32_t indexSize, std::uint32_t primitiveSize);
    [[nodiscard]] RestartTable* restartsToConvert(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint32_t indexCount, std::uint32_t indexSize, std::uint32_t primitiveSize);
    void keepRestarts(Graphics::Recorder& recorder, RestartTable& table);
    [[nodiscard]] std::optional<VkDeviceAddress> placeRestarts(Graphics::Recorder& recorder, const Pm4::DrawParameters& parameters, std::uint32_t primitiveSize, std::uint64_t serial);
    [[nodiscard]] bool sameMeshWords(std::span<const std::byte> mine, std::span<const std::byte> theirs) const;
    [[nodiscard]] static bool meshArgumentsReadable(const Graphics::Recorder& recorder, const Pm4::DrawParameters::IndirectDraw& args, std::size_t bytes);

    template<typename TVisit>
    static void forEachStageKnownBuffer(const Resolve::ResolvedStage& stage, TVisit&& visit);
    static void collectLargeReads(std::span<const std::pair<std::uint64_t, std::uint64_t>> decodeReads, std::span<const Resolve::ResolvedStage> stages, std::vector<std::pair<std::uint64_t, std::uint64_t>>& out);
    static void WakeAhead(const Resolve::ResolvedDraw& work);
    static void ConsumeReadsAhead(const Resolve::ResolvedDraw& work, std::uint64_t submission);
    bool FindPipelineAhead(const Context& context, const Resolve::ResolvedDraw& draw);
    bool findPipeline(const Context& context, const Resolve::ResolvedDraw& draw);
    static bool layoutUsesGds(const Bindings::Layout& layout);

    bool DrawHasNonTargetWrite(const Resolve::ResolvedDraw& draw) {
        return draw.nonTargetWrite.Get([&] { return findNonTargetWrite(draw); });
    }

    bool findNonTargetWrite(const Resolve::ResolvedDraw& draw);
    bool NeedsIndirectPrepatch(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
    void PrepatchIndirectArguments(const Context& context, std::span<const IndirectPrepatchItem> items);
    bool RecordChained(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const Pm4::DrawParameters& parameters, const PackedDraw& source);
    bool recordChainedLocked(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const Pm4::DrawParameters& parameters, const PackedDraw& source, std::span<const RunDraw> run = {}, DrawChain::Miss knownMiss = DrawChain::Miss::None);
    [[nodiscard]] std::uint64_t ShortDispatchesRecorded();
    [[nodiscard]] std::uint64_t FollowedDraws();
    [[nodiscard]] std::uint64_t StoresPassed();
    [[nodiscard]] bool StorePassesChains(std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] std::uint64_t DrawsLeftToEncoder();
    [[nodiscard]] std::uint64_t PassesBegun();
    [[nodiscard]] std::uint64_t PassesStarted();
    [[nodiscard]] std::uint64_t PassesTakenUp();
    [[nodiscard]] static bool startsPasses();
    std::size_t RecordChainedRun(const Context& context, std::span<const RunDraw> run, RunSteps& steps);
    bool Record(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason, const std::shared_ptr<const Resolve::ResolvedDraw>* offer = nullptr);
    void NoteLoopItem(std::uint32_t queue, std::uint64_t run, bool operation);
    void FlushRunNotes();
    void NoteRecordFrame();
    VkRenderPass resolveRenderPass(const Context& context, VkFormat format, std::uint32_t samples);
    bool RecordColorMetadataPass(const Context& context, const Graphics::ColorMetadataPass& pass, std::string& reason);
    bool RecordDepthExpandPass(const Context& context, const Graphics::DepthExpandPass& pass, std::string& reason);
    bool DispatchPipelinePending(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch);
    void BeginDispatchPipelineWait();
    void EndDispatchPipelineWait();
    bool DispatchPrecheck(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::string& reason);
    bool RecordShortDispatch(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const std::array<std::uint32_t, 3>& groups, const PackedDraw& source, const DispatchesAhead& ahead);
    bool RecordDispatch(const Context& context, const Resolve::ResolvedDraw& dispatch, const std::array<std::uint32_t, 3>& groups, std::string& reason, const DispatchesAhead& ahead);

    struct CensusWatched {
        std::mutex mutex;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
        std::atomic<bool> any{false};
    };
    static CensusWatched& censusWatched();
    static void watchCensusRange(std::uint64_t address, std::uint64_t bytes);

    static void watchRecordEvent(const char* event, const Images::Surface& record, std::uint64_t program, const std::string& detail = {});
    void traceWriters(const Resolve::ResolvedDraw& work, const char* what);
    void noteUses(const Resolve::ResolvedDraw& work, const char* what);
    std::string Line();

private:
    void noteExtent(const Resolve::ResolvedDraw& draw, std::uint64_t times = 1u);
    std::string extentLine();

public:
    std::uint64_t WriteBackAll(const Context& context, Graphics::Recorder& recorder);
    void LandWrittenBack();
    void Detach(const Context& context);

private:
    bool attach(const Context& context, std::string& reason);
    void refuse(const std::string& reason);
    void drainSurfaces(const Context& context, Graphics::Recorder& recorder);
    void scheduleLandings(const Context& context);
    void landWrites();
    void landOwned(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& written, const std::vector<std::uint64_t>& serials);
    void landWritten(std::uint64_t begin, std::uint64_t size, std::uint64_t serial);
    void landKnownWrites(std::uint64_t completed);
    void landDiffs(const std::vector<KnownWrite>& diffs);
    std::uint64_t mirrorKnownWrite(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t noteAddress, std::uint64_t noteBytes);

    static bool isFloatingSurfaceFormat(VkFormat format) {
        return format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R32G32B32A32_SFLOAT || format == VK_FORMAT_R32G32_SFLOAT || format == VK_FORMAT_R32_SFLOAT || format == VK_FORMAT_R16G16_SFLOAT || format == VK_FORMAT_R16_SFLOAT || format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    }

    static bool isBindlessStorageTable(const TableImages& entry);
    static bool tableStoresReported(const Tables::Mirror& mirror);

    static std::uint32_t rejectedStorageElement() {
        return ShaderRecompiler::ImageTableAbi::PoisonCode(static_cast<std::uint32_t>(ShaderRecompiler::ImageTableAbi::PoisonReason::DriverRejected));
    }

    static ShaderRecompiler::BdaAbi::Fault readFaultHeader(std::span<const std::byte> bytes, bool reportLoop);
    void watchLoops(Graphics::Recorder& recorder, std::uint64_t serial);
    void readFaults(std::span<std::byte> bytes, std::uint64_t serial, bool observed = false);
    void landTableStores(Graphics::Recorder& recorder);
    VkBuffer faultFor(const Context& context, std::uint64_t serial, std::uint64_t completed);
    void retireMapId(std::uint64_t id);
    static bool recycleMap(std::shared_ptr<Graphics::Buffer> buffer);

    static std::shared_ptr<Graphics::Buffer> makeMap(const Context& context, std::size_t bytes) {
        return std::make_shared<Graphics::Buffer>(context, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, ResidencyService::ShaderReadMemory(context, bytes));
    }

    static std::shared_ptr<Graphics::Buffer> takeMap(const Context& context, std::size_t bytes);
    std::shared_ptr<Graphics::Buffer> preparedMap(const Tables::Mirror& mirror);
    bool drainRetiredMaps(std::uint64_t completed);
    VkBuffer mapBuffer(const Context& context, const Tables::Mirror& mirror, std::uint64_t serial, std::uint64_t completed);

    std::optional<std::uint64_t> ringWrite(std::span<const std::byte> bytes, std::uint64_t serial, std::uint64_t completed) {
        return WriteRing(*space, ring->Bytes(), bytes, serial, completed);
    }

    static bool isDynamicWordsBinding(const Bindings::Binding& binding) {
        return binding.source == Bindings::Source::Words && binding.count == 1u;
    }

    static bool pushDescriptorsEnabled();
    static bool usesComputePushDescriptors(const Context& context, const Resolve::ResolvedDraw& draw, std::uint32_t set);
    static std::vector<std::uint32_t> layoutKeyFor(const Resolve::ResolvedDraw& draw, std::uint32_t set, bool push = false);
    VkDescriptorSetLayout setLayout(const Context& context, const Resolve::ResolvedDraw& draw, std::uint32_t set);
    bool writeSetPush(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, std::string& reason, std::array<VkDescriptorBufferInfo, 8>& infos, std::array<VkWriteDescriptorSet, 8>& writes, std::uint32_t& writeCount, VkBuffer* faultHandle = nullptr);
    VkDescriptorPool createPool(const Context& context, std::uint32_t maxSets = PoolSets, std::uint32_t maxBuffers = PoolBuffers);

    static constexpr std::uint32_t MaxStaticSets = StaticPoolSets * 8u;
    static constexpr std::uint32_t MaxTableMapStaticSets = StaticPoolSets * 4u;
    void drainRetiredTableMapPools(const Context& context, std::uint64_t serial, std::uint64_t completed);
    void rotateTableMapStaticPools(const Context& context, std::uint64_t serial, std::uint64_t completed);
    VkDescriptorSet allocateStaticSet(const Context& context, VkDescriptorSetLayout layout, bool hasTableMap, std::uint64_t serial, std::uint64_t completed, bool& cached);
    VkDescriptorPool poolFor(const Context& context, std::uint64_t serial, std::uint64_t completed, bool fresh);
    VkDescriptorSet allocateSet(const Context& context, VkDescriptorSetLayout layout, std::uint64_t serial, std::uint64_t completed);

    template<typename TPut>
    void serveKnownBuffers(const Context& context, const Resolve::ResolvedStage& stage, std::uint64_t serial, std::uint64_t completed, TPut&& put, std::uint64_t skipMask = 0u);

    struct GpuWatch {
        std::mutex mutex;
        std::vector<std::byte> last;
        std::uint32_t lines = 0;
        bool readSinceChange = false;
    };
    static GpuWatch& gpuWatch();
    static std::pair<std::uint64_t, std::uint64_t>& gpuWatchRange();
    void watchOnGpu(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t program, std::uint32_t queue, std::uint64_t submission, bool reader = false);

    struct InputCompareTotals {
        std::mutex mutex;
        std::map<std::pair<std::uint64_t, int>, std::pair<std::uint64_t, std::uint64_t>> counts;
        std::uint64_t compared = 0;
        std::uint32_t lines = 0;
        std::map<std::string, std::uint64_t> paths;
    };
    static InputCompareTotals& inputCompareTotals();
    void flushCompares(const Context& context, Graphics::Recorder& recorder);

    struct PendingCompare {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        DrawInput input;
        int kind = 0;
        std::uint64_t codeAddress = 0;
        int state = 0;
        std::vector<std::byte> before;
    };
    void recordCompare(Graphics::Recorder& recorder, std::uint32_t slot, PendingCompare&& pending);
    void readIndirectGroups(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, VkBuffer arguments, VkDeviceSize offset, std::uint64_t codeAddress);
    bool willProbeDrawArguments(const Pm4::DrawParameters::IndirectDraw& args, std::uint64_t codeAddress) const;
    void probeDrawArguments(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, const Pm4::DrawParameters::IndirectDraw& args, bool indexed, const char* source, VkBuffer arguments, VkDeviceSize offset, const std::optional<DrawInput>& count, std::uint64_t codeAddress, VkBuffer original = VK_NULL_HANDLE, VkDeviceSize originalOffset = 0);
    static void noteImage(const Resolve::ResolvedStage& stage, Downgrades::Kind kind, std::uint32_t index, const Heap::SlotRequest& request, const char* what);
    static void noteKnown(const Resolve::ResolvedStage& stage, Downgrades::Kind kind, std::uint32_t index, std::uint64_t address, std::uint64_t bytes, std::uint64_t served);
    bool rangeReadableCached(std::uint64_t address, std::uint64_t bytes);
    std::optional<std::uint64_t> ringCopy(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed, bool skipPendingCheck = false, bool skipOwnedCheck = false, bool skipReadableCheck = false);

    template <typename THandle>
    static std::uint64_t handleBits(THandle handle);

    template <typename THandle>
    static THandle handleFrom(std::uint64_t bits);
    RecordPlans::Generations plannedGenerations() const;
    void plannedMiss(RecordPlans::Miss miss);
    void notePlannedDraw(const Graphics::PipelineSetLayouts& sets, const std::shared_ptr<Graphics::Pipeline>& pipeline, std::uint64_t storeHash, const Graphics::VertexInputLayout& vertexInput, const std::optional<Graphics::State>& masked);
    void beginPlanned(const Resolve::ResolvedDraw& work, bool dispatch);

    static bool drawTapes(const Resolve::ResolvedDraw& work) {
        return work.state != nullptr && !work.state->stages.mesh.has_value();
    }

    static bool tapeDiagnostics();
    RecordPlans::RunStamp tapeStamp() const;
    void flushRunNotes(RecordPlans::Flush cause);
    void openTapeRun(std::uint32_t queue, std::uint64_t run);
    void beginTape(const Resolve::ResolvedDraw& work, RecordPlans::Plan& plan);
    void tapeUseRanges(const Resolve::ResolvedDraw& work, bool all);
    void refreshTapeDepth();
    bool tapePreClear(const Context& context, const Resolve::ResolvedDraw& work);
    bool tapeReadsPending(const Resolve::ResolvedDraw& work, const Pm4::DrawParameters* parameters);
    void deferRunNotes(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const char* source);
    std::uint32_t tapStage(const Resolve::ResolvedStage& stage) const;
    static RecordPlans::PassId tapePassId(Graphics::Recorder& recorder);
    bool passMemoCurrent(Graphics::Recorder& recorder, const Graphics::State& state);
    bool tapeTargetsClear(const Context& context, const Resolve::ResolvedDraw& draw);
    static void passFactsOf(const Graphics::State& state, std::span<const std::shared_ptr<Images::Surface>> targetRecords, const std::shared_ptr<Images::DepthRecord>& depthRecord, RecordPlans::PassFacts& out);
    static RecordPlans::IndirectRules indirectRulesOf(const Pm4::DrawParameters& parameters, RecordPlans::Indirect indirect, bool checked);
    void learnRecords(const std::vector<std::shared_ptr<Images::Surface>>& ownRecords);
    void endTape(const Resolve::ResolvedDraw& work, bool recorded);
    void decidePlanned(const Resolve::ResolvedDraw& work, bool dispatch);
    void endPlanned(const Resolve::ResolvedDraw& work, bool recorded, std::uint64_t spent);
    void emitFallback(RecordPlans::EmitMiss miss);

    void emitDerived(RecordPlans::Piece piece) const {
        if (planned.emitting) RecordPlans::NoteDerived(piece);
    }

    void beginEmit();
    static std::uint8_t staticSetFlags(const Resolve::ResolvedDraw& draw, std::uint32_t set);
    VkBuffer staticSetTableMapHandle(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed);
    RecordPlans::LearnedSet staticSetNow(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint8_t flags, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle);
    bool emitStaticSet(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, VkDescriptorSet& out);
    void rememberStaticSet(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, VkDescriptorSet value, bool isStatic);

    enum class KnownEmit : std::uint8_t { Replayed, Derive, Failed };
    [[nodiscard]] bool knownWriteNoted(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t allocations) const;
    [[nodiscard]] std::uint64_t mirroredWrite(std::uint64_t address, std::uint64_t bytes, std::uint64_t removals) const;
    void countSkippedWrite(std::uint64_t bytes);

    template <typename TPut>
    KnownEmit replayKnownBuffers(const Context& context, const Resolve::ResolvedStage& stage, std::uint64_t serial, std::uint64_t completed, TPut&& put, std::uint64_t& replayedMask);

    template <typename TPut>
    void serveOrReplayKnown(const Context& context, const Resolve::ResolvedStage& stage, std::uint64_t serial, std::uint64_t completed, TPut&& put);
    static std::optional<std::uint64_t> learnedInput(const RecordPlans::Plan& plan, RecordPlans::InputKind kind, std::uint32_t index);
    bool replaysInput(const Context& context, RecordPlans::InputKind kind, std::uint32_t index, std::uint64_t address, std::uint64_t bytes, InputSource& outSource, std::optional<DrawInput>& outInput);

    static RecordPlans::Operand fixedOperand(std::uint64_t value) {
        return {RecordPlans::Source::Plan, 0u, value};
    }

    static RecordPlans::Operand batchOperand(std::uint16_t slot, std::uint64_t value) {
        return {RecordPlans::Source::Batch, slot, value};
    }

    static RecordPlans::Operand patchOperand(std::uint16_t slot, std::uint64_t value) {
        return {RecordPlans::Source::Patched, slot, value};
    }

    void listCommand(RecordPlans::Op op, std::span<const RecordPlans::Operand> operands) {
        if (planned.listing && !emitList.Add(op, operands)) planned.listing = false;
    }

    template <typename TIssue>
    bool issueCommand(TIssue& issue, RecordPlans::Op op, std::span<const RecordPlans::Operand> operands, std::span<const std::byte> bytes = {});
    void setsOperands(VkPipelineBindPoint point, VkPipelineLayout layout, std::uint32_t first, std::uint16_t batchSlot, VkDescriptorSet set, std::span<const std::uint32_t> offsets, std::uint16_t patchSlot);
    bool bindSets(PFN_vkCmdBindDescriptorSets bind, VkCommandBuffer commands, std::uint64_t serial, bool passOpen, std::span<const std::uint64_t> values);
    void mergeKnownPaths(RecordPlans::Plan& plan) const;
    void learnPlanned(const Resolve::ResolvedDraw& work, std::uint64_t frame);
    std::uint64_t paddedKnownBuffer(const Context& context, std::uint64_t address, std::uint64_t bytes, std::uint64_t fixedBytes, std::uint64_t serial, std::uint64_t completed);
    std::uint64_t copyKnownBuffer(const Context& context, std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed, int quietHint = -1, bool* outGpuWritten = nullptr, int pendingHint = -1, bool knownNotOwned = false);
    std::optional<std::uint64_t> ringCopyOverPending(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed);
    bool overlayPendingWrites(const Context& context, std::uint64_t address, std::uint64_t bytes, std::uint64_t ringOffset);

    struct InputCopy {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::size_t merged = 0;
    };

    struct CopiedSpan {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        VkDeviceSize offset = 0;
    };

    struct ArgumentPatch {
        VkBuffer source = VK_NULL_HANDLE;
        VkDeviceSize sourceOffset = 0;
        VkDeviceSize ringOffset = 0;
        VkDeviceAddress sourceDevice = 0;
    };
    std::optional<DrawInput> copiedInput(std::vector<CopiedSpan>& done, std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed);
    void servePushKnownBuffers(const Context& context, const Resolve::ResolvedStage& stage, std::span<std::byte> block, std::uint64_t serial, std::uint64_t completed);

    struct StaticSetEntry {
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        std::uint32_t count = 0;
        std::array<VkBuffer, 8> buffers{};
        std::uint64_t mapRetireEpoch = 0;
        bool hasTableMap = false;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };
    std::optional<std::uint32_t> placeWords(std::span<const std::byte> bytes, std::uint64_t serial, std::uint64_t completed);
    bool writeWordsToRing(const Context& context, std::span<const Resolve::ResolvedStage> stages, const Bindings::Binding& binding, std::uint64_t serial, std::uint64_t completed, std::uint32_t& outOffset, std::string& reason);
    bool tryReuseStaticSet(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, VkDescriptorSetLayout layout, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, VkBuffer& faultHandle, VkDescriptorSet& outSet, StaticSetEntry*& outSlot, StaticSetEntry& outKey, std::array<const Bindings::Binding*, 8>* outDynamic = nullptr, std::uint32_t* outDynamicCount = nullptr);
    bool writeSet(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, VkDescriptorSet target, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, std::string& reason, bool clear = true, bool flush = true, VkBuffer* faultHandle = nullptr);

    struct WorkgroupMemoryBuffer {
        VkDevice device = VK_NULL_HANDLE;
        PFN_vkDestroyDescriptorPool destroyPool = nullptr;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        std::unique_ptr<Graphics::DeviceBuffer> buffer;
        ~WorkgroupMemoryBuffer() {
            if (pool != VK_NULL_HANDLE && destroyPool != nullptr) destroyPool(device, pool, nullptr);
        }
    };
    VkDescriptorSetLayout emptySetLayout(const Context& context);
    VkDescriptorSetLayout workgroupSetLayout(const Context& context);
    std::shared_ptr<WorkgroupMemoryBuffer> workgroupMemoryFor(const Context& context, std::uint64_t neededBytes, std::string& reason);
    static std::vector<std::uint64_t> pipelineKey(const Context& context, const Resolve::ResolvedDraw& dispatch);
    static std::filesystem::path computeCachePath(const PipelineJob& job);

    static bool mergesHelpers(const PipelineJob& job) {
        return job.owner != nullptr && job.result != nullptr && HelperMerges::Threads(job.owner->VendorId(), job.owner->DriverVersion()) != 0u && HelperMerges::Separate(job.result->spirv.Words()) && !computeCachePath(job).empty();
    }

    static bool mergedAtOnce(const PipelineJob& job);
    void mergeHelpersOf(PipelineJob job, const std::shared_ptr<ComputePipeline>& target);
    void noteMergeRefused(const MergeRefused& refused);
    static std::string mergeFault(const PipelineJob& job, std::span<const std::byte> cache);
    static std::shared_ptr<ComputePipeline> buildComputePipeline(const PipelineJob& job);

public:
    void Prebuild(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch);

private:

    bool pipelineReady(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::unique_lock<SrwMutex>& lock, std::string& reason);

    struct PipelineCounts {
        std::size_t held = 0;
        std::size_t building = 0;
        std::size_t failed = 0;
        std::uint64_t built = 0;
        std::uint64_t nanoseconds = 0;
        std::uint32_t builders = 0;
        std::uint32_t mostAtOnce = 0;
    };
    PipelineCounts takePipelineCounts();
    std::shared_ptr<ComputePipeline> builtPipeline(const std::vector<std::uint64_t>& key);
    bool queuePipeline(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::vector<std::uint64_t> key, std::string& reason);
    void buildPipelines();
    bool readsUnknownAddresses(const Resolve::ResolvedDraw& operation);

    struct Hand;

    [[nodiscard]] bool chainReadsUnnamed(const Hand& hand) const { return hand.chain->pageTable != VK_NULL_HANDLE && (hand.chain->unnamedReads || hand.chain->unnamedImages); }

    void wakePointed(PageTable& pages, const Resolve::ResolvedDraw& operation);
    [[nodiscard]] static bool copiedIfChanged(const Resolve::ResolvedDraw& operation, const GuestUse& use);
    [[nodiscard]] bool pointedFromLeft(const PageTable& pages, const Resolve::ResolvedDraw& operation);
    bool wakeFor(const Resolve::ResolvedDraw& operation);

    void guardStream(const Resolve::ResolvedDraw& operation) {
        static_cast<void>(wakeFor(operation));
    }

    struct StageOverride {
        std::shared_ptr<const Tables::Mirror> tableMap;
        bool hasWords = false;
        decltype(Resolve::StageProgram::words) words;
        std::vector<std::uint32_t> slots;
    };

    class StageOverrideScope {
    public:
        StageOverrideScope(DrawRecorder& recorder, std::size_t stages) : recorder(recorder), stages(stages) {
            if (recorder.stageOverridesScratch.size() < stages) recorder.stageOverridesScratch.resize(stages);
            clear();
            recorder.hasStageOverrides = true;
        }
        ~StageOverrideScope() {
            recorder.hasStageOverrides = false;
            clear();
        }
        StageOverrideScope(const StageOverrideScope&) = delete;
        StageOverrideScope& operator=(const StageOverrideScope&) = delete;

    private:
        void clear() {
            for (std::size_t index = 0; index < stages; ++index) {
                recorder.stageOverridesScratch[index].tableMap.reset();
                recorder.stageOverridesScratch[index].hasWords = false;
            }
        }

        DrawRecorder& recorder;
        std::size_t stages;
    };
    bool recordDispatch(const Context& context, const Resolve::ResolvedDraw& dispatch, const std::array<std::uint32_t, 3>& groups, std::string& reason);
    static void copyTemplateWordsReuse(ShaderRecompiler::TemplateWords& dst, const ShaderRecompiler::TemplateWords& src);
    bool bindDeferredImages(const Context& context, const Resolve::ResolvedStage& stage, StageOverride& out, std::vector<std::shared_ptr<Graphics::StorageTexture>>& written, std::string& reason, std::uint64_t feedbackDepthAddress = 0, std::uint64_t feedbackStencilAddress = 0, const Resolve::ResolvedDraw* overwriteDispatch = nullptr);

    static bool tableImagesDeferred(const Resolve::ResolvedStage& stage) {
        return stage.tableMap != nullptr && !stage.tableMap->deferred.empty();
    }

    void forgetWaitingElements();

    bool boundByThisOperation(const TableImages& entry) const noexcept {
        return entry.bound != nullptr && std::ranges::any_of(stageOverridesScratch, [&](const StageOverride& held) { return held.tableMap == entry.bound; });
    }

    [[nodiscard]] bool tablesCrowded();
    static bool tableBaseUnreferenced(const TableImages& entry) noexcept;
    struct TableMoment {
        std::uint64_t shared = 0;
        std::uint64_t images = 0;
        std::uint64_t depths = 0;
        std::uint64_t retirements = 0;
        std::uint64_t creations = 0;
        std::uint64_t feedbackDepth = 0;
        std::uint64_t feedbackStencil = 0;
    };
    [[nodiscard]] bool tableUnchanged(const TableImages& entry, const Tables::Mirror& base, const TableMoment& now) const;
    bool bindTableImages(const Context& context, const Resolve::ResolvedStage& stage, std::shared_ptr<const Tables::Mirror>& outTableMap, std::string& reason, std::uint64_t feedbackDepthAddress = 0, std::uint64_t feedbackStencilAddress = 0);
    std::shared_ptr<const std::vector<std::uint32_t>> tableTail(const Tables::Mirror& base, TableImages& entry, std::span<const std::size_t> rebound);
    [[nodiscard]] static bool takenBefore(const Heap::Span& memory, std::uint64_t noted, std::uint64_t pulled);
    void compareTouched(const TableImages& held, std::span<const TouchedElement> touched, std::uint64_t noted, std::uint64_t stamp, std::uint64_t pulled);
    void noteTableStorage(const Context& context, const TableImages& entry, bool alreadyKeptInBatch = false);

    static bool sameRequest(const Heap::SlotRequest& left, const Heap::SlotRequest& right) {
        return left.kind == right.kind && left.flags == right.flags && left.words == right.words;
    }

    void noteStorageWrites(const Context& context, Graphics::Recorder& recorder, std::span<const std::shared_ptr<Graphics::StorageTexture>> written, std::uint64_t program = 0);
    void censusRecord(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, bool read = false);
    bool capturing();
    std::string copyCaptured(const Context& context, Graphics::Recorder& recorder, Images::Surface& record, Images::VulkanSurface& vulkan, const std::string& name);
    void captureRecord(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, bool read);
    void finishCaptureRuns(const Context& context, Graphics::Recorder& recorder, bool all);
    void captureDepthRun(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& next);
    void captureOpEnd(const Context& context, Graphics::Recorder& recorder, const char* kind, const Resolve::ResolvedDraw& draw, std::uint64_t program, const std::array<std::uint32_t, 3>& groups);
    void zeroRecord(const Context& context, Graphics::Recorder& recorder, Images::SurfaceTable& table, Images::Surface& record);
    static void flushPendingSurfaceClear(const Context& context, const std::shared_ptr<Images::Surface>& record);
    void startCleared(const Context& context, Graphics::Recorder& recorder, Images::SurfaceTable& table, Images::Surface& record, bool deferAttachmentClear = false, bool clobberGhosts = true);
    void startOverwritten(const Context& context, Graphics::Recorder& recorder, Images::SurfaceTable& table, Images::Surface& record);
    static void clearRecord(const Context& context, Graphics::Recorder& recorder, Images::VulkanSurface& surface, const VkClearColorValue& value);
    void maybeDumpRecord(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, std::uint32_t writtenLevel = 0);
    void censusDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, std::uint64_t program);
    void maybeDumpDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, std::uint64_t program);
    void maybeDumpUpstream(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Graphics::StorageTexture>& resident, std::uint64_t program, std::uint32_t level);
    void markRecordWritten(Graphics::Recorder& recorder, Images::SurfaceTable& table, Images::Surface& record);
    bool checkDispatchArguments(Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t serial, std::uint64_t completed, VkDeviceAddress source, VkBuffer& buffer, VkDeviceSize& offset, std::uint32_t maxTotal = 0u, bool leadingBarrier = false, bool trailingBarrier = true);
    bool sharesRun(const Resolve::ResolvedDraw& dispatch, bool counts);
    void checkArgumentsAhead(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t serial, std::uint64_t completed, const ArgumentCheck& own);
    bool placeDispatchArguments(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t serial, std::uint64_t completed, VkBuffer& buffer, VkDeviceSize& offset, VkDeviceAddress& device, std::uint32_t maxTotal, bool& cpuChecked, std::string& reason);
    static void startDispatches(const Context& context, VkCommandBuffer commands, VkAccessFlags covered, bool indirect);
    void recordUploads(Graphics::Recorder& recorder);
    static void separateDispatch(const Context& context, VkCommandBuffer commands, VkAccessFlags covered, bool indirect);
    bool recordBound(const Context& context, const Resolve::ResolvedDraw& dispatch, std::span<const Resolve::ResolvedStage> stages, const std::array<std::uint32_t, 3>& groups, std::span<const std::shared_ptr<Graphics::StorageTexture>> written, std::string& reason);
    std::uint32_t fragmentOutputs(std::span<const Graphics::CompiledShader> shaders);
    void prepareDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, const Graphics::DepthTarget& target, std::uint64_t program);
    bool seedFromPredecessors(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record);

    class StartingDepth {
    public:
        StartingDepth(const Images::DepthRecord*& held, const Images::DepthRecord& record) : held(held), before(std::exchange(held, &record)) {}
        ~StartingDepth() { held = before; }
        StartingDepth(const StartingDepth&) = delete;
        StartingDepth& operator=(const StartingDepth&) = delete;

    private:
        const Images::DepthRecord*& held;
        const Images::DepthRecord* before;
    };
    void writeBackStaleForDepth(const Context& context, Images::DepthRecord& record, VkImageAspectFlags aspectMask);
    void retireSurfacesUnderDepthWrite(const Context& context, const Images::DepthRecord& record, VkImageAspectFlags aspectMask);
    static std::array<std::pair<std::uint64_t, std::uint64_t>, 2> planeRangesOf(const Images::DepthRecord& record);

    static void startPlaneContent(const Images::DepthRecord& record) {
        RouteMemory::StartGpuContent(planeRangesOf(record));
    }

    static void takePlaneWrites(Images::DepthRecord& record);
    void startDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, const Graphics::DepthTarget& target, std::uint64_t program);
    VkImageAspectFlags unsavedPlanes(Images::DepthRecord& record, VkImageAspectFlags planes);
    void writeBackDepthRecords(const Context& context, const std::vector<std::shared_ptr<Images::DepthRecord>>& records, std::uint64_t address, std::uint64_t bytes);
    void noteMetadataWritesRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> writes);
    void noteMetadataWrites(const Resolve::ResolvedDraw& work);
    bool noteMetadataPlace(const std::shared_ptr<Images::Surface>& record, std::span<const std::uint32_t, 8> words);
    void applyMetadataClear(const Context& context, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, Images::MetadataAccess access = Images::MetadataAccess::Raw);
    bool writeBackForReaders(const Context& context, const Resolve::ResolvedDraw& work, bool collectWriters = false, bool notesMetadata = true);
    void handOverForWriters(const Context& context, const Resolve::ResolvedDraw& work, bool writersReady = false);
    bool record(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason);
    void restampOwnRecords(const std::vector<std::shared_ptr<Images::Surface>>& records, const std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges);
    void noteDrawWritten(const Context& context, Graphics::Recorder& recorder, const Graphics::State& state, std::span<const Resolve::ResolvedStage> stages, const std::shared_ptr<Images::DepthRecord>& depthRecord, const std::vector<std::shared_ptr<Images::Surface>>& targetRecords, bool sameNotedPass, std::uint64_t serial);

    static constexpr std::uint32_t ChainVertexBuffers = 32;
    static constexpr std::uint32_t ChainNoAsk = 0xffffffffu;
    static constexpr std::size_t ChainWantedScan = 16;
    static constexpr std::uint32_t DispatchReadyTries = 3;
    static constexpr std::uint32_t DispatchReadyPause = 16;

    struct ChainDraw {
        std::array<std::array<std::uint32_t, 8>, 2> offsets{};
        std::array<std::byte, Graphics::PipelinePushConstantBytes> block{};
        std::uint32_t vertexCount = 0;
        std::array<VkBuffer, ChainVertexBuffers> vertexBuffers{};
        std::array<VkDeviceSize, ChainVertexBuffers> vertexOffsets{};
        DrawInput index{};
        VkIndexType indexType = VK_INDEX_TYPE_MAX_ENUM;
        VkBuffer arguments = VK_NULL_HANDLE;
        VkDeviceSize argumentOffset = 0;
        std::size_t argumentCopy = 0;
        std::optional<Graphics::MeshGrid> mesh;
    };

    struct Chain {
        bool open = false;
        bool prepared = false;
        bool bound = false;
        bool expecting = false;
        bool matched = false;
        bool later = false;
        bool noted = false;
        bool fenced = false;
        bool samplesDepth = false;
        bool anyReads = false;
        bool unnamedReads = false;
        bool unnamedImages = false;
        bool picksImages = false;
        bool split = false;
        bool meshWindow = false;
        bool encodes = false;
        bool encoded = false;
        std::shared_ptr<const Resolve::ResolvedDraw> opener;
        std::shared_ptr<Graphics::Pipeline> pipeline;
        std::uint64_t recorder = 0;
        std::uint64_t generation = 0;
        std::uint64_t serial = 0;
        std::uint64_t breaks = 0;
        std::uint64_t creations = 0;
        std::uint64_t retirements = 0;
        std::uint64_t depthGeneration = 0;
        std::uint64_t clearGeneration = 0;
        std::uint64_t removals = 0;
        std::uint64_t detaches = 0;
        std::uint64_t mapRetireEpoch = 0;
        std::uint64_t targetEpoch = 0;
        std::size_t targets = 0;
        const Heap::VulkanHeapDevice* heap = nullptr;
        VkBuffer pageTable = VK_NULL_HANDLE;
        std::array<VkDescriptorSet, 2> sets{};
        std::vector<std::pair<std::uint64_t, std::uint64_t>> writes;
        std::uint64_t writeAllocations = 0;
        std::array<std::array<const Bindings::Binding*, 8>, 2> words{};
        std::array<std::uint32_t, 2> wordCounts{};
        std::vector<std::vector<std::uint32_t>> slots;
        DrawPacks::Layout packed;
        bool packs = false;
        std::vector<std::shared_ptr<const Tables::Mirror>> tables;
        VkShaderStageFlags pushStages = 0;
        std::uint64_t passKey = 0;
        std::uint64_t timedProgram = 0;
        std::optional<Graphics::State> masked;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        std::array<ChainDraw, 2> states;
        std::uint32_t current = 0;

        [[nodiscard]] ChainDraw& Next() { return states[current]; }
        [[nodiscard]] ChainDraw& Last() { return states[current ^ 1u]; }
    };

    struct ChainScope {
        std::uint64_t recorder = 0;
        std::uint64_t generation = 0;
        std::uint64_t serial = 0;
        std::uint64_t submission = 0;
        std::uint64_t breaks = 0;
        std::uint64_t creations = 0;
        std::uint64_t retirements = 0;
        std::uint64_t depthGeneration = 0;
        std::uint64_t removals = 0;
        std::uint64_t detaches = 0;
        std::uint64_t allocations = 0;
        std::size_t targets = 0;
        std::uint32_t queue = 0;
        std::uint32_t step = 0;
        bool operator==(const ChainScope&) const = default;
    };

    struct ChainAsk {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        DrawChain::Level level = DrawChain::Level::Ordered;
        bool held = false;
        bool vertex = false;
        DrawChain::Served at;
    };

    struct ChainWanted {
        std::uint64_t first = 0;
        std::uint64_t bytes = 0;
        DrawChain::Level level = DrawChain::Level::Ordered;
        bool input = false;
        bool small = false;
        bool decode = false;
        bool vertex = false;
        DrawChain::Served at;
    };

    struct VertexRange {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        DrawChain::Served at;
    };

    struct ChainKnown {
        std::uint32_t stage = 0;
        std::uint32_t index = 0;
        std::uint32_t ask = ChainNoAsk;
        bool copies = false;
        bool changed = false;
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t device = 0;
    };

    struct PackPlace {
        std::uint64_t device = 0;
        std::uint32_t ask = ChainNoAsk;
        bool failed = false;
    };

    struct RegisteredWrites {
        std::uint64_t allocations = 0;
        std::uint64_t creations = 0;
        std::uint64_t depths = 0;
        std::uint64_t serial = 0;
        std::uint64_t removals = 0;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;

        [[nodiscard]] bool SameTime(const RegisteredWrites& other) const { return allocations == other.allocations && creations == other.creations && depths == other.depths && serial == other.serial && removals == other.removals; }
    };

    struct PackUse {
        std::uint64_t id = 0;
        std::uint64_t epoch = 0;
        std::uint64_t mapped = 0;
        std::uint32_t mappedDraws = 0;
        std::uint64_t asked = 0;
        std::uint32_t pages = 0;
        std::uint32_t chunks = 0;
        std::uint32_t runs = 0;
        std::uint32_t runDraws = 0;
        bool older = false;
        bool renews = false;
        bool renewedWhole = false;
        std::uint32_t renewed = 0;
        std::uint64_t renewedEpoch = 0;
        bool changed = false;
        bool alone = false;
        bool mixed = false;
        bool failed = false;
        std::array<std::uint64_t, (DrawPacks::Pack::Writes + 63u) / 64u> sentWritten{};
        bool sent = false;
        bool unsendable = false;
        bool besideUnsaved = false;
        bool besideGhosts = false;
        bool besideFeedback = false;
        std::array<std::uint64_t, DrawPacks::Pack::Pages / 64> changedPages{};
        std::array<std::uint64_t, DrawPacks::Pack::Pages / 64> quietRenewPages{};
        std::array<std::uint64_t, DrawPacks::Pack::Pages / 64> dirtyRenewPages{};
        DrawPacks::Pack::ReadBits askedReads{};
        DrawPacks::Pack::ReadBits failedReads{};
        std::array<std::uint64_t, DrawPacks::Pack::Spans / 64> askedSpans{};
        std::array<std::uint64_t, DrawPacks::Pack::Constants / 64> askedConstants{};
        std::array<std::uint64_t, DrawPacks::Pack::Spans / 64> answeredSpans{};
        std::array<std::uint64_t, DrawPacks::Pack::Constants / 64> answeredConstants{};
        std::array<DrawChain::Served, DrawPacks::Pack::Spans> served{};
        std::array<PackPlace, DrawPacks::Pack::Constants> places{};
        static_assert(DrawPacks::Pack::Draws < 64u);
        [[nodiscard]] bool Asked(std::uint32_t draw) const { return (asked >> draw & 1u) != 0u; }
        void NoteAsked(std::uint32_t first, std::uint32_t last) { asked |= (std::uint64_t{2} << last) - (std::uint64_t{1} << first); }
    };

    struct MapChanges {
        std::uint64_t from = 0;
        std::uint64_t to = 0;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    };

    struct SeenBlock {
        std::shared_ptr<const DrawPacks::Pack> pack;
        std::uint32_t runsFrom = 0;
        std::uint32_t runsTo = 0;
        std::uint32_t pagesFrom = 0;
        std::uint32_t pagesTo = 0;
    };

    struct ChainPrepEntry;

    struct Hand {
        explicit Hand(bool allocateChains = true) {
            if (allocateChains) {
                chains.resize(DrawChain::MaxHeld);
                chain = chains.data();
            }
        }
        Hand(const Hand&) = delete;
        Hand& operator=(const Hand&) = delete;

        static constexpr std::size_t ChainShapeSlots = 512;
        struct ChainShapeSlot {
            std::uint64_t shape = 0;
            std::uint32_t stamp = 0;
            std::uint16_t slot = 0;
        };

        std::vector<Chain> chains;
        std::array<std::uint64_t, DrawChain::MaxHeld> chainShapes{};
        std::array<std::uint64_t, DrawChain::MaxHeld / 64u> chainOpenMask{};
        std::array<ChainShapeSlot, ChainShapeSlots> chainShapeIndex{};
        std::uint32_t chainShapeStamp = 1;
        std::uint32_t chainShapeInserted = 0;
        std::array<std::uint32_t, DrawChain::MaxHeld> chainLastUsed{};
        std::uint32_t chainUseClock = 0;
        const ChainPrepEntry* directPrep = nullptr;
        const Resolve::ResolvedDraw* directPrepDraw = nullptr;
        std::size_t chainsUsed = 0;
        Chain* chain = nullptr;
        std::size_t chainNext = 0;
        ChainScope chainScope;
        DrawChain::CheckedRanges chainRanges;
        std::uint64_t chainRangesEpoch = 1;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> chainOwed;
        std::vector<SeenBlock> seenBlocks;
        std::array<PackUse, 4> packUses;
        PackUse* packUse = packUses.data();
        std::size_t packUseNext = 0;
        ChainDraw packNext;
        std::vector<std::uint32_t> packSpans;
        std::vector<std::uint32_t> packConstants;
        std::vector<ChainAsk> packAsks;
        std::vector<ChainWanted> packWanted;
        std::vector<ChainAsk> chainAsks;
        std::vector<ChainWanted> chainWanted;
        std::vector<VertexRange> chainVertices;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> chainReads;
        DrawChain::PageIndex chainWantedPages;
        std::vector<ChainKnown> chainKnown;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> chainPairs;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> chainSpans;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> chainWrites;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> chainImages;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> directTargets;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> directWrites;
        bool directSamplesDepth = false;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> chainInputCopies;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> chainExact;
        const Resolve::ResolvedDraw* chainReader = nullptr;
        const Resolve::ResolvedDraw* packReader = nullptr;
        std::span<const RunDraw> packRun;
        std::vector<std::uint32_t> packCopies;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> blockDecodes;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> blockChanged;
        std::vector<std::vector<std::uint32_t>> directSlots;
        DrawChain::CopiedRanges chainCopies;
        bool chainReusesCopies = false;
        bool computes = false;
    };
    Hand main{true};
    bool encoding = false;
    std::vector<EncodedDraws::Place> encodedPlaces;
    std::vector<EncodedDraws::Input> encodedInputs;
    std::vector<EncodedDraws::Place> encodedWritten;

    struct ComputeSetup {
        Chain chain;
        std::shared_ptr<ComputePipeline> pipeline;
        VkPipeline named = VK_NULL_HANDLE;
        std::uint64_t setSerial = 0;
        std::uint64_t keptSerial = 0;
        std::uint32_t vain = 0;
        std::uint32_t waits = 0;
        std::uint32_t pushWriteCount = 0;
        std::array<std::uint8_t, 8> pushBindingKind{};
        std::array<std::uint32_t, 8> pushDstBinding{};
        bool hasPageTable = false;
        bool hasFault = false;
        bool usable = false;
    };

    struct ComputeCounts {
        std::uint64_t recorded = 0;
        std::uint64_t joined = 0;
        std::uint64_t started = 0;
        std::uint64_t stored = 0;
        std::uint64_t opened = 0;
        std::uint64_t scopes = 0;
        std::uint64_t readied = 0;
        std::uint64_t readiedInVain = 0;
        std::uint64_t compared = 0;
        std::uint64_t differed = 0;
        std::uint64_t nanoseconds = 0;
        std::uint64_t missedNanoseconds = 0;
        DrawChain::MissCounts misses{};
        DrawChain::MissCounts missCosts{};
    };

    struct ComputeExpected {
        const Resolve::ResolvedDraw* dispatch = nullptr;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        std::array<std::byte, Graphics::ComputePushConstantBytes> block{};
        std::vector<std::vector<std::byte>> words;
        VkBuffer arguments = VK_NULL_HANDLE;
        VkDeviceSize argumentOffset = 0;
    };

    Hand compute{false};
    struct ComputePlace {
        std::uint64_t shape = 0;
        bool usable = false;
        std::unique_ptr<ComputeSetup> setup;
    };

    static constexpr std::size_t ComputeSetupSets = 512;
    static constexpr std::size_t ComputeSetupWays = 4;
    std::array<std::array<ComputePlace, ComputeSetupWays>, ComputeSetupSets> computeSetups;
    std::array<std::uint8_t, ComputeSetupSets> computeSetupNext{};

    struct BatchPipelineEntry {
        std::uint64_t hash = 0;
        std::uint64_t serial = 0;
        std::uint64_t keptSerial = 0;
        std::shared_ptr<Graphics::Pipeline> pipeline;
    };
    static constexpr std::size_t BatchPipelineSlots = 64;
    std::array<BatchPipelineEntry, BatchPipelineSlots> batchPipelines{};

    struct KeptOwnerEntry {
        const void* ptr = nullptr;
        std::uint64_t serial = 0;
    };
    static constexpr std::size_t KeptOwnerSlots = 64;
    std::array<KeptOwnerEntry, KeptOwnerSlots> keptOwners{};
    std::uint64_t keptMirrorTableSerial = 0;
    VkBuffer keptMirrorTableHandle = VK_NULL_HANDLE;

    struct StaticSetMemo {
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        VkBuffer ringHandle = VK_NULL_HANDLE;
        VkBuffer pageTable = VK_NULL_HANDLE;
        VkBuffer fault = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };

    struct ChainPrepEntry {
        std::uint64_t pipelineHash = 0;
        std::uint64_t drawShape = 0;
        std::uint64_t alignment = 0;
        std::uint32_t stageCount = 0;
        std::uint32_t bindingCount = 0;
        std::array<const void*, 4> stageResults{};
        bool split = false;
        bool meshStage = false;
        bool valid = false;
        bool meshWindow = false;
        bool wordsOk = false;
        bool packsOk = false;
        bool precheckStagesOk = false;
        std::array<bool, 2> hasPageTable{};
        std::array<bool, 2> hasFault{};
        std::array<bool, 2> hasTableMap{};
        std::array<StaticSetMemo, 2> setMemos{};
        VkShaderStageFlags pushStages = 0;
        std::uint64_t timedProgram = 0;
        std::uint32_t fragOutputs = 0;
        std::array<std::uint32_t, 2> wordCounts{};
        std::array<std::array<std::uint16_t, 8>, 2> wordIdx{};
        DrawPacks::Layout packed;
    };
    static constexpr std::size_t ChainPrepSets = 512;
    static constexpr std::size_t ChainPrepWays = 2;
    std::array<std::array<ChainPrepEntry, ChainPrepWays>, ChainPrepSets> chainPrepCache;
    std::array<std::uint8_t, ChainPrepSets> chainPrepNext{};
    ComputeCounts computeCounts;
    ComputeCounts computeCountsBefore;
    ComputeExpected computeExpected;
    std::uint32_t computeCompareTurn = 0;
    std::uint32_t computeDifferences = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> computeWrites;
    std::vector<std::pair<std::shared_ptr<Images::DepthRecord>, VkImageAspectFlags>> computeDepthWrites;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> computeImageWrites;
    std::vector<std::shared_ptr<Images::Surface>> computeStored;
    static bool chainAllowed();

    [[nodiscard]] static std::uint32_t passStepOf(const Resolve::ResolvedDraw& draw) {
        return draw.operation.queue == 0u ? draw.operation.barrierEpoch : 0u;
    }

    static constexpr std::uint32_t OrderedStep = ~std::uint32_t{0};

    struct PassDepth {
        std::shared_ptr<Images::DepthRecord> record;
        std::uint32_t read = 0;
        std::uint32_t written = 0;
    };

    [[nodiscard]] bool depthClash(std::uint32_t step, bool reads, bool writes) const {
        const auto isEarlier = [&](std::uint32_t first) { return first != 0u && first != step; };
        return (reads && isEarlier(passDepth.written)) || (writes && isEarlier(passDepth.read));
    }

    void noteDepthUse(std::uint32_t step, bool reads, bool writes) {
        const auto first = step == 0u ? OrderedStep : step;
        if (reads && passDepth.read == 0u) passDepth.read = first;
        if (writes && passDepth.written == 0u) passDepth.written = first;
    }

    [[nodiscard]] bool shareDepth(std::uint32_t step, bool reads, bool writes) {
        if (passDepth.record == nullptr) return true;
        if (depthClash(step, reads, writes)) return false;
        noteDepthUse(step, reads, writes);
        return true;
    }

    [[nodiscard]] bool readsPassTargets(std::span<const std::pair<std::uint64_t, std::uint64_t>> reads, std::uint32_t step) const;

    void pauseChains() const { drawChainOpen().store(passBase.open, std::memory_order_release); }

    void registerWrites(std::uint64_t serial, std::span<const std::pair<std::uint64_t, std::uint64_t>> writes);
    [[nodiscard]] bool isRegisteredWrite(const std::pair<std::uint64_t, std::uint64_t>& range, std::uint64_t serial) const;
    [[nodiscard]] bool registerBufferWrites(const Context& context, const Resolve::ResolvedDraw& draw, std::uint64_t serial, std::span<const std::pair<std::uint64_t, std::uint64_t>> writes, bool allowsUpload);
    void dropChains();
    [[nodiscard]] bool apartFromImages(Graphics::GuestRangeList writes);
    [[nodiscard]] static bool overlapsAny(std::uint64_t begin, std::uint64_t end, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    [[nodiscard]] static bool notesReachSetup(const Resolve::ResolvedDraw& draw, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    [[nodiscard]] bool notesSpareSetups(std::uint64_t since);
    void takeNotes(std::uint64_t since);
    void dropBase();
    [[nodiscard]] bool standOnBase(Hand& hand, Graphics::Recorder& recorder);

    void leaveBase(Hand& hand) const {
        if (hand.chain == &passBase) hand.chain = &hand.chains.front();
    }

    void closeNotedSetups();
    void keepChains(Graphics::Recorder& recorder);

    [[nodiscard]] bool inOpenPass(const Chain& held, Graphics::Recorder& recorder) const {
        return held.recorder == recorder.Id() && held.generation == recorder.RenderPassGeneration() && held.serial == recorder.OpenBatchSerial() && held.breaks == drawChainBreaks().load(std::memory_order_acquire);
    }

    [[nodiscard]] DrawChain::Miss sameChain(const Resolve::ResolvedDraw& opener, const Resolve::ResolvedDraw& draw);
    static void setChainOpen(Hand& hand, std::size_t slot, bool open);
    static void setChainOpen(Hand& hand, Chain* chain, bool open);
    static void clearChainShapeIndex(Hand& hand);
    static void insertChainShape(Hand& hand, std::uint64_t shape, std::size_t slot);
    static void rebuildChainShapeIndex(Hand& hand);
    [[nodiscard]] static std::size_t pickChainSlot(const Hand& hand, std::size_t limit, const Chain* keep);
    void takeChainSlot(const Resolve::ResolvedDraw& draw, Graphics::Recorder& recorder);
    DrawChain::Miss findChain(Hand& hand, const Resolve::ResolvedDraw& draw);
    DrawChain::Refusal chainRefusal(const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, const Graphics::Recorder& recorder, const std::shared_ptr<Graphics::Pipeline>& pipeline, const std::shared_ptr<Images::DepthRecord>& depthRecord, bool forced, bool anyWrites, bool knownWrites);

    struct ChainStart {
        const std::array<VkDescriptorSet, 2>& sets;
        const std::shared_ptr<Graphics::Pipeline>& pipeline;
        const std::shared_ptr<Images::DepthRecord>& depthRecord;
        VkBuffer pageTable = VK_NULL_HANDLE;
        VkShaderStageFlags pushStages = 0;
        std::uint64_t passKey = 0;
        std::uint64_t timedProgram = 0;
        bool split = false;
        bool fenced = false;
        bool forced = false;
        bool anyReads = false;
        bool anyWrites = false;
        bool knownWrites = false;
        bool sparesSetups = false;
        bool samplesDepth = false;
    };
    void rememberBase(Graphics::Recorder& recorder, const ChainStart& start);
    enum class PassWish : std::uint8_t { None, Closed, Targets, Ordered, Foreign };
    [[nodiscard]] static bool readySolves(DrawChain::Miss miss) {
        using DrawChain::Miss;
        return miss == Miss::ImageNotReady || miss == Miss::Records || miss == Miss::Ghosts || miss == Miss::Uploads || miss == Miss::Work || miss == Miss::Known || miss == Miss::UnnamedReads;
    }
    [[nodiscard]] bool readyDispatch(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, ComputeSetup* setup);
    [[nodiscard]] static bool passSolves(DrawChain::Miss miss) { return miss == DrawChain::Miss::NotOpen || miss == DrawChain::Miss::Broken || miss == DrawChain::Miss::Pass || miss == DrawChain::Miss::Targets || miss == DrawChain::Miss::State || miss == DrawChain::Miss::Feedback || miss == DrawChain::Miss::Submission || miss == DrawChain::Miss::Surfaces || miss == DrawChain::Miss::Depths || miss == DrawChain::Miss::Clears || miss == DrawChain::Miss::Residency || miss == DrawChain::Miss::Written || readySolves(miss); }
    [[nodiscard]] PassStartMiss passFits(const Resolve::ResolvedDraw& draw);
    [[nodiscard]] bool refusesStart(PassStartMiss why);
    [[nodiscard]] PassWish passWish(const Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw) const;
    [[nodiscard]] bool targetsTouched(const Graphics::Recorder& recorder, const Graphics::State& state, const std::shared_ptr<Images::DepthRecord>& depthRecord);
    [[nodiscard]] bool startPass(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const Pm4::DrawParameters& parameters, DrawChain::Miss miss);
    [[nodiscard]] bool suitsOpenPass(const Context& context, const Graphics::Recorder& recorder, const Graphics::State& state);
    [[nodiscard]] bool opensBase(Graphics::Recorder& recorder, const std::shared_ptr<const Resolve::ResolvedDraw>& offer);
    [[nodiscard]] bool bindsImagesAhead(const Context& context, const Resolve::ResolvedDraw& draw);
    [[nodiscard]] bool bindsTablesAhead(const Context& context, const Resolve::ResolvedDraw& draw);
    void flushGhostsUnderInputs(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
    static void orderPass(const Context& context, VkCommandBuffer commands);
    [[nodiscard]] bool settleTargets(VkCommandBuffer commands, const Graphics::Pipeline& pipeline, const Graphics::State& state, std::span<const std::shared_ptr<Images::Surface>> targetRecords, const std::shared_ptr<Images::DepthRecord>& depthRecord, const std::array<VkImageLayout, 8>& colorLayouts, VkImageLayout depthLayout, Graphics::Pipeline::BeginOps& beginOps);
    void openChain(const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, Graphics::Recorder& recorder, const ChainStart& start);
    bool prepareChain(Hand& hand, const Context& context);
    ChainPrepEntry* findChainPrep(const Resolve::ResolvedDraw& draw);
    DrawChain::Miss chainCurrent(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw, DrawChain::Miss& shape);
    [[nodiscard]] std::size_t sampledPlace(const SampledMemoKey& key) const { return static_cast<std::size_t>((SampledMemoHash{}(key) * 11400714819323198485ull) >> 48u) & (sampledFast.size() - 1u); }
    [[nodiscard]] SampledMemo* sampledMemoFor(const Heap::DeferredImage& deferred, std::size_t slot);
    void seekImages(const Resolve::ResolvedDraw& draw);
    void seekMemos(const Resolve::ResolvedDraw& draw);
    void forgetSampled() {
        sampledMemos.clear();
        for (auto& fast : sampledFast) fast.memo = nullptr;
    }
    [[nodiscard]] bool metadataPlaceOpen(const Images::Surface& record, std::span<const std::uint32_t, 8> words) const;
    void keepArray(Graphics::Recorder& recorder, SampledMemo& memo, const std::shared_ptr<Images::DepthArray>& array);
    void rememberArray(const SampledMemoKey& key, std::size_t fast, const std::shared_ptr<Images::DepthArray>& array, std::uint32_t slot, std::uint64_t depths);
    struct DirectImageFrame {
        std::uint64_t latest = 0;
        std::uint64_t shared = 0;
        std::uint64_t depths = 0;
        std::uint64_t frame = 0;
        std::uint64_t serial = 0;
        bool anyMetaPending = false;
    };
    [[nodiscard]] bool directArray(Graphics::Recorder& recorder, SampledMemo& memo, std::uint64_t depths);
    [[nodiscard]] bool directDepth(Graphics::Recorder& recorder, SampledMemo& memo, const DirectImageFrame& frame);
    [[nodiscard]] bool recordReady(const std::shared_ptr<Images::Surface>& record, SampledMemo& memo, std::span<const std::uint32_t, 8> words, bool anyMetaPending) const;
    [[nodiscard]] bool recordCurrent(Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, SampledMemo& memo, const DirectImageFrame& frame);
    [[nodiscard]] bool directColor(Graphics::Recorder& recorder, Images::SurfaceTable& table, SampledMemo& memo, std::span<const std::uint32_t, 8> words, const DirectImageFrame& frame);
    [[nodiscard]] SampledMemo* storageMemoFor(const Heap::DeferredImage& deferred);
    [[nodiscard]] bool directStorage(Graphics::Recorder& recorder, Images::SurfaceTable& table, const Heap::DeferredImage& deferred, std::uint32_t& slot, const DirectImageFrame& frame);
    [[nodiscard]] DrawChain::Miss directImages(Hand& hand, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, bool sought = false);

    [[nodiscard]] static bool readsDepth(const Images::DepthRecord& record, const std::pair<std::uint64_t, std::uint64_t>& read) {
        return std::ranges::any_of(planeRangesOf(record), [&](const auto& plane) { return plane.first != 0u && plane.second != 0u && read.first < plane.first + plane.second && plane.first < read.second; });
    }

    [[nodiscard]] static VkImageLayout depthLayoutFor(const Images::DepthRecord& record, bool sampled, bool writable);
    [[nodiscard]] bool directDepthFits(Hand& hand, const Resolve::ResolvedDraw& draw);
    [[nodiscard]] DrawChain::Miss readyGpuImages(const Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw);
    [[nodiscard]] DrawChain::Miss directUses(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw);
    [[nodiscard]] DrawChain::Miss directPlace(const Hand& hand, const Resolve::ResolvedDraw& draw, const Chain*& base) const;
    [[nodiscard]] static std::pair<std::uint64_t, std::uint64_t> depthFeedbackOf(const Context& context, const Resolve::ResolvedDraw& draw);
    [[nodiscard]] bool depthWaitsForSampling(const Images::DepthRecord* keep) const;
    [[nodiscard]] bool colorWaitsForSampling(std::span<const std::shared_ptr<Images::Surface>> targets) const;
    [[nodiscard]] DrawChain::Miss directTables(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw);
    [[nodiscard]] bool directSet(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw, std::uint32_t set, VkDescriptorSetLayout layout, VkBuffer& pageTable, VkBuffer& fault, VkDescriptorSet& target);
    DrawChain::Miss openDirect(Hand& hand, const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const Pm4::DrawParameters& parameters, DrawChain::Miss shape);
    void closeDirect(Hand& hand, Chain* base);
    [[nodiscard]] static bool queuedStoresTouch(const Graphics::Recorder& recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    DrawChain::Miss verifyDirect(Hand& hand, Graphics::Recorder& recorder);

    static bool argumentsReadable(const Graphics::Recorder& recorder, const Pm4::DrawParameters::IndirectDraw& args, std::size_t bytes) {
        return !args.countIndirect && !Graphics::Recorder::SnapshotWriteOverlaps(args.arguments, bytes) && recorder.PendingLeaseSerial(args.arguments, bytes) == 0u && !gpuPending(args.arguments, bytes) && MemoryCore::Get().Pages().GpuOwnedIn(args.arguments, bytes).empty() && GuestMemory::Accessible(reinterpret_cast<const std::byte*>(args.arguments), bytes, false);
    }

    std::optional<std::uint64_t> snapshotArguments(const Pm4::DrawParameters::IndirectDraw& args, std::size_t bytes, std::uint64_t serial, std::uint64_t completed);
    void noteUnnamedReads(Chain& held, std::span<const Resolve::ResolvedStage> stages);
    DrawChain::Miss verifyUnnamed(Hand& hand, Graphics::Recorder& recorder);
    void keepOwnerOnce(Graphics::Recorder& recorder, std::uint64_t serial, const std::shared_ptr<const void>& owner);
    void keepDirect(Hand& hand, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw);

    void wakeChained(const Hand& hand, const Resolve::ResolvedDraw& draw) {
        if (chainReadsUnnamed(hand) && MemoryCore::Get().Pages().AnyUnseen()) static_cast<void>(wakeFor(draw));
    }

    void clearChainRanges(Hand& hand);
    void openChainRanges(Hand& hand, const Resolve::ResolvedDraw& draw, const Graphics::Recorder& recorder);
    std::uint32_t askChain(Hand& hand, std::uint64_t address, std::uint64_t bytes, DrawChain::Level level, bool input = false, bool decode = false, bool vertex = false);
    [[nodiscard]] static bool findVertices(const Hand& hand, std::uint64_t address, std::uint64_t bytes, DrawChain::Served& at);
    [[nodiscard]] static bool findServed(const Hand& hand, const ChainAsk& ask, DrawChain::Served& at);
    static bool chainClean(std::uint64_t address, std::uint64_t bytes, bool reads = true);

    static bool constantClean(std::uint64_t address, std::uint64_t bytes) { return chainClean(address, bytes, false); }

    DrawChain::Miss findArguments(Hand& hand, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
    DrawChain::Miss placeArguments(Hand& hand, const Context& context, const Pm4::DrawParameters& parameters, std::uint64_t completed);
    [[nodiscard]] bool copiesChangedInput(const Hand& hand, const Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] std::optional<DrawChain::Served> copyChangedInput(Hand& hand, std::uint64_t address, std::uint64_t bytes, std::uint64_t completed);
    void askInput(Hand& hand, const Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes, bool vertex);
    DrawChain::Miss copyChangedInputs(Hand& hand, std::uint64_t completed);
    DrawChain::Miss askChainInputs(Hand& hand, const Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
    DrawChain::Miss askChainKnown(Hand& hand, const Resolve::ResolvedDraw& draw);
    DrawChain::Miss consumeChain(Hand& hand, Graphics::Recorder& recorder);
    [[nodiscard]] static bool readsUnsaved(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans);
    void collectExactReads(Hand& hand) const;
    [[nodiscard]] bool readsBesideUnsaved(Hand& hand);
    [[nodiscard]] bool readsBesideGhosts(Hand& hand) const;
    [[nodiscard]] bool readsBesideFeedback(Hand& hand) const;
    DrawChain::Miss verifyChain(Hand& hand, const Context& context, Graphics::Recorder& recorder);
    void putChainKnown(const Hand& hand, const Resolve::ResolvedDraw& draw, std::uint32_t stage, std::span<std::byte> bytes) const;
    std::uint64_t copyChainKnown(Hand& hand, const Context& context, const ChainKnown& known, std::uint64_t completed);
    DrawChain::Miss mapChainKnown(Hand& hand, const Graphics::Recorder& recorder, ChainKnown& known);

    struct WordBlock {
        std::span<const std::uint32_t> words;
        std::size_t slotOffset = 0;
        std::size_t slotEnd = 0;
        std::size_t bytes = 0;
        bool known = false;
    };
    [[nodiscard]] WordBlock wordBlockOf(const Hand& hand, const Resolve::ResolvedDraw& draw, const Bindings::Binding& binding) const;
    [[nodiscard]] bool placeTessellationLevels(const Graphics::State& state, std::span<const Resolve::ResolvedStage> stages, std::span<std::byte> block);
    [[nodiscard]] bool placeChainMesh(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
    DrawChain::Miss buildChain(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::uint64_t completed);
    static bool takePackBit(std::span<std::uint64_t> bits, std::uint32_t index);
    static bool packPageCurrent(const Graphics::Recorder& recorder, const DrawPacks::Span& page, std::uint64_t stamp, bool checkPendingWrites = true, bool checkEvents = true);
    void renewPack(Hand& hand, const DrawPacks::Pack& pack, std::uint32_t end, std::uint64_t renewFloor, bool eventsChanged);

    [[nodiscard]] std::uint32_t packKnownEnd(const Hand& hand, const DrawPacks::Draw& entry) const { return hand.packUse->changed ? entry.knownEnd : entry.copiedBegin; }

    [[nodiscard]] bool packCopyHolds(const Hand& hand, const DrawPacks::Pack& pack, const DrawPacks::Constant& constant) const;
    void askPackConstant(Hand& hand, const DrawPacks::Constant& constant, PackPlace& place);
    void verifyPackPart(Hand& hand, const Context& context, Graphics::Recorder& recorder, std::size_t begin, std::size_t end);
    void askPack(Hand& hand, const Context& context, Graphics::Recorder& recorder, const PackedDraw& source);
    MapChanges mapChanges;
    [[nodiscard]] bool packStillMapped(const DrawPacks::Pack& pack, PackUse& use, std::uint32_t index, std::uint64_t allocations);
    struct BlockSeen {
        std::array<std::uint64_t, DrawPacks::Pack::Spans / 64> spans;
        std::array<std::uint64_t, DrawPacks::Pack::Constants / 64> constants;
    };
    [[nodiscard]] bool holdsGpuResults(const Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] std::optional<DrawPacks::BlockStop> listBlock(Hand& hand, const Graphics::Recorder& recorder, std::span<const DrawPacks::Run> runs);
    [[nodiscard]] std::optional<DrawPacks::BlockStop> placeBlockMemory(Hand& hand, const Context& context, const Graphics::Recorder& recorder, const DrawPacks::Pack& pack, std::uint32_t index, std::uint32_t last, BlockSeen& seen);
    [[nodiscard]] bool collectBlockExactReads(Hand& hand, const DrawPacks::Pack& pack, std::uint32_t fromDraw, std::uint32_t sourceIndex, std::uint32_t last, bool includeDecodeReads) const;
    [[nodiscard]] std::optional<DrawPacks::BlockStop> holdBlock(Hand& hand, const Graphics::Recorder& recorder, const DrawPacks::Pack& pack, std::uint32_t fromDraw, std::uint32_t sourceIndex, std::uint32_t last, std::span<const DrawPacks::GuestRange> ranges, std::span<const DrawPacks::GuestRange> reads, bool commit = true);
    [[nodiscard]] static bool holdsPackBit(std::span<const std::uint64_t> bits, std::uint32_t index) { return (bits[index / 64u] >> (index % 64u) & 1u) != 0u; }
    static void setPackBits(std::span<std::uint64_t> bits, std::uint32_t first, std::uint32_t end);
    [[nodiscard]] static bool answersSpan(const PackUse& use, const DrawPacks::Pack& pack, std::uint32_t span) { return holdsPackBit(use.answeredSpans, span) && pack.served[span].handle != 0u; }
    [[nodiscard]] static bool answersConstant(const PackUse& use, const DrawPacks::Pack& pack, std::uint32_t constant) { return holdsPackBit(use.answeredConstants, constant) && pack.places[constant] != 0u; }
    [[nodiscard]] static DrawChain::Served packSpanAt(const PackUse& use, const DrawPacks::Pack& pack, std::uint32_t span) {
        if (answersSpan(use, pack, span)) return pack.served[span];
        return holdsPackBit(use.askedSpans, span) ? use.served[span] : DrawChain::Served{};
    }
    struct AnsweredRange {
        std::uint32_t last = 0;
        bool staleSettled = false;
    };
    [[nodiscard]] std::optional<AnsweredRange> answeredThrough(const Hand& hand, const DrawPacks::Pack& pack, std::uint32_t index, std::uint32_t last);
    [[nodiscard]] static DrawChain::Served mirrorPlaceOf(const Context& context, std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] std::optional<DrawPacks::BlockStop> askRun(Hand& hand, const Graphics::Recorder& recorder, const DrawPacks::Run& run);
    void takeChangedRuns(Hand& hand);
    [[nodiscard]] std::optional<DrawPacks::BlockStop> placeInputs(Hand& hand, const Context& context, const Graphics::Recorder& recorder, const DrawPacks::Pack& pack, std::uint32_t first, std::uint32_t end, std::span<std::uint64_t> asked);
    [[nodiscard]] bool placeConstants(Hand& hand, const Context& context, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry, std::span<std::uint64_t> asked);
    void noteInputCopies(Hand& hand, const DrawPacks::Pack& pack, Graphics::Recorder& recorder, bool flushReads = true);
    [[nodiscard]] std::optional<DrawPacks::BlockStop> askOpen(Hand& hand, const Context& context, const Graphics::Recorder& recorder, const PackedDraw& source, std::uint32_t last, BlockSeen* seen, bool staleSettled);
    [[nodiscard]] bool askAnswered(Hand& hand, const Context& context, Graphics::Recorder& recorder, const PackedDraw& source, std::uint32_t& last, std::uint32_t pagesFrom, bool staleSettled);
    void seeBlock(Hand& hand, const PackedDraw& source, const SeenBlock& block);
    static void settleSeen(Hand& hand);
    [[nodiscard]] bool askBlock(Hand& hand, const Context& context, Graphics::Recorder& recorder, const DrawPacks::Pack& pack, std::uint32_t index, std::uint32_t last);
    bool packFails(Hand& hand, const DrawPacks::Pack& pack, std::uint32_t index);
    const DrawPacks::Draw* packedDraw(Hand& hand, const Context& context, Graphics::Recorder& recorder, const PackedDraw& source);
    std::uint64_t placePackConstant(Hand& hand, const Context& context, const DrawPacks::Constant& constant, PackPlace& place, std::uint64_t completed);
    [[nodiscard]] bool notePackWrites(Hand& hand, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry);
    DrawChain::Miss buildPacked(Hand& hand, const Context& context, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry, const Pm4::DrawParameters& parameters, ChainDraw& next, std::uint64_t completed);
    [[nodiscard]] std::string packUncovered(const Hand& hand, const DrawPacks::Pack& pack, std::uint32_t index) const;
    std::string packDifference(Hand& hand, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry, const ChainDraw& mine, const ChainDraw& usual);
    void comparePacked(Hand& hand, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, const PackedDraw& source, std::string difference);
    void bindChainSet(Hand& hand, PFN_vkCmdBindDescriptorSets bind, VkCommandBuffer commands, std::uint32_t first, VkDescriptorSet set, std::span<const std::uint32_t> offsets);
    void emitChain(Hand& hand, const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
    void keepOwners(const Hand& hand, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw);
    void settleTargetMemo();
    static void followPlan(const Resolve::ResolvedDraw& draw);
    [[nodiscard]] static bool encodesDraws();
    void sendPlaces(Hand& hand, const Context& context, const PackedDraw& source, std::uint32_t last);
    [[nodiscard]] bool ensureEncodedWritten(Hand& hand, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry);
    [[nodiscard]] std::uint32_t encodedDraws(Hand& hand, const Graphics::Recorder& recorder, std::span<const RunDraw> rest, bool& crossedMarker);
    [[nodiscard]] std::optional<EncodedDraws::Block> placeBlock(Hand& hand, const RunDraw& first, std::uint32_t count, std::uint64_t completed);
    [[nodiscard]] bool sendExpected(Hand& hand, const Context& context, std::span<const RunDraw> draws, std::uint64_t completed);
    void sendSetup(const Hand& hand);
    void sendBlock(Hand& hand, const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::span<const RunDraw> draws, EncodedDraws::Block block);

    struct Follow {
        VkCommandBuffer commands = VK_NULL_HANDLE;
        const Graphics::State* state = nullptr;
        std::uint64_t notes = 0;
        std::uint64_t recorder = 0;
        std::uint64_t generation = 0;
        std::uint64_t serial = 0;
        std::uint32_t step = 0;
        std::uint32_t repeats = 0;
        std::uint32_t allowed = 0;
        std::uint32_t written = 0;
        bool fenced = false;
        bool anyReads = false;
        bool emitted = false;
        bool placesStages = false;
        std::uint32_t taken = 1;
        RunEnd end = RunEnd::Items;
        DrawChain::Miss miss = DrawChain::Miss::None;
        std::array<const Resolve::ResolvedDraw*, 4> writers{};
        const Resolve::ResolvedDraw* last = nullptr;
    };
    static bool endsRun(Follow& follow, RunEnd why, DrawChain::Miss miss = DrawChain::Miss::None);
    static bool followsRuns();
    [[nodiscard]] static std::uint32_t depthWritesOf(const Graphics::State& state);
    [[nodiscard]] bool comparesNext();
    [[nodiscard]] bool continueFollowed(Hand& hand, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, Follow& follow);
    [[nodiscard]] bool openInRun(Hand& hand, const Context& context, const RunDraw& item, DrawChain::Miss shape);
    [[nodiscard]] bool followDraw(Hand& hand, const Context& context, Graphics::Recorder& recorder, std::span<const RunDraw> rest, Follow& follow);
    [[nodiscard]] bool followOnSetup(Hand& hand, const Context& context, Graphics::Recorder& recorder, std::span<const RunDraw> rest, bool opens, bool otherState, Follow& follow);
    void endRun(const Context& context, Graphics::Recorder& recorder, const Follow& follow, const Pm4::DrawParameters& parameters, std::size_t count);
    void passStores(const RunDraw& next, std::size_t index, RunSteps& steps, Follow& follow);
    [[nodiscard]] bool seenInBlocks(const Hand& hand, std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool storePasses(std::uint64_t address, std::uint64_t bytes, std::uint32_t count);
    std::size_t followRun(Hand& hand, const Context& context, std::uint32_t step, std::span<const RunDraw> run, std::size_t ahead, RunSteps& steps, DrawChain::Miss* stopMiss = nullptr, bool* passedStopStores = nullptr);
    void finishChained(Hand& hand, const Context& context, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
    DrawChain::Miss recordChained(Hand& hand, const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const Pm4::DrawParameters& parameters, const PackedDraw& source, bool& emitted, std::span<const RunDraw> run = {});
    DrawChain::Miss askUsual(Hand& hand, const Context& context, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
    DrawChain::Miss recordOnChain(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, const PackedDraw& source, bool direct, bool& emitted, std::span<const RunDraw> run = {});
    static bool shortDispatchAllowed();
    [[nodiscard]] bool prepareCompute(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, ComputeSetup& setup);
    [[nodiscard]] ComputeSetup* computeSetup(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, std::uint64_t shape);
    void openComputeRanges(Hand& hand, const Resolve::ResolvedDraw& dispatch);
    [[nodiscard]] DrawChain::Miss computeApart(const Images::SurfaceTable& table);
    [[nodiscard]] DrawChain::Miss computeImages(Hand& hand, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& dispatch);
    void bindComputeSet(const Hand& hand, PFN_vkCmdBindDescriptorSets bind, VkCommandBuffer commands, VkPipelineLayout layout, std::uint32_t first, VkDescriptorSet set, std::span<const std::uint32_t> offsets);
    DrawChain::Miss recordShortDispatch(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const std::array<std::uint32_t, 3>& groups, const PackedDraw& source, bool& emitted);
    void keepCompute(Graphics::Recorder& recorder, ComputeSetup& setup, const Resolve::ResolvedDraw& dispatch, std::uint64_t serial);
    void noteComputeWrites(const Resolve::ResolvedDraw& dispatch);
    void noteComputeStores(const Context& context, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& dispatch);
    void expectCompute(const Resolve::ResolvedDraw& dispatch, VkPipeline pipeline, const Chain& chain, const ChainDraw& next, VkBuffer arguments, VkDeviceSize argumentOffset);
    void compareCompute(const Resolve::ResolvedDraw& dispatch, std::span<const Resolve::ResolvedStage> stages, VkPipeline pipeline, VkDescriptorSet set, std::span<const std::byte> block, std::span<const std::uint32_t> offsets, VkBuffer arguments, VkDeviceSize argumentOffset);
    static std::string firstDifference(std::span<const std::byte> mine, std::span<const std::byte> usual, const Resolve::ResolvedDraw& dispatch);
    std::string computeLine();
    bool chainBlockSame(const Resolve::ResolvedDraw& draw, std::uint32_t stage, bool known, std::span<const std::byte> mine, std::span<const std::byte> theirs);

    static constexpr std::size_t ChainCompareBytes = 4096;

    struct ChainNormal {
        const Graphics::Pipeline* pipeline = nullptr;
        std::uint64_t passKey = 0;
        bool continued = false;
        const std::array<VkDescriptorSet, 2>& sets;
        const std::array<std::array<std::uint32_t, 8>, 2>& offsets;
        const std::array<std::uint32_t, 2>& counts;
        std::span<const std::byte> block;
        VkShaderStageFlags pushStages = 0;
        std::span<const VkBuffer> vertexBuffers;
        std::span<const VkDeviceSize> vertexOffsets;
        const std::optional<DrawInput>& index;
        VkBuffer arguments = VK_NULL_HANDLE;
        VkDeviceSize argumentOffset = 0;
    };
    std::string chainDifference(const Resolve::ResolvedDraw& draw, const ChainNormal& normal);
    std::string forcedText(const RecordPlans::PassInputs& inputs, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) const;
    void compareChain(const Resolve::ResolvedDraw& draw, const ChainNormal& normal, Graphics::PassBreak broke);
    void noteChainStep(Graphics::Recorder* recorder, const char* step);
    bool recordWithSlots(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, const Pm4::DrawParameters& parameters, std::string& reason);
    void rememberPass(Graphics::Recorder& recorder, bool onPass, std::optional<std::uint64_t> seeded, RecordPlans::PassCheck result, std::uint64_t keyShape, std::uint64_t key, std::uintptr_t pipelineHandle, std::uint64_t framebufferExtent, const std::shared_ptr<Graphics::Framebuffer>& framebuffer);
    [[nodiscard]] bool writtenByCard(const Images::SurfaceKey& key) const;
    std::shared_ptr<Images::Surface> targetRecord(const Context& context, const Graphics::ColorTarget& color, VkImageView& view);
    struct DrawnLinearTarget {
        std::weak_ptr<Images::Surface> record;
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
    };
    std::vector<DrawnLinearTarget> drawnLinearTargets;
    void forgetDrawnTargets();
    void takeTargetWrites(const Context& context, Graphics::Recorder& recorder, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record);

    static bool layered(std::uint32_t dimension) {
        return dimension == static_cast<std::uint32_t>(Graphics::TextureDimension::k2D) || dimension == static_cast<std::uint32_t>(Graphics::TextureDimension::k2DArray) || dimension == static_cast<std::uint32_t>(Graphics::TextureDimension::kCube);
    }

    static std::shared_ptr<Images::Surface> layersOfRecord(std::span<const std::shared_ptr<Images::Surface>> overlapping, const Images::SurfaceKey& key, std::uint32_t& layer);

    using Absorbed = std::vector<std::pair<std::shared_ptr<Images::Surface>, std::uint32_t>>;
    static std::uint64_t shapeHash(const Images::SurfaceKey& key);

    static constexpr std::uint64_t BuriedMark = std::uint64_t{1} << 63u;
    static bool memoryRevives(std::uint64_t address, std::uint64_t bytes, std::uint64_t overwritten);
    void giveUpBuried();
    static std::uint64_t markHandedToWrite(Images::Surface& record);
    void noteOverwrittenShape(const Images::SurfaceKey& key, std::uint64_t serial);
    bool overwrittenShapeKept(const Heap::SlotRequest& request, Images::SurfaceTable* table, Images::SurfaceKey& shape, std::uint64_t& serial, const Images::ImageKey* predecoded = nullptr, bool isNew = false);
    static void followTable(TableImages& held, const TableImages& from, TableReaper::RetiredBatch& retired);

    static void markOverwritten(TableImages& held, std::size_t position, std::uint64_t serial) {
        held.SetOverwritten(position, std::max<std::uint64_t>(serial, 1u));
    }

    bool keepsOverwritten(const Heap::SlotRequest& request, Images::SurfaceTable* table, std::uint64_t& stamp, Images::SurfaceKey& shape);
    static bool layerRunIn(const Images::Surface& record, const Images::SurfaceKey& key, std::uint32_t& first);
    void absorbLayers(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, const Absorbed& absorbed);
    std::uint8_t replacesWrittenShapes(Images::SurfaceTable& table, const std::vector<std::shared_ptr<Images::Surface>>& overlapping, const Images::SurfaceKey& key);

    bool holdsBlockTexels(const Images::SurfaceKey& key) const {
        return !blockTexelPlaces.empty() && blockTexelPlaces.contains({key.address, key.bytes, key.width, key.height});
    }

    bool keepsBlockTexels(const std::vector<std::shared_ptr<Images::Surface>>& overlapping, const Images::SurfaceKey& key);
    std::shared_ptr<Images::Surface> ownedRecord(const Context& context, Images::SurfaceTable& table, const Images::SurfaceKey& key, std::uint32_t* layer = nullptr, Absorbed* absorbed = nullptr, bool* replaced = nullptr, bool deferDrain = false, bool* skippedGpuNewer = nullptr, bool keepOverlapping = false, std::uint64_t* skippedStamp = nullptr, std::optional<Images::StorageShape> blockStorageShape = std::nullopt, bool provenOverwrite = false);
    std::string writeBacksByAskText() const;
    bool overlapsDrawTargets(const Images::Surface& record) const;
    void noteDrawTargets(const Resolve::ResolvedDraw& work);
    static bool unrelatedPlacement(const Images::SurfaceKey& held, const Images::SurfaceKey& asked);
    bool handOverShape(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record);
    bool writeBackOlderFirst(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record);
    void keepColourOver(std::uint64_t begin, std::uint64_t size);
    void restampAfterWriteBack(Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, std::uint64_t writtenAt, bool stays);
    void noteWrittenBack(std::uint64_t address, std::uint64_t bytes, bool beneathLive = false, const char* source = "record write-backs");
    static std::string& lastRefusedImage();
    static void noteRefusedImage(std::string_view why);
    void reclaimStorageSlots(const Context& context, const TableImages* activeTable = nullptr, bool allowSync = false);
    bool isProvenOverwrite(const Context& context, const Resolve::ResolvedDraw& dispatch, const Heap::SlotRequest& request, const Images::SurfaceKey& surface);
    std::shared_ptr<Images::Surface> ownedStorage(const Context& context, const Heap::SlotRequest& request, std::uint32_t& slot, std::uint64_t program, VkImage* imageOut = nullptr, bool* keptOut = nullptr, const SampledHoist* hoist = nullptr, bool speculativeTable = false, const TableImages* activeTable = nullptr, bool* reclaimedForTable = nullptr, const Resolve::ResolvedDraw* overwriteDispatch = nullptr);
    void noteStaleRecordRead(const Resolve::ResolvedStage& stage, const Heap::DeferredImage& deferred);
    static const Resolve::StageProgram* gpuImagesProgram(const Resolve::ResolvedDraw& work);
    static bool readsClearedDepth(const std::array<std::uint32_t, 8>& words);
    bool bindGpuImage(const Context& context, const Resolve::StageProgram& program, const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal, const SampledHoist* hoist = nullptr);
    bool prepareGpuImages(const Context& context, const Resolve::ResolvedDraw& work, std::string& reason);
    bool bindOwnedSampled(const Context& context, const Resolve::ResolvedStage& stage, std::vector<std::uint32_t>& slots, const Heap::DeferredImage& deferred, const SampledHoist* hoist = nullptr, std::uint64_t feedbackDepthAddress = 0, std::uint64_t feedbackStencilAddress = 0);
    static bool depthSampleCompatible(const Images::DepthKey& depth, const Images::SurfaceKey& surface, bool stencilPlane);
    std::shared_ptr<Images::Surface> heldRecord(const Context& context, Images::SurfaceTable& table, const Images::SurfaceKey& key, std::uint32_t& layer);
    bool trySampledMemoHit(const Context& context, const Resolve::StageProgram& program, const Heap::DeferredImage& deferred, std::uint32_t& boundSlot, std::shared_ptr<const void>* bound = nullptr, std::shared_ptr<Images::Surface>* boundRecord = nullptr, const SampledHoist* hoist = nullptr, std::shared_ptr<Images::DepthRecord>* boundDepth = nullptr, std::uint64_t feedbackDepthAddress = 0, std::uint64_t feedbackStencilAddress = 0, bool* boundDepthStencil = nullptr);
    bool ownedSampledSlot(const Context& context, const Resolve::StageProgram& program, const Heap::DeferredImage& deferred, std::uint32_t& boundSlot, std::shared_ptr<const void>* bound = nullptr, std::shared_ptr<Images::Surface>* boundRecord = nullptr, const SampledHoist* hoist = nullptr, bool creates = true, bool checkMemo = true, const Images::ImageKey* predecoded = nullptr, std::shared_ptr<Images::DepthRecord>* boundDepth = nullptr, std::uint64_t feedbackDepthAddress = 0, std::uint64_t feedbackStencilAddress = 0, bool* boundDepthStencil = nullptr);
    bool refusesTargetMemo(std::size_t why);
    bool recordTargetsFromMemo(Graphics::Recorder& recorder, const Graphics::State& state, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Images::Surface>>& targetRecords, std::shared_ptr<Images::DepthRecord>& depthRecord);
    void rememberRecordTargets(const Graphics::Recorder& recorder, const Graphics::State& state, std::span<const VkImageView> views, const std::vector<std::shared_ptr<Images::Surface>>& targetRecords, const std::shared_ptr<Images::DepthRecord>& depthRecord);
    [[nodiscard]] std::span<CrossPassTargetMemo> targetsUnder(std::uint64_t fingerprint);
    void dropRetiredTargets();
    void promoteTargets(const Context& context, const Resolve::ResolvedDraw& draw);
    [[nodiscard]] bool promotedAlready(std::span<const Graphics::ColorTarget> colors, std::uint64_t creations, std::uint64_t clears) const;
    [[nodiscard]] bool targetsSettled(const Graphics::State& state) const;
    [[nodiscard]] bool findTargets(const Context& context, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Images::Surface>>& targetRecords, std::shared_ptr<Images::DepthRecord>& depthRecord, std::string& reason);
    bool crossPassTargetsFromCache(const Context& context, Graphics::Recorder& recorder, const Graphics::State& state, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Images::Surface>>& targetRecords, std::shared_ptr<Images::DepthRecord>& depthRecord);

    SrwMutex mutex;
    std::atomic<std::uint64_t> drawPipelinesParked{0};
    struct LargeKnown {
        std::uint64_t bytes = 0;
        std::uint64_t mapped = 0;
        std::uint64_t removals = 0;
    };
    std::unordered_map<std::uint64_t, LargeKnown> largeKnown;
    struct CopiedKnownEntry {
        std::uint64_t serial = 0;
        std::uint64_t sharedStamp = 0;
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t deviceAddress = 0;
        std::uint64_t digestLo = 0;
        std::uint64_t digestHi = 0;
        std::uint64_t gpuWrittenEpoch = 0;
        bool hasDigest = false;
    };
    std::array<CopiedKnownEntry, 8192> copiedKnownCache{};
    struct ReadableRangeEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t allocGen = 0;
        std::uint64_t forgetSerial = 0;
    };
    std::array<ReadableRangeEntry, 4096> readableRangeCache{};
    struct MappedKnownEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t removals = 0;
        std::uint64_t mapped = 0;
        bool gpuWritten = false;
    };
    struct OwnedKnownEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t removals = 0;
        std::uint64_t frame = 0;
        std::uint64_t mapped = 0;
        std::uint64_t gpuWrittenEpoch = 0;
    };
    static constexpr std::uint64_t CleanConsumePageLimit = 262144u;
    static constexpr std::uint64_t KnownMergePageLimit = 32768u;
    std::size_t consumeDirtyReads(std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges, std::uint64_t submission = 0u, bool alreadyFiltered = false);

    struct StoresThroughAddrEntry {
        const ShaderRecompiler::RecompileResult* result = nullptr;
        std::weak_ptr<const ShaderRecompiler::RecompileResult> resultWeak;
        bool stores = false;
    };
    struct UnattributedBdaEntry {
        const ShaderRecompiler::RecompileResult* result = nullptr;
        std::weak_ptr<const ShaderRecompiler::RecompileResult> resultWeak;
        const ShaderRecompiler::CompiledVariant* variant = nullptr;
        std::weak_ptr<const ShaderRecompiler::CompiledVariant> variantWeak;
        const ShaderRecompiler::IrResourcePlan* plan = nullptr;
        std::weak_ptr<const ShaderRecompiler::IrResourcePlan> planWeak;
        bool unattributedRead = false;
        bool unattributedStore = false;
        std::uint64_t readMask = 0;
        std::uint64_t storedMask = 0;
        bool hasPhysicalPointers = false;
        bool bindlessDescriptorRead = false;
    };
    struct UnattributedBdaAccess {
        bool reads = false;
        bool stores = false;
        bool bindlessRead = false;
    };
    bool shaderHasBdaPagetable(const std::shared_ptr<const ShaderRecompiler::RecompileResult>& result);
    bool shaderStoresThroughAddresses(const std::shared_ptr<const ShaderRecompiler::RecompileResult>& result);
    UnattributedBdaAccess shaderUnattributedBdaAccess(const Resolve::ResolvedStage& stage);
    bool shaderHasUnattributedBdaAccess(const Resolve::ResolvedStage& stage);
    bool shaderHasUnattributedDataBdaAccess(const Resolve::ResolvedStage& stage);
    void consumeCombinedReads(std::span<const std::pair<std::uint64_t, std::uint64_t>> decodeReads, std::span<const Resolve::ResolvedStage> stages, std::uint64_t submission, bool splitTimers);
    std::array<StoresThroughAddrEntry, 2048> storesThroughAddrCache{};
    std::array<StoresThroughAddrEntry, 2048> hasBdaPagetableCache{};
    std::array<UnattributedBdaEntry, 4096> unattributedBdaCache{};
    struct UnnamedAccess {
        std::weak_ptr<void> pipeline;
        std::uint64_t hash = 0;
        UnattributedBdaAccess access;
    };
    std::array<UnnamedAccess, 1024> unnamedAccesses{};
    [[nodiscard]] UnattributedBdaAccess unnamedAccessOf(const Resolve::ResolvedDraw& draw, const RecordAhead::FoundPipeline& made);
    std::shared_ptr<void> keptMirrorTable;
    const Tables::Mirror* keptTableMap = nullptr;
    std::array<std::pair<std::uint64_t, std::uint32_t>, 512> knownNullNotedCache{};
    std::array<MappedKnownEntry, 8192> mappedKnownCache{};
    std::array<OwnedKnownEntry, 8192> ownedKnownCache{};
    std::array<MappedKnownEntry, 4096> mirrorSpanCache{};
    static constexpr std::size_t StaticSetBuckets = 128u;
    std::vector<std::array<StaticSetEntry, 4>> staticSetCache;
    std::vector<std::uint8_t> staticSetVictim;
    std::unordered_map<VkDescriptorSetLayout, std::vector<VkDescriptorSet>> cachedStaticSets;
    std::unordered_map<VkDescriptorSetLayout, std::vector<VkDescriptorSet>> cachedTableMapSets;
    PFN_vkAllocateDescriptorSets allocateDescriptorSetsFn = nullptr;
    std::uint64_t cachedSetSerial = 0;
    std::unordered_map<VkDescriptorSetLayout, std::vector<VkDescriptorSet>> cachedSets;
    PFN_vkUpdateDescriptorSets updateDescriptorSetsFn = nullptr;
    PFN_vkCmdPushConstants cmdPushConstantsFn = nullptr;
    PFN_vkCmdCopyBuffer cmdCopyBufferFn = nullptr;
    PFN_vkCmdBindDescriptorSets cmdBindDescriptorSetsFn = nullptr;
    PFN_vkCmdPushDescriptorSetKHR cmdPushDescriptorSetFn = nullptr;
    PFN_vkCmdDispatch cmdDispatchFn = nullptr;
    PFN_vkCmdDispatchIndirect cmdDispatchIndirectFn = nullptr;
    std::vector<VkDescriptorBufferInfo> writeSetInfos;
    std::vector<VkWriteDescriptorSet> writeSetWrites;
    std::vector<std::byte> writeSetBytes;
    [[nodiscard]] const std::shared_ptr<const Tables::Mirror>& stageTableMap(std::size_t index, const Resolve::ResolvedStage& stage) const {
        return hasStageOverrides && index < stageOverridesScratch.size() && stageOverridesScratch[index].tableMap != nullptr ? stageOverridesScratch[index].tableMap : stage.tableMap;
    }

    [[nodiscard]] const decltype(Resolve::StageProgram::words)& stageWords(std::size_t index, const Resolve::ResolvedStage& stage) const {
        return hasStageOverrides && index < stageOverridesScratch.size() && stageOverridesScratch[index].hasWords ? stageOverridesScratch[index].words : stage.program.words;
    }

    std::vector<StageOverride> stageOverridesScratch;
    bool hasStageOverrides = false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> readerRangesScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> dirtyDecodeReadsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> largeKnownReadsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> passReadsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> passWritesScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> drawTargetsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> startWritesScratch;
    std::vector<Graphics::PassAttachment> attachmentsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> writtenRangesScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> writerRangesScratch;
    static void subtractRange(std::vector<std::pair<std::uint64_t, std::uint64_t>>& live, std::uint64_t begin, std::uint64_t end);

    std::vector<std::shared_ptr<Images::DepthRecord>> depthsInAttachmentLayout;
    void noteDepthInAttachmentLayout(const std::shared_ptr<Images::DepthRecord>& record);
    void transitionDepthsForSamplingCommands(VkCommandBuffer commands, Graphics::Recorder* recorder, const Images::DepthRecord* keepWritable = nullptr);
    void transitionDepthsForSampling(Graphics::Recorder& recorder, const Images::DepthRecord* keepWritable = nullptr);

    std::vector<std::shared_ptr<Images::Surface>> colorsInAttachmentLayout;
    void noteColorInAttachmentLayout(const std::shared_ptr<Images::Surface>& record);

    void transitionColorsForSamplingCommands(const Context& context, VkCommandBuffer commands, std::span<const std::shared_ptr<Images::Surface>> keepAttached = {});
    void transitionColorsForSampling(const Context& context, Graphics::Recorder& recorder);
    void promoteSurfaceToStorage(const Context& context, const std::shared_ptr<Images::Surface>& record, std::uint32_t cause = 0u);

public:
    void PrepareDisplayRecord(const Context& context, std::shared_ptr<void>& owner, bool needsR32UintView, VkImage& imageOut, VkImageLayout& layoutOut);

private:

    struct PendingGhost {
        std::shared_ptr<Images::Surface> record;
        std::uint64_t begin = 0;
        std::uint64_t bytes = 0;
        std::uint64_t stamp = 0;
        std::uint64_t frame = 0;
        bool writesBackAnyway = false;
        std::uint64_t checked = 0;
        std::uint64_t checkedNext = 0;
        std::uint64_t written = 0;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> live;
    };
    static constexpr std::size_t PendingGhostMaxPieces = 32;
    static constexpr std::size_t PendingGhostMaxEntries = 48;
    static constexpr std::uint64_t PendingGhostMaxBytes = std::uint64_t{384} << 20u;
    std::vector<PendingGhost> pendingGhosts;
    EpochView::AttentionMap ghostAttention;
    std::uint64_t pendingGhostBytes = 0;
    std::uint64_t pendingGhostFrame = 0;
    std::atomic<std::size_t> pendingGhostCount{0};
    void dropPendingGhost(const PendingGhost& ghost);
    void holdPendingGhost(PendingGhost&& ghost);

    bool pendingGhostsOverlap(std::span<const std::pair<std::uint64_t, std::uint64_t>> a, std::span<const std::pair<std::uint64_t, std::uint64_t>> b = {}) const;
    PendingGhost takePendingGhostAt(std::size_t index);
    void clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    void clobberPendingGhostsBounded(const Context& context, Graphics::Recorder& recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    bool trimPendingGhost(PendingGhost& ghost);

    bool flushPendingGhostAt(const Context& context, Graphics::Recorder& recorder, std::size_t index, std::uint32_t cause = 6u, std::span<const std::pair<std::uint64_t, std::uint64_t>> asked = {});
    void agePendingGhosts(const Context& context, Graphics::Recorder& recorder);
    void flushPendingGhostsIn(const Context& context, Graphics::Recorder& recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, std::uint32_t cause = 6u);
    bool pendingGhostsOverlapGpuImages(const GpuImages::DeviceTable* gpuTable) const;
    void flushPendingGhostsOverlappingGpuImages(const Context& context, Graphics::Recorder& recorder, const GpuImages::DeviceTable& gpuTable, std::uint32_t cause = 1u);
    std::uint64_t flushAllPendingGhosts(const Context& context, Graphics::Recorder& recorder, std::uint32_t cause = 6u);
    bool deferGhost(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, std::span<const std::pair<std::uint64_t, std::uint64_t>> clobberSpans);
    bool handOverPartialAndDeferGhost(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, std::span<const std::pair<std::uint64_t, std::uint64_t>> overlapIntervals, std::string& reason);

public:
    void FlushPendingGhosts(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes);
    bool ImagesBesideCopy(const Context& context, const Pm4::MemoryCopy& copy);
    void YieldToCopy(const Context& context, const Pm4::MemoryCopy& copy);
    void ClobberPendingGhosts(std::uint64_t address, std::uint64_t bytes);

private:
    std::vector<std::pair<std::uint64_t, std::uint64_t>> metadataWritesScratch;
    std::vector<Graphics::CompiledShader> shadersScratch;
    std::vector<VkBuffer> vertexBuffersScratch;
    std::vector<VkDeviceSize> vertexOffsetsScratch;
    std::vector<InputCopy> inputCopiesScratch;
    struct StreamScan {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t stamp = 0;
        std::uint64_t generation = 0;
        std::uint64_t submission = 0;
    };
    std::array<StreamScan, 4096> sleepScans{};
    Sleepers::PointerSearch sleeperSearch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> sleepingSpans;
    struct VertexInputAttrKey {
        std::uint32_t location = 0;
        std::uint32_t meta = 0;
        std::uint32_t word1High = 0;
        std::uint32_t word3 = 0;
        bool operator==(const VertexInputAttrKey&) const = default;
    };
    struct VertexInputCacheEntry {
        VkDevice device = VK_NULL_HANDLE;
        std::uint32_t count = 0;
        bool widened = false;
        std::array<VertexInputAttrKey, 16> keys{};
        std::array<std::uint8_t, 16> alignments{};
        Graphics::VertexInputLayout layout;
    };
    std::array<VertexInputCacheEntry, 512> vertexInputCache{};
    std::vector<InputRange> inputRangesScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> inputUnionsScratch;
    std::vector<DrawInput> unionInputsScratch;
    std::vector<InputSource> unionSourcesScratch;
    std::vector<VkImageView> viewsScratch;
    std::vector<std::shared_ptr<void>> ownersScratch;
    std::vector<std::shared_ptr<Graphics::StorageTexture>> residentsScratch;
    std::vector<std::shared_ptr<Images::Surface>> targetRecordsScratch;
    VkDescriptorSetLayout setLayoutFast(const Context& context, const Resolve::ResolvedDraw& draw, std::uint32_t set);

    struct LayoutFastEntry {
        std::vector<std::uint32_t> key;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        bool valid = false;
    };
    std::shared_ptr<ComputePipeline> builtPipelineFast(const Context& context, const Resolve::ResolvedDraw& dispatch);

    struct ComputePipelineFastEntry {
        std::vector<std::uint64_t> key;
        std::shared_ptr<ComputePipeline> pipeline;
    };
    std::array<ComputePipelineFastEntry, 64> computePipelineFastCache{};
    std::array<LayoutFastEntry, 32> layoutFastCache{};
    struct PlannedOperation {
        bool active = false;
        bool replay = false;
        bool learn = false;
        bool dispatch = false;
        RecordPlans::Miss miss = RecordPlans::Miss::None;
        RecordPlans::Key key;
        RecordPlans::Plan* plan = nullptr;
        RecordPlans::Generations generations{};
        const Resolve::ResolvedDraw* work = nullptr;
        std::uint32_t queue = 0;
        std::shared_ptr<void> pipeline;
        std::weak_ptr<void> drawPipeline;
        std::uint64_t pipelineHash = 0;
        std::uint64_t mainLayout = 0;
        std::uint64_t fragmentLayout = 0;
        std::shared_ptr<const void> vertexInput;
        std::array<std::uint8_t, 16> vertexAlignments{};
        std::uint8_t vertexAlignmentCount = 0;
        bool vertexAlignmentsValid = false;
        std::uint32_t vertexZeroNullMask = 0;
        std::uint64_t vertexFormatKey = 0;
        std::shared_ptr<const void> masked;
        bool tape = false;
        bool partial = false;
        bool tapping = false;
        RecordPlans::Miss tapeMiss = RecordPlans::Miss::None;
        std::vector<RecordPlans::LearnedRecord> records;
        const RecordPlans::PassFacts* facts = nullptr;
        std::uint64_t factsValue = 0;
        std::uint64_t keyShape = 0;
        RecordPlans::PassInputs passInputs;
        RecordPlans::PassDecision pass;
        RecordPlans::IndirectRules indirect;
        bool listing = false;
        bool emitting = false;
        bool emitted = false;
        bool relearnList = false;
        std::uint64_t emitShape = 0;
        std::vector<std::pair<std::uint32_t, RecordPlans::KnownPath>> knownPaths;
    };
    static constexpr std::uint16_t BatchSet0 = 0;
    static constexpr std::uint16_t BatchHeap = 2;
    static constexpr std::uint16_t BatchWorkgroup = 3;
    static constexpr std::size_t BatchSlots = 4;
    static constexpr std::uint16_t PatchDynamic = 0;
    static constexpr std::uint16_t PatchVertexBuffer = 16;
    static constexpr std::uint16_t PatchVertexOffset = 48;
    static constexpr std::uint32_t EmitVertexBuffers = 32;
    static constexpr std::uint16_t PatchIndexBuffer = 80;
    static constexpr std::uint16_t PatchParameters = PatchIndexBuffer + 3;
    static constexpr std::uint16_t PatchArguments = 88;
    static constexpr std::uint16_t PatchArgumentPatch = 90;
    static constexpr std::size_t ArgumentPatchOperands = 12;
    static constexpr std::size_t PatchSlots = 101;
    RecordPlans::CommandList emitList;
    std::vector<RecordPlans::Operand> emitOperands;
    std::array<std::uint64_t, BatchSlots> emitBatch{};
    std::array<std::uint64_t, PatchSlots> emitPatch{};
    std::array<std::uint64_t, RecordPlans::EmitOperands> emitValues{};
    std::array<VkBuffer, EmitVertexBuffers> emitBuffers{};
    std::array<VkDeviceSize, EmitVertexBuffers> emitOffsets{};
    struct TapeRun {
        bool open = false;
        std::uint32_t queue = 0;
        std::uint64_t run = 0;
        RecordPlans::RunStamp stamp;
        std::uint64_t depthGeneration = ~std::uint64_t{0};
        RecordPlans::SpanIndex depth;
    };
    PlannedOperation planned;
    TapeRun tapeRun;
    RecordPlans::RunNotes runNotes;
    std::vector<RecordPlans::LearnedInput> learnedInputs;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeReadersScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeWritersScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeDepthScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeKnownScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeInputsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeTargetsScratch;
    std::vector<const Images::Surface*> tapeOwnScratch;
    RecordPlans::PassFacts tapeFactsScratch;
    RecordPlans::PassTargets tapePass;
    std::uint64_t recordEpoch = 0;
    VkBuffer mirrorTableHandle();

    std::shared_ptr<Graphics::Buffer> cachedMirrorTable;
    std::uint64_t cachedMirrorDetaches = ~std::uint64_t{0};
    std::uint64_t lastMapId = 0;
    VkBuffer lastMapHandle = VK_NULL_HANDLE;
    std::vector<const Heap::DeferredImage*> sampledDeferredScratch;
    std::vector<std::shared_ptr<Graphics::StorageTexture>> writtenTexturesScratch;
    std::vector<CopiedSpan> copiedInputsScratch;
    VkDevice device = VK_NULL_HANDLE;
    std::uint64_t alignment = 16;
    std::shared_ptr<Graphics::Buffer> ring;
    std::uint64_t ringAddress = 0;
    struct PrepatchedArgumentKey {
        std::uint32_t queue = 0;
        std::uint64_t submission = 0;
        std::uint32_t packetOffset = 0;
        bool operator==(const PrepatchedArgumentKey&) const = default;
    };
    struct PrepatchedArgumentHash {
        std::size_t operator()(const PrepatchedArgumentKey& k) const noexcept {
            std::uint64_t h = 14695981039346656037ull;
            h = (h ^ k.queue) * 1099511628211ull;
            h = (h ^ k.submission) * 1099511628211ull;
            h = (h ^ k.packetOffset) * 1099511628211ull;
            return static_cast<std::size_t>(h);
        }
    };
    struct PrepatchedArgument {
        VkDeviceSize ringOffset = 0;
        std::uint64_t bytes = 0;
        std::uint64_t serial = 0;
    };
    std::unordered_map<PrepatchedArgumentKey, PrepatchedArgument, PrepatchedArgumentHash> prepatchedArguments;
    std::uint64_t prepatchedSerial = 0;
    struct MeshConversion {
        VkDeviceAddress source = 0;
        VkDeviceAddress arguments = 0;
        std::array<std::uint32_t, 10> rules{};
        PrepatchedArgumentKey key;
    };
    std::vector<MeshConversion> meshBatchScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> passTargets;
    PassDepth passDepth;
    std::uint64_t openPassKey = 0;
    std::uint64_t openPassGeneration = 0;
    struct CleanStorePage {
        std::uint64_t page = ~std::uint64_t{0};
        std::uint64_t surfaceCreations = 0;
        std::uint64_t depthGeneration = 0;
    };
    std::array<CleanStorePage, 128> cleanStorePages{};
    RecordTargetMemo recordTargetMemo;
    std::uint64_t lastNotedPassRecorder = 0;
    std::uint64_t lastNotedPassGen = 0;
    std::uint64_t lastNotedPassSerial = 0;
    std::uint64_t lastNotedWriteSerial = 0;
    std::uint64_t lastNotedWritesSettled = 0;
    std::uint64_t lastNotedSharedSettled = 0;
    std::uint64_t lastNotedTargetWrites = 0;
    std::uint64_t lastNotedTargetShared = 0;
    std::uint64_t lastNotedDepthWrites = 0;
    std::uint64_t lastNotedDepthShared = 0;
    std::uint64_t lastNotedCreations = 0;
    std::uint64_t lastNotedRetirements = 0;
    std::uint64_t lastNotedSharedSerial = 0;
    std::uint64_t lastNotedDepthGen = 0;
    const Images::DepthRecord* lastNotedDepthRecord = nullptr;
    VkImageAspectFlags lastNotedDepthAspects = 0;
    static constexpr std::size_t TargetWays = 4;
    std::array<CrossPassTargetMemo, 64 * TargetWays> crossPassTargets{};
    std::size_t crossPassTargetNext = 0;
    struct WordsRingCacheEntry {
        std::uint64_t serial = 0;
        std::uint64_t hash = 0;
        std::uint32_t offset = 0;
        std::uint32_t size = 0;
        std::array<std::byte, 512> data{};
    };
    std::array<WordsRingCacheEntry, 64> wordsRingCache{};
    std::uint64_t chainCompareTurn = 0;
    std::uint64_t shapeCompareTurn = 0;
    std::uint64_t recordTargetMemoEpoch = 0;
    std::uint64_t packArena = 0;
    DrawPacks::Counts packCounts;
    DrawPacks::Counts packCountsBefore;
    std::uint64_t packCompareTurn = 0;
    std::uint32_t packDifferences = 0;
    std::uint32_t packMoments = 0;
    DrawChain::Counts chainCounts;
    DrawChain::Counts chainCountsBefore;
    std::uint32_t chainDifferences = 0;
    bool chainQuiet = false;
    std::uint64_t chainNotes = 0;
    std::uint64_t chainTried = 0;
    DrawChain::Miss chainMissed = DrawChain::Miss::None;
    std::uint64_t computeTried = 0;
    DrawChain::Miss computeMissed = DrawChain::Miss::None;
    const Resolve::ResolvedDraw* runStopped = nullptr;
    const Resolve::ResolvedDraw* runMissed = nullptr;
    DrawChain::Miss runMiss = DrawChain::Miss::None;
    Chain passBase;
    const std::shared_ptr<const Resolve::ResolvedDraw>* chainOffer = nullptr;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> notedRanges;
    RegisteredWrites registeredWrites;
    std::array<std::pair<std::uint64_t, std::uint64_t>, 8> apartWrites{};
    std::size_t apartNext = 0;
    std::uint64_t apartCreations = 0;
    std::uint64_t apartDepths = 0;
    std::unordered_map<SampledMemoKey, SampledMemo, SampledMemoHash> sampledMemos;
    std::array<SampledFast, SampledMemosKept> sampledFast{};
    struct SeenImage {
        std::size_t slot = 0;
        SampledMemo* memo = nullptr;
    };
    std::vector<SeenImage> directSeen;
    std::unordered_map<SampledMemoKey, SampledMemo, SampledMemoHash> storageMemos;
    std::array<SampledMemoKey, 2048> storageFastKeys{};
    std::array<SampledMemo*, 2048> storageFastPtrs{};
    std::shared_ptr<BatchedWrites> openLanding;
    std::uint64_t openLandingRecorder = 0;
    std::uint64_t openLandingSerial = 0;
    std::deque<FaultBuffer> faults;
    std::deque<KnownWrite> knownWrites;
    std::vector<std::shared_ptr<Images::Surface>> writtenRecords;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> drawTargets;
    std::vector<std::pair<VkImage, bool>> stageStorageImages;
    std::string lastTargetRefusal;
    std::set<std::uint64_t> usesNoted;
    std::map<std::string, std::uint64_t> recordTargetReasons;
    std::unordered_map<std::uint64_t, std::uint32_t> smallWrites;
    std::vector<std::shared_ptr<Graphics::Buffer>> spareFaults;
    std::vector<std::uint64_t> pendingTableStores;
    std::shared_ptr<Graphics::Buffer> groupReads;
    std::uint32_t nextGroupRead = 0;
    std::shared_ptr<Graphics::Buffer> argumentReads;
    std::uint32_t nextArgumentRead = 0;
    std::unordered_map<std::uint64_t, std::uint32_t> argumentProbes;
    std::map<std::uint32_t, std::uint64_t> faultReasons;
    std::optional<RingSpace> space;
    std::map<std::vector<std::uint32_t>, VkDescriptorSetLayout> layouts;
    std::deque<std::pair<VkDescriptorPool, std::uint64_t>> pools;
    std::vector<VkDescriptorPool> spare;
    std::vector<VkDescriptorPool> staticPools;
    std::vector<VkDescriptorPool> tableMapStaticPools;
    std::deque<std::pair<VkDescriptorPool, std::uint64_t>> retiredTableMapPools;
    std::vector<VkDescriptorPool> spareTableMapPools;
    std::uint32_t staticSetsAllocated = 0;
    std::uint32_t tableMapStaticSets = 0;
    std::uint64_t tableMapPoolEpoch = 0;
    std::uint64_t tableMapStaticEpoch = 1;
    std::uint64_t mapRetireEpoch = 0;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint32_t> outputs;
    std::unordered_map<std::uint64_t, MapBuffer> maps;
    std::vector<MapBuffer> retiredMaps;
    std::vector<std::uint32_t> mapUploadScratch;
    MapBuffer* lastMapEntry = nullptr;
    std::uint64_t mapUseClock = 0;
    std::uint64_t mapBytes = 0;
    DrawPipelineFastCache drawPipelineFastCache;
    std::unordered_map<std::uint64_t, TableImages> tableImages;
    Tables::ChangeFeed tableChanges{Events::Shared()};
    Tables::ChangeFeed tableImageChanges{Events::Images()};
    std::uint64_t tableCompareTurn = 0;
    std::vector<std::uint64_t> movedRequestsScratch;
    std::vector<std::size_t> claimingScratch;
    std::uint64_t lastBurialFrame = 0;
    std::uint64_t tableImagesClock = 0;
    std::size_t tableImagesSweepAt = TableImagesExpiredSweepMin;
    std::uint64_t tableFrame = ~std::uint64_t{0};
    std::chrono::steady_clock::time_point tableNow{};
    std::chrono::steady_clock::time_point crowdedTablesAt{};
    std::uint64_t lastTableLineage = 0;
    TableImages* lastTableEntry = nullptr;
    struct ColorPromoteKey {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        VkFormat format = VK_FORMAT_UNDEFINED;
    };
    std::vector<std::shared_ptr<Images::Surface>> colorOverlapScratch;
    std::uint64_t colorPromoteCreations = ~std::uint64_t{0};
    std::uint64_t colorPromoteMetaGen = ~std::uint64_t{0};
    std::uint8_t colorPromoteCount = 0;
    std::array<ColorPromoteKey, 8> colorPromoteKeys{};
    std::vector<Graphics::Recorder::DrawArgumentBatchItem> gpuBatchScratch;
    std::vector<std::byte> argumentCopyScratch;
    std::string chainForcedBy;
    const char* chainEndedIn = nullptr;
    bool chainKeepsGeneral = false;
    std::vector<std::uint32_t> retirePosScratch;
    std::vector<std::uint64_t> dirtyGroupsScratch;
    std::vector<std::uint32_t> rebaseReqScratch;
    std::vector<std::uint32_t> previousPositionsScratch;
    std::vector<std::uint32_t> landedPositionsScratch;
    std::vector<std::uint32_t> runScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> drawReadRangesScratch;
    std::vector<std::shared_ptr<Images::Surface>> ownedOverlapScratch;
    static constexpr std::size_t BlockTexelPlaceLimit = 1024;
    std::set<std::array<std::uint64_t, 4>> blockTexelPlaces;
    std::vector<std::shared_ptr<Images::Surface>> heldOverlapScratch;
    std::uint64_t tableRetirements = 0;
    std::uint64_t retiredCursor = 0;
    std::vector<const Images::Surface*> retiredScratch;
    std::vector<const Images::Surface*> matchedRetiredScratch;
    std::uint64_t createdCursor = 0;
    std::vector<Graphics::Recorder::RunAccess> runAccessScratch;
    ArgumentChecks argumentChecks;
    const DispatchesAhead* dispatchesAhead = nullptr;
    std::vector<std::uint64_t> argumentsAheadScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> touchRangesScratch;
    std::vector<Images::SurfaceKey> createdScratch;
    std::vector<Tables::ChangedPlace> changedPlacesScratch;
    std::vector<std::uint32_t> touchedMarksScratch;
    std::unordered_map<std::uint64_t, std::vector<WaitingElement>> overwrittenWaiting;
    std::uint64_t nextTableHolder = 0;
    std::vector<std::size_t> changedElementsScratch;
    std::vector<std::size_t> droppedElementsScratch;
    std::vector<std::size_t> stalePositionsScratch;
    struct PassStartHandoff {
        const Resolve::ResolvedDraw* offer = nullptr;
        std::shared_ptr<Graphics::Pipeline> pipeline;
        ChainPrepEntry* prep = nullptr;
        std::uint64_t recorder = 0;
        std::uint64_t generation = 0;
        std::uint64_t serial = 0;
        std::uint64_t creations = 0;
        std::uint64_t retirements = 0;
        std::uint64_t depthGeneration = 0;
        std::uint64_t clearGeneration = 0;
        std::uint64_t sharedSerial = 0;
        bool directImagesReady = false;
    };
    PassStartHandoff passStartHandoff;
    struct DepthRetireMemo {
        const Images::DepthRecord* record = nullptr;
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        VkImageAspectFlags aspects = 0;
        std::uint64_t surfaceCreations = ~std::uint64_t{0};
    };
    std::array<DepthRetireMemo, 8> depthRetireMemos{};
    struct ColorDepthRetireMemo {
        const Images::Surface* record = nullptr;
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        const Images::DepthRecord* starting = nullptr;
        std::uint64_t depthGeneration = ~std::uint64_t{0};
    };
    std::array<ColorDepthRetireMemo, 16> colorDepthRetireMemos{};
    std::unordered_map<std::uint64_t, std::uint64_t> overwrittenShapes;
    std::vector<bool> staleScratch;
    std::vector<std::size_t> rebindScratch;
    std::vector<Images::DepthRecords::PrimaryEntry> depthSnapshotScratch;
    std::uint64_t depthPrimaryGeneration = ~std::uint64_t{0};
    std::vector<std::uint64_t> depthPrimaryAddresses;
    void ensureDepthSnapshot(std::uint64_t generation);
    struct NotedWriteEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t serial = 0;
        std::uint64_t allocGen = 0;
        bool gpuOnly = false;
    };
    std::array<NotedWriteEntry, 8192> notedWriteCache{};
    std::array<NotedWriteEntry, 256> notedOpenWriteCache{};
    std::vector<TouchedElement> touchedScratch;
    std::vector<std::uint32_t> elementCandidatesScratch;
    std::vector<std::uint32_t> depthQueryScratch;
    const char* askOrigin = "other";
    bool askWrites = false;
    const Images::DepthRecord* startingDepth = nullptr;
    std::string handOverAsk;
    const Images::SurfaceKey* askKey = nullptr;
    static std::uint64_t tableGroupKey(std::uint64_t lineage, std::uint64_t key) noexcept {
        return lineage != 0u ? lineage : key;
    }
    void leaveFamily(std::uint64_t groupKey, std::uint64_t key);
    void wakeWaiting(const Images::SurfaceTable& surfaces);
    void waitForShape(WaitingElement&& waiting);
    [[nodiscard]] bool staysOverwritten(const Images::SurfaceKey& created, const WaitingElement& waiting) const;
    void followChanges(const TableImages& held, const Tables::ChangeFeed& feed, const Events::ChangeLog& log, std::uint64_t noted, std::uint64_t stamp, bool counted);
    std::unordered_map<const Images::Surface*, std::vector<std::uint64_t>> recordTables;
    std::unordered_map<std::uint64_t, TableFamily> tableFamilies;
    static constexpr std::uint32_t TableVersionKeeps = 32u;
    TickClock::time_point tableRetirementSweep{};
    std::shared_ptr<Graphics::Buffer> gpuWatchBuffer;
    std::uint32_t nextGpuWatch = 0;
    std::shared_ptr<Graphics::Buffer> inputCompares;
    std::vector<PendingCompare> pendingCompares;
    std::uint32_t nextInputCompare = 0;
    std::shared_ptr<Graphics::Buffer> hangArguments;
    std::uint32_t nextHangArgument = 0;
    const std::byte* lastHangArguments = nullptr;
    std::uint64_t lastHangDrawWork = 0;
    VkCommandBuffer lastGraphicsHeapCmd = VK_NULL_HANDLE;
    std::uint64_t lastGraphicsHeapSerial = 0;
    VkPipelineLayout lastGraphicsHeapLayout = VK_NULL_HANDLE;
    VkDescriptorSet lastGraphicsHeapSet = VK_NULL_HANDLE;
    VkCommandBuffer lastComputeHeapCmd = VK_NULL_HANDLE;
    std::uint64_t lastComputeHeapSerial = 0;
    VkPipelineLayout lastComputeHeapLayout = VK_NULL_HANDLE;
    VkDescriptorSet lastComputeHeapSet = VK_NULL_HANDLE;
    std::uint64_t lastArgumentsAddress = 0;
    std::array<std::uint32_t, 8> lastArgumentsCpu{};
    bool lastArgumentsGpu = false;
    std::uint64_t nextTableImagesId = std::uint64_t{1} << 62u;
    std::set<std::string> seen;
    std::uint32_t depthSampledLines = 0;
    TickClock::time_point dumpClock = processStart();
    std::set<std::uint64_t> dumpedRecords;
    std::uint32_t depthDumps = 0;
    std::uint32_t depthSeen = 0;
    std::uint64_t traceAddress = 0;
    std::uint32_t traceDumps = 0;
    std::uint32_t traceSeen = 0;
    TickClock::time_point censusClock = TickClock::now();
    std::uint32_t censusDraws = 0;
    std::uint32_t captureOp = 0;
    std::uint64_t captureBytes = 0;
    std::FILE* captureManifest = nullptr;
    TickClock::time_point captureStart{};
    std::unordered_map<const Images::Surface*, std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::string>> capturedRecords;
    struct CaptureRun {
        std::shared_ptr<Images::Surface> record;
        std::uint32_t op = 0;
        bool touched = false;
    };
    std::vector<CaptureRun> captureRuns;
    bool captureArmed = false;
    std::shared_ptr<Images::DepthRecord> captureDrawDepth;
    std::shared_ptr<Images::DepthRecord> captureDepth;
    std::uint32_t captureDepthOp = 0;
    struct FaultKey {
        std::uint32_t code = 0;
        std::uint32_t stage = 0;
        std::uint32_t instruction = 0;
        std::uint64_t address = 0;
        auto operator<=>(const FaultKey&) const = default;
    };
    std::set<FaultKey> seenFaults;
    std::unique_ptr<Images::SurfaceDetiler> surfaceDetiler;
    std::uint64_t drawingDepth = 0;
    std::set<std::pair<std::uint64_t, std::uint64_t>> writersSeen;
    std::unique_ptr<Images::MetadataClears> metadataClears;
    std::unique_ptr<Images::HtileClears> htileClears;
    std::map<std::pair<VkFormat, std::uint32_t>, VkRenderPass> resolvePasses;
    std::uint64_t recordingProgram = 0;
    std::map<std::vector<std::uint64_t>, std::shared_ptr<ComputePipeline>> computePipelines;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> landing;
    std::vector<std::uint64_t> landingSerials;
    std::vector<KnownWrite> pendingDiffs;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t> extents;
    std::set<std::vector<std::uint64_t>> buildingPipelines;
    std::map<std::vector<std::uint64_t>, std::string> failedPipelines;
    std::deque<PipelineJob> pipelineJobs;
    std::set<std::string> pipelineFailuresSeen;
    std::uint64_t builtPipelines = 0;
    std::uint64_t buildNanoseconds = 0;
    std::uint64_t unsavedBuildNanoseconds = 0;
    BuildBudget::Running runningBuilds;
    std::uint32_t framesWaiting = 0;
    std::uint32_t mostBuildsAtOnce = 0;
    SrwMutex pipelineMutex;
    SrwMutex layoutMutex;
    static constexpr std::size_t AheadMutexShards = 16;
    struct alignas(64) AheadShard {
        SrwMutex mutex;
    };
    std::array<AheadShard, AheadMutexShards> aheadMutexes;
    std::atomic<std::uint32_t> aheadShardNext{0};
    [[nodiscard]] SrwMutex& aheadShardForThread() {
        static FastTlsScalar shardTls;
        auto& held = shardTls.Get();
        if (held == 0u) held = static_cast<std::uint64_t>(aheadShardNext.fetch_add(1u, std::memory_order_relaxed) % AheadMutexShards) + 1u;
        return aheadMutexes[static_cast<std::size_t>(held - 1u)].mutex;
    }
    std::atomic<VkDevice> attachedDevice{VK_NULL_HANDLE};
    std::atomic<bool> detaching{false};
    std::atomic<VulkanDevice*> attachedOwner{nullptr};
    std::atomic<std::uint64_t> pipelinesQueued{0};
    std::atomic<std::uint64_t> pipelinesPrebuilt{0};
    SrwCondVar jobsReady;
    SrwCondVar pipelinesDone;
    std::vector<std::thread> builders;
    HelperMerges::Queue helperMerges;
    std::atomic<std::uint64_t> helperMergesAtOnce{0};
    std::atomic<std::uint64_t> helperMergesBuilt{0};
    std::atomic<std::uint64_t> helperMergesSkipped{0};
    std::atomic<std::uint64_t> helperMergesRefused{0};
    VkDescriptorSetLayout emptyLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout workgroupLayout = VK_NULL_HANDLE;
    std::shared_ptr<WorkgroupMemoryBuffer> workgroupMemory;
    Totals totals;
};

DrawRecorder& shared() {
    static auto* recorder = new DrawRecorder();
    return *recorder;
}

}

#ifdef AGC_LOOP_GUARD_TEST
void ConsumeForTest(std::span<std::byte> bytes) {
    shared().ConsumeForTest(bytes);
}

bool ConsumeWatchedForTest(std::span<std::byte> bytes, bool replace, bool validate) {
    return shared().ConsumeWatchedForTest(bytes, replace, validate);
}
#endif

namespace {

void runLanding(const std::function<void()>& landing) {
    const auto started = TickClock::now();
    try {
        landing();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
    }
    StageCosts::Note(StageCosts::Stage::HostCopy, elapsed(started));
    batchLandings().pending.fetch_sub(1, std::memory_order_acq_rel);
}

struct HostCopyItem {
    std::function<void()> action;
    std::shared_ptr<BatchedWrites> writes;
};

struct HostCopies {
    SrwMutex mutex;
    SrwCondVar wake;
    SrwCondVar drained;
    std::deque<HostCopyItem> queue;
    bool running = false;
    bool started = false;
    std::uint64_t landings = 0;
    std::uint64_t busyNanoseconds = 0;
    std::size_t deepest = 0;
    TickClock::time_point reported = TickClock::now();
};

HostCopies& hostCopies() {
    static auto& copies = *new HostCopies();
    return copies;
}

FastTlsScalar onHostCopyThreadTls;

bool usesHostCopyThread() {
    static const bool uses = [] {
        const char* value = std::getenv("APS5_RECODE_HOST_COPY_THREAD");
        return value != nullptr ? std::string_view(value) != "0" : RecordActive();
    }();
    return uses;
}

void landWritesAfterBatch(Graphics::Recorder& recorder, std::shared_ptr<BatchedWrites> held);
void hostCopyLoop();

}

}

#endif
