#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_TOTALS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_TOTALS_HPP

#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Tables.hpp"

namespace AgcDriver::Unified::Record {

namespace {

enum class PassStartMiss : std::uint8_t {
    None,
    Pipeline,
    Shape,
    BufferWrites,
    AddressStores,
    Unwanted,
    Memory,
    Clears,
    Images,
    Targets,
    DepthUpdates,
    QueuedStores,
    SamePass,
    Continued,
    NotKept,
    Count,
};

enum class RunEnd : std::uint8_t {
    Items,
    Step,
    Pipeline,
    Compared,
    Stages,
    DepthAspects,
    PicksImages,
    Unprepared,
    DepthTurn,
    Sleeping,
    Pack,
    Writes,
    Images,
    UnnamedReads,
    Data,
    Pass,
    Failed,
    Count,
};

struct Totals {
    std::array<std::uint64_t, static_cast<std::size_t>(RunEnd::Count)> runEnds{};
    std::array<std::uint64_t, static_cast<std::size_t>(DrawChain::Miss::Count)> runMisses{};
    std::uint64_t runs = 0;
    std::uint64_t recorded = 0;
    std::uint64_t refused = 0;
    std::uint64_t existing = 0;
    std::uint64_t linearStores = 0;
    std::uint64_t indirect = 0;
    std::uint64_t snapshotArguments = 0;
    std::uint64_t checkedArguments = 0;
    std::uint64_t pools = 0;
    std::uint64_t mapHits = 0;
    std::uint64_t mapUploads = 0;
    std::uint64_t mapUploadBytes = 0;
    std::uint64_t mapsPrepared = 0;
    std::uint64_t mapsCopiedLarge = 0;
    std::uint64_t tablesTakenOver = 0;
    std::uint64_t tablesReturned = 0;
    std::uint64_t tablesDroppedUnused = 0;
    std::uint64_t tablesFromPrevious = 0;
    std::uint64_t tableChangesListed = 0;
    std::uint64_t tableOwnerRunsBuilt = 0;
    std::uint64_t tableOwnerRunsHeld = 0;
    std::uint64_t tableFullRebases = 0;
    std::uint64_t tableLineagesOpened = 0;
    std::uint64_t mapRetired = 0;
    std::uint64_t tableImageHits = 0;
    std::uint64_t tableImageRepeats = 0;
    std::uint64_t tableImageRefreshesAsked = 0;
    std::uint64_t tableChangesWhole = 0;
    std::uint64_t tableChangesCompared = 0;
    std::uint64_t tableChangesMissed = 0;
    std::uint64_t tableChangesTooFar = 0;
    std::uint64_t tableTailsPatched = 0;
    std::uint64_t tableTailsDiffering = 0;
    std::uint64_t tableImageBuilds = 0;
    std::uint64_t tableImageRebased = 0;
    std::uint64_t tableImageRebasedKept = 0;
    std::uint64_t tableImageRebasedChanged = 0;
    std::uint64_t tableImageStaleTouched = 0;
    std::uint64_t tableImageStaleUnbound = 0;
    std::uint64_t tableImageWhole = 0;
    std::uint64_t tableImageBinds = 0;
    std::uint64_t tableImageRefreshes = 0;
    std::uint64_t tableImageDepthKept = 0;
    std::uint64_t tableImageRetired = 0;
    std::uint64_t tableImageEntriesDropped = 0;
    std::uint64_t compressedAliases = 0;
    std::uint64_t faultReads = 0;
    std::uint64_t batchMoves = 0;
    std::uint64_t passesBegun = 0;
    std::uint64_t passesContinued = 0;
    std::uint64_t passFeedback = 0;
    std::array<std::uint64_t, Graphics::PassBreakCount> passBreaks{};
    std::uint64_t forcedIncomplete = 0;
    std::uint64_t forcedStores = 0;
    std::uint64_t passesStarted = 0;
    std::array<std::uint64_t, static_cast<std::size_t>(PassStartMiss::Count)> passStartMisses{};
    std::uint64_t meshRestartsRead = 0;
    std::uint64_t meshRestartsConverted = 0;
    std::uint64_t meshRestartsKept = 0;
    std::uint64_t passBasesOpened = 0;
    std::uint64_t passStartsInVain = 0;
    std::uint64_t convertedMeshArguments = 0;
    std::map<std::uint32_t, std::uint64_t> forcedWhy;
    std::uint64_t forcedIndirect = 0;
    std::uint64_t forcedCount = 0;
    std::uint64_t deferredReads = 0;
    std::uint64_t targetMemoHits = 0;
    std::uint64_t targetMemoMisses = 0;
    std::array<std::uint64_t, 8> targetMemoRefusals{};
    std::uint64_t residencyLands = 0;
    std::uint64_t landingsJoined = 0;
    std::uint64_t quietDecodeReads = 0;
    std::uint64_t storeFlushNanoseconds = 0;
    std::uint64_t decodeReadNanoseconds = 0;
    std::uint64_t compareFlushNanoseconds = 0;
    std::uint64_t lockedDecodeReads = 0;
    std::uint64_t faults = 0;
    std::uint64_t unmappedFaults = 0;
    std::uint64_t faultPages = 0;
    std::uint64_t writtenRanges = 0;
    std::uint64_t writtenLate = 0;
    std::uint64_t ownedBytes = 0;
    std::uint64_t openLandedBytes = 0;
    std::uint64_t mirrorWriteBytes = 0;
    std::uint64_t mirrorArguments = 0;
    std::uint64_t patchedArguments = 0;
    std::uint64_t depthWriterHandOvers = 0;
    std::uint64_t drawLockNanoseconds = 0;
    std::uint64_t drawBodyNanoseconds = 0;
    std::uint64_t drawLandingNanoseconds = 0;
    std::array<std::uint64_t, 9> recordSplit{};
    std::array<std::uint64_t, 3> preSplit{};
    std::array<std::uint64_t, 6> dispatchSplit{};
    std::array<std::uint64_t, 8> hotSplit{};
    std::array<std::uint64_t, 4> tableSplit{};
    std::array<std::uint64_t, 4> knownSplit{};
    std::array<std::uint64_t, 4> serveSub{};
    std::array<std::uint64_t, 4> rebindSub{};
    std::array<std::uint64_t, 4> dispatchPreSplit{};
    std::unordered_map<std::string, std::uint64_t> sampledCreations;
    std::unordered_map<ShapeHandOverKey, std::uint64_t, ShapeHandOverKeyHash> shapeHandOvers;
    std::uint64_t pendingGhostsDeferred = 0;
    std::uint64_t pendingGhostsDropped = 0;
    std::uint64_t pendingGhostsFlushed = 0;
    std::uint64_t pendingGhostsSavedBytes = 0;
    std::uint64_t pendingGhostsFlushedBytes = 0;
    std::uint64_t pendingGhostsKept = 0;
    std::uint64_t pendingGhostsKeptBytes = 0;
    std::array<std::uint64_t, 7> pendingGhostsFlushCount{};
    std::array<std::uint64_t, 7> pendingGhostsFlushBytes{};
    std::unordered_map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> pendingGhostsUnattributedPrograms;
    std::uint64_t meshDraws = 0;
    std::uint64_t tessellationDraws = 0;
    std::uint64_t meshEmpty = 0;
    std::uint64_t edgeSnapshotBytes = 0;
    std::uint64_t edgeDiffBytes = 0;
    std::uint64_t writtenOverflows = 0;
    std::uint64_t storageWrites = 0;
    std::uint64_t drawStorageWrites = 0;
    std::uint64_t nanoseconds = 0;
    std::uint64_t dispatches = 0;
    std::uint64_t dispatchExisting = 0;
    std::uint64_t dispatchNanoseconds = 0;
    std::uint64_t pipelineWaits = 0;
    std::uint64_t pipelinesParked = 0;
    std::uint64_t indexRangesClamped = 0;
    std::uint64_t tableRetirementFullSweeps = 0;
    std::uint64_t tableWholeNew = 0;
    std::uint64_t tableWholeDepth = 0;
    std::uint64_t tableDepthRefreshes = 0;
    std::uint64_t tableDepthRebinds = 0;
    std::uint64_t pipelineWaitNanoseconds = 0;
    std::uint64_t surfaceNanoseconds = 0;
    std::uint64_t targetNanoseconds = 0;
    std::uint64_t targetColorNanoseconds = 0;
    std::uint64_t targetDepthNanoseconds = 0;
    std::uint64_t targetDrainNanoseconds = 0;
    std::uint64_t graphicsPipelineNanoseconds = 0;
    std::uint64_t uploadNanoseconds = 0;
    std::uint64_t knownServed = 0;
    std::uint64_t knownMapped = 0;
    std::uint64_t knownPaged = 0;
    std::uint64_t knownCopied = 0;
    std::uint64_t knownDirtyCopies = 0;
    std::uint64_t knownPointers = 0;
    std::uint64_t knownRefused = 0;
    std::uint64_t knownPrefixes = 0;
    std::uint64_t knownPadded = 0;
    std::uint64_t knownTails = 0;
    std::uint64_t knownSkipped = 0;
    std::uint64_t knownWritten = 0;
    std::uint64_t knownWriteLookups = 0;
    std::uint64_t knownWriteNotesSkipped = 0;
    std::uint64_t readShapesKept = 0;
    std::uint64_t readShapesRetiredOnWrite = 0;
    std::uint64_t readSizesKeptOverWrites = 0;
    std::uint64_t blockTexelViews = 0;
    std::uint64_t readOffsetsKeptOverWrites = 0;
    std::uint64_t knownWriteBytes = 0;
    std::uint64_t recordWrites = 0;
    std::uint64_t recordTargetDraws = 0;
    std::uint64_t recordSampled = 0;
    std::uint64_t sampledMemoHits = 0;
    std::uint64_t storageMemoHits = 0;
    std::array<std::uint64_t, 9> storageMemoMisses{};
    std::array<std::uint64_t, 5> storageSplit{};
    std::array<std::uint64_t, 6> ownedSplit{};
    std::array<std::uint64_t, 6> ownedCounts{};
    std::array<std::uint64_t, 4> sampledCreatedBy{};
    std::uint64_t tableOverwrittenKept = 0;
    std::uint64_t tableOverwrittenRevived = 0;
    std::uint64_t tableOverwrittenSkipped = 0;
    std::uint64_t tableOverwrittenWoken = 0;
    std::uint64_t overwrittenShapesKept = 0;
    std::uint64_t overwrittenShapesDropped = 0;
    std::uint64_t directWrites = 0;
    std::uint64_t writeBacks = 0;
    std::uint64_t writeBackBytes = 0;
    std::unordered_map<WriteBackAskKey, std::pair<std::uint64_t, std::uint64_t>, WriteBackAskKeyHash> writeBacksByAsk;
    std::uint64_t shapesHandedOver = 0;
    std::uint64_t shapesReplaced = 0;
    std::uint64_t shapesKeptForLayers = 0;
    std::uint64_t shapesKeptCpuContent = 0;
    std::uint64_t shapesKeptChanged = 0;
    std::uint64_t shapesKeptPartial = 0;
    std::uint64_t writtenBackUnderLive = 0;
    std::uint64_t ownRecordsRestamped = 0;
    std::uint64_t writeBackSelfRestamps = 0;
    std::uint64_t writeBackNewerRestamps = 0;
    std::uint64_t olderWrittenBackFirst = 0;
    std::uint64_t targetsKeptForReads = 0;
    std::uint64_t colourKeptOverDepth = 0;
    std::uint64_t shapesReadFirst = 0;
    std::uint64_t recordsStartedCleared = 0;
    std::uint64_t layerTargets = 0;
    std::uint64_t depthRecordDraws = 0;
    std::uint64_t writeBacksUnserved = 0;
    std::uint64_t depthBufferReads = 0;
    std::uint64_t depthWriteBacks = 0;
    std::uint64_t depthPlanesReplaced = 0;
    std::uint64_t depthWriteBackRefusals = 0;
    std::uint64_t depthSeeds = 0;
    std::uint64_t depthSeedRefusals = 0;
    std::uint64_t depthHtileClears = 0;
    std::uint64_t depthHtileOther = 0;
    std::uint64_t depthReseeds = 0;
    std::uint64_t depthSupersedeSeeds = 0;
    std::uint64_t depthGpuHtileClears = 0;
    std::uint64_t depthGpuHtileRefusals = 0;
    std::uint64_t depthHtileExpanded = 0;
    std::uint64_t depthHtileExpandRefusals = 0;
    std::uint64_t metadataClears = 0;
    std::uint64_t staleMetadataClears = 0;
    std::uint64_t outdatedMetadataClears = 0;
    std::uint64_t surfacesPromoted = 0;
    std::array<std::uint64_t, 6> surfacesPromotedBy{};
    std::uint64_t depthRecordsSampled = 0;
    std::uint64_t depthArraysSampled = 0;
    std::uint64_t depthLayersSampled = 0;
    std::uint64_t depthArrayGathers = 0;
    std::uint64_t recordsRefreshed = 0;
    std::uint64_t targetWritesTaken = 0;
    std::uint64_t targetWriteBytes = 0;
    std::uint64_t targetWritesRefused = 0;
    std::uint64_t layersAbsorbed = 0;
    std::uint64_t layersAbsorbedOverChanges = 0;
    std::uint64_t staleShapes = 0;
    std::uint64_t readerWriteBacks = 0;
    std::uint64_t readerWriteBackBytes = 0;
    std::uint64_t readerWriteBackRefusals = 0;
    std::uint64_t readerStale = 0;
    std::uint64_t writerHandOvers = 0;
    std::uint64_t sampledRecordsCreated = 0;
    std::uint64_t zeroedChains = 0;
    std::uint64_t recordTargetRefusals = 0;
    std::uint64_t indirectDispatches = 0;
    std::uint64_t dispatchesOverlapped = 0;
    std::uint64_t dispatchesAfterOther = 0;
    std::uint64_t dispatchesInConflict = 0;
    std::uint64_t dispatchesClashing = 0;
    std::uint64_t dispatchesApart = 0;
    std::uint64_t dispatchesApartReads = 0;
    std::uint64_t dispatchesApartStores = 0;
    std::uint64_t argumentChecksAhead = 0;
    std::uint64_t argumentChecksReused = 0;
    std::uint64_t gdsBindings = 0;
    std::uint64_t knownGpuWritten = 0;
    std::uint64_t knownPendingOverlays = 0;
    std::uint64_t knownPendingPieces = 0;
    std::uint64_t inputsWritten = 0;
    std::uint64_t inputsCopied = 0;
    std::uint64_t inputsMirrored = 0;
    std::uint64_t storageRecordsSeeded = 0;
    std::uint64_t inputsAliased = 0;
    std::uint64_t inputsMerged = 0;
    std::map<std::string, std::uint64_t> reasons;
    std::map<std::string, std::uint64_t> dropSources;
    std::map<std::string, std::uint64_t> overwrittenDropSources;
    std::map<std::string, std::uint64_t> foreignOverlaps;
};

std::uint64_t elapsed(TickClock::time_point from) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(TickClock::now() - from).count());
}

bool splitTimersEnabled() {
    static const bool enabled = std::getenv("APS5_RECODE_SPLIT_TIMERS") != nullptr;
    return enabled;
}

struct RecordTargetMemo {
    bool valid = false;
    std::uint64_t recorder = 0;
    std::uint64_t generation = 0;
    std::uint64_t surfaceRetirements = 0;
    std::uint64_t depthGeneration = 0;
    std::vector<Graphics::ColorTarget> colors;
    std::vector<std::shared_ptr<Images::Surface>> targetRecords;
    std::vector<VkImageView> views;
    std::optional<Graphics::DepthTarget> depth;
    bool depthWrite = false;
    bool stencilTest = false;
    bool stencilWritten = false;
    std::shared_ptr<Images::DepthRecord> depthRecord;
    VkImageView depthView = VK_NULL_HANDLE;
};

struct CrossPassTargetMemo {
    bool valid = false;
    bool hasMetadata = false;
    std::uint64_t fingerprint = 0;
    std::uint64_t surfaceRetirements = 0;
    std::uint64_t depthGeneration = 0;
    std::uint64_t frame = 0;
    std::vector<Graphics::ColorTarget> colors;
    std::vector<std::shared_ptr<Images::Surface>> targetRecords;
    std::vector<VkImageView> views;
    std::optional<Graphics::DepthTarget> depth;
    std::shared_ptr<Images::DepthRecord> depthRecord;
    VkImageView depthView = VK_NULL_HANDLE;
};

bool overlapsWithinEpoch() {
    static const bool overlaps = [] {
        const char* value = std::getenv("APS5_RECODE_COMPUTE_EPOCH_OVERLAP");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return overlaps;
}

constexpr std::size_t RunAccessLimit = 512u;

void mergeRunAccesses(std::vector<Graphics::Recorder::RunAccess>& accesses) {
    std::sort(accesses.begin(), accesses.end(), [](const auto& left, const auto& right) { return left[2] != right[2] ? left[2] < right[2] : left[0] < right[0]; });
    std::size_t out = 0;
    for (std::size_t index = 0; index < accesses.size(); ++index) {
        const auto& access = accesses[index];
        if (out != 0u && accesses[out - 1u][2] == access[2] && access[0] <= accesses[out - 1u][1]) {
            accesses[out - 1u][1] = std::max(accesses[out - 1u][1], access[1]);
            continue;
        }
        accesses[out++] = access;
    }
    accesses.resize(out);
    std::size_t begin = 0;
    out = 0;
    while (begin < accesses.size()) {
        auto end = begin + 1u;
        while (end < accesses.size() && accesses[end][2] == accesses[begin][2]) ++end;
        if (end - begin > RunAccessLimit) {
            auto box = accesses[begin];
            for (auto index = begin + 1u; index < end; ++index) box[1] = std::max(box[1], accesses[index][1]);
            accesses[out++] = box;
        } else {
            for (auto index = begin; index < end; ++index) accesses[out++] = accesses[index];
        }
        begin = end;
    }
    accesses.resize(out);
}

std::atomic<std::uint64_t> flipsFromNewRecords{0};
std::atomic<std::uint64_t> flipsFromOldRecords{0};
std::atomic<std::uint64_t> flipsWithoutRecords{0};

std::atomic<std::uint64_t> sampleDumpsLanded{0};
std::atomic<std::uint64_t> storesToMirror{0};
std::atomic<std::uint64_t> storesBesideMirror{0};
std::atomic<std::uint64_t> storesAtOnce{0};
std::atomic<std::uint64_t> copiesInMirror{0};
std::atomic<std::uint64_t> copiesBesideMirror{0};
std::atomic<std::uint64_t> storesThroughImports{0};
std::atomic<std::uint64_t> storesRewrittenByCpu{0};

std::atomic<std::uint64_t> storeLandings{0};
std::atomic<std::uint64_t> storeLandingNanoseconds{0};
std::atomic<std::uint64_t> storeLandingMaxNanoseconds{0};

struct ArgumentTally {
    std::uint64_t draws = 0;
    std::uint64_t elements = 0;
};

std::mutex existingPacketMutex;
std::map<std::uint64_t, std::uint64_t> existingPackets;

std::mutex argumentCensusMutex;
std::map<std::uint64_t, ArgumentTally> argumentCensus;

std::atomic<std::uint64_t> flipsPresentedFromRecords{0};

// Frame story: one written range of a draw or dispatch, with up to four images it samples.
void storyWrite(StoryWriter kind, const Resolve::ResolvedDraw& work, std::uint64_t address, std::uint64_t bytes, bool counts) {
    std::uint64_t sources[4];
    std::uint32_t count = 0;
    for (std::size_t index = work.imageBegin; index < work.uses.size() && count < 4; ++index) {
        if (!work.uses[index].write && work.uses[index].size != 0) sources[count++] = work.uses[index].address;
    }
    const auto program = work.stages.empty() ? 0 : work.stages.back().program.codeAddress;
    StoryWrite_nid_no_patch(kind, address, bytes, program, sources, count, counts);
}

struct BatchLandings {
    std::atomic<std::uint64_t> pending{0};
    std::atomic<std::uint64_t> scheduled{0};
    std::atomic<std::uint64_t> ran{0};
    std::atomic<std::uint64_t> landedBytes{0};
    std::atomic<std::uint64_t> retried{0};
    std::mutex retryMutex;
    std::vector<KnownWrite> retry;
};

BatchLandings& batchLandings() {
    static auto& landings = *new BatchLandings();
    return landings;
}

bool landsInCompletions() {
    return ResidencyService::Get().ReadsOffGpuMutex();
}

}

}

#endif
