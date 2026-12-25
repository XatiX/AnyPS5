#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/Rectangles.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DepthSurface.hpp"
#include "prx/libSceAgcDriver/Unified/include/LanePlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordPlans.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Execution/include/WorkerSampler.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/HostStall.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Sampler.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/Refill.hpp"
#include "prx/libSceAgcDriver/Unified/include/SlotPatch.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include "prx/libSceAgcDriver/Unified/include/BuildBudget.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableResolutions.hpp"
#include "prx/libSceAgcDriver/Unified/include/Targets.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanHeap.hpp"
#include "prx/libSceAgcDriver/Unified/include/StageCosts.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include "Optimization/ShaderStageInputInfo.hpp"
#include "ImageTableAbi.hpp"
#include "Recompiler.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace AgcDriver::Unified::Resolve {

namespace {

std::shared_ptr<const Tables::Mirror> servedTableMap() {
    static const auto map = [] {
        auto mirror = std::make_shared<Tables::Mirror>();
        mirror->id = ~std::uint64_t{0} - 1u;
        mirror->lineage = mirror->id;
        const std::vector<std::uint32_t> header(ShaderRecompiler::ImageTableAbi::HeaderWords, 0u);
        mirror->map = Tables::MirrorMap(header, {});
        return std::shared_ptr<const Tables::Mirror>(std::move(mirror));
    }();
    return map;
}

constexpr std::uint32_t StorageShapes = 7u;
constexpr std::uint32_t Image1DShape = 0u;
constexpr std::uint32_t Image1DArrayShape = 1u;
constexpr std::uint32_t Image2DShape = 2u;
constexpr std::uint32_t Image2DArrayShape = 3u;
constexpr std::uint32_t MultisampleShape = 4u;
constexpr std::uint32_t MultisampleArrayShape = 5u;
constexpr std::uint32_t Image3DShape = 6u;

bool storageShapeRecords() {
    static const bool records = [] {
        const char* value = std::getenv("APS5_RECODE_STORAGE_SHAPE_RECORDS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return records;
}

bool recordStorageShape(std::uint32_t shape) {
    return shape == Image1DShape || shape == Image1DArrayShape || shape == Image2DShape || shape == Image2DArrayShape || (shape == Image3DShape && storageShapeRecords());
}

bool recordStorageAtomics(const Heap::SlotRequest& request) {
    namespace Flag = Heap::RequestFlag;
    if ((request.flags & Flag::Atomic64) == 0u) return (request.flags & Flag::Atomic) == 0u || storageShapeRecords();
    constexpr auto wide2D = Heap::LastSampledKind + 1u + 3u * StorageShapes + Image2DShape;
    if (!storageShapeRecords() || request.resource == Heap::NoSlot || request.kind != wide2D ||
        request.flags != (Flag::Storage | Flag::Written | Flag::Atomic64)) return false;
    const auto decoded = Graphics::TryDecodeTextureResource(request.words);
    return !decoded.rejection && Images::Atomic64Resource(decoded.resource);
}

Images::StorageShape storageShapeOf(std::uint32_t shape) {
    if (shape == Image1DShape) return Images::StorageShape::Line;
    if (shape == Image1DArrayShape) return Images::StorageShape::LineArray;
    return shape == Image3DShape ? Images::StorageShape::Volume : shape == Image2DArrayShape ? Images::StorageShape::Array : Images::StorageShape::Flat;
}

enum class DispatchRoute : std::uint8_t { None, Graphics, Compute, All };

DispatchRoute dispatchRoute() {
    static const DispatchRoute route = [] {
        if (Record::RecordActive()) return DispatchRoute::All;
        const auto* value = RouteValue("APS5_RECODE_DISPATCH");
        if (value == nullptr) return DispatchRoute::None;
        const std::string_view text(value);
        if (text == "1") return DispatchRoute::Graphics;
        if (text == "compute") return DispatchRoute::Compute;
        if (text == "all") return DispatchRoute::All;
        return DispatchRoute::None;
    }();
    return route;
}

bool dispatchesRouted() {
    return dispatchRoute() != DispatchRoute::None;
}

bool routesQueue(std::uint32_t queue) {
    const auto route = dispatchRoute();
    if (route == DispatchRoute::All) return true;
    return queue == 0u ? route == DispatchRoute::Graphics : route == DispatchRoute::Compute;
}

bool imagesRouted() {
    static const bool enabled = [] {
        const auto* value = RouteValue("APS5_RECODE_IMAGES");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

}

bool SampledRecordsAll() {
    static const bool all = [] {
        const char* value = std::getenv("APS5_RECODE_SAMPLED_RECORDS_ALL");
        return value == nullptr || (std::string_view(value) != "gpu" && std::string_view(value) != "0");
    }();
    return all;
}

bool SampledRecordFor(std::uint64_t address, std::uint64_t bytes) {
    static const bool gpu = [] {
        const char* value = std::getenv("APS5_RECODE_SAMPLED_RECORDS_ALL");
        return value != nullptr && std::string_view(value) == "gpu";
    }();
    return SampledRecordsAll() || (gpu && MemoryCore::Get().Pages().GpuWrittenIn(address, bytes));
}

namespace {


enum SampledClass : std::size_t { SampledView, SampledCopy, SampledSnapshot, SampledClassCount };

SampledClass sampledClass(const Graphics::Texture& texture) {
    if (texture.CopyKind() != Graphics::Texture::PerUseCopy::None) return SampledCopy;
    return texture.ViewsStorageImage() ? SampledView : SampledSnapshot;
}

VkImageViewType wantedViewType(std::uint32_t kind) {
    constexpr std::array<VkImageViewType, 7> types{VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_3D};
    return types[(kind - ShaderRecompiler::RuntimeAbi::FirstImageBinding) % types.size()];
}

enum SampledChoice : std::size_t { ChoicePlain, ChoiceFirstLayer, ChoiceArray, ChoiceMismatch, ChoiceCount };

bool choosesViews() {
    static const bool chooses = std::getenv("APS5_RECODE_PLAIN_VIEWS") == nullptr;
    return chooses;
}

VkImageView sampledView(const Graphics::Texture& texture, std::uint32_t kind, SampledChoice& choice) {
    const auto wanted = wantedViewType(kind);
    choice = ChoicePlain;
    if (texture.SampledViewRange(false).type == wanted) return texture.View();
    choice = ChoiceMismatch;
    if (!choosesViews()) return texture.View();
    if (wanted == VK_IMAGE_VIEW_TYPE_2D && texture.FirstLayerView() != VK_NULL_HANDLE && texture.SampledViewRange(true).type == wanted) {
        choice = ChoiceFirstLayer;
        return texture.FirstLayerView();
    }
    if (wanted == VK_IMAGE_VIEW_TYPE_2D_ARRAY && texture.HasArrayView()) {
        choice = ChoiceArray;
        return texture.ArrayView();
    }
    return texture.View();
}

void noteViewMismatch(const Graphics::Texture& texture, const Heap::SlotRequest& request) {
    char text[96];
    std::snprintf(text, sizeof(text), "slot wants view type %d, the cache texture has %d", static_cast<int>(wantedViewType(request.kind)), static_cast<int>(texture.SampledViewRange(false).type));
    Downgrades::NoteCurrent(Downgrades::Kind::ViewMismatch, request.kind, text);
}

bool memoizesTables() {
    static const bool enabled = std::getenv("APS5_RECODE_NO_TABLE_MEMO") == nullptr;
    return enabled;
}

constexpr std::uint64_t FastSweepMisses = 4096;

bool fastStagesEnabled() {
    static const bool on = std::getenv("APS5_RECODE_NO_FAST_STAGE") == nullptr;
    return on;
}

struct Totals {
    std::uint64_t draws = 0;
    std::uint64_t resolved = 0;
    std::uint64_t refused = 0;
    std::uint64_t noDevice = 0;
    std::uint64_t stages = 0;
    std::uint64_t slots = 0;
    std::uint64_t programNanoseconds = 0;
    std::uint64_t slotNanoseconds = 0;
    std::uint64_t bufferNanoseconds = 0;
    std::uint64_t requestNanoseconds = 0;
    std::uint64_t fillNanoseconds = 0;
    std::uint64_t tableNanoseconds = 0;
    std::uint64_t mirrorNanoseconds = 0;
    std::uint64_t tableMissNanoseconds = 0;
    std::uint64_t tableMisses = 0;
    std::uint64_t mirrorUnchangedNanoseconds = 0;
    std::uint64_t mirrorInPlaceNanoseconds = 0;
    std::uint64_t layoutNanoseconds = 0;
    std::uint64_t lockBusy = 0;
    std::uint64_t uses = 0;
    std::uint64_t incomplete = 0;
    std::uint64_t indirect = 0;
    std::uint64_t targetUses = 0;
    std::uint64_t bufferUses = 0;
    std::uint64_t imageUses = 0;
    std::uint64_t placeholderDraws = 0;
    std::uint64_t tableStages = 0;
    std::uint64_t tableUses = 0;
    std::uint64_t tableTargetHolds = 0;
    std::uint64_t tablePlaceholders = 0;
    std::uint64_t surfaceRefusals = 0;
    std::uint64_t templateMismatches = 0;
    std::uint64_t fastStageHits = 0;
    std::uint64_t fastStageMisses = 0;
    std::array<std::uint64_t, 8> fastStageWhy{};
    const char* templateMismatch = nullptr;
    Bindings::SourceCounts sources;
    std::map<std::string, std::uint64_t> reasons;
    std::array<std::uint64_t, PhaseCount> phases{};
};

struct ResolveInput {
    std::shared_ptr<const QueueState> state;
    std::shared_ptr<const DriverDetail::Submission> held;
    const DriverDetail::Submission* submission = nullptr;
    std::vector<OperationGuard> ownedGuards;
    const std::vector<OperationGuard>* guards = nullptr;
    std::span<const PatchWord> patch;
    std::vector<PatchWord> ownedPatch;
    bool patchOwned = false;
    const Pm4::DrawParameters* decodedDraw = nullptr;
    std::optional<Pm4::DrawParameters> ownedDecodedDraw;

    [[nodiscard]] const QueueState& Live() const { return *state; }
    [[nodiscard]] const DriverDetail::Submission* CurrentSubmission() const { return submission; }
    [[nodiscard]] const std::shared_ptr<const DriverDetail::Submission>& Held() const { return held; }
    [[nodiscard]] const std::vector<OperationGuard>& Guards() const { return guards != nullptr ? *guards : ownedGuards; }
    [[nodiscard]] std::span<const PatchWord> Patch() const { return patchOwned ? std::span<const PatchWord>(ownedPatch) : patch; }
    [[nodiscard]] const Pm4::DrawParameters* DecodedDraw() const { return ownedDecodedDraw.has_value() ? &*ownedDecodedDraw : decodedDraw; }
};

bool plansOperation(const Operation& operation) {
    return Plans::Enabled() && (IsDraw(operation.kind) || IsDispatch(operation.kind));
}

ResolveInput viewOf(const DecodeState& state, const Operation& operation) {
    ResolveInput input;
    input.state = std::shared_ptr<const QueueState>(std::shared_ptr<const QueueState>{}, &state.Live());
    input.held = state.Held();
    input.submission = state.CurrentSubmission();
    input.guards = &state.Guards();
    input.decodedDraw = state.LastDrawParameters(operation.sequence);
    if (plansOperation(operation)) input.patch = state.Patch(operation);
    return input;
}

ResolveInput copyOf(const DecodeState& state, const Operation& operation) {
    ResolveInput input;
    input.state = std::make_shared<const QueueState>(state.Live());
    input.held = state.Held();
    input.submission = state.CurrentSubmission();
    input.ownedGuards = state.Guards();
    if (const auto* draw = state.LastDrawParameters(operation.sequence); draw != nullptr) input.ownedDecodedDraw = *draw;
    if (plansOperation(operation)) {
        const auto patch = state.Patch(operation);
        input.ownedPatch.assign(patch.begin(), patch.end());
        input.patchOwned = true;
    }
    return input;
}

struct PendingWriter {
    std::uint32_t queue = 0;
    std::uint64_t submission = 0;
    std::uint32_t packetOffset = 0;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
};

struct QueueWrites {
    std::deque<PendingWriter> entries;
    std::deque<PendingWriter> large;
    std::unordered_map<std::uint64_t, std::uint32_t> pages;
};

struct PendingWriters {
    static constexpr std::size_t Bound = 4096;
    static constexpr std::size_t CapturedBound = 512;
    static constexpr std::uint64_t CapturedGrain = 0x10000;
    static constexpr std::uint64_t LargeBytes = std::uint64_t{16} << 20u;
    SrwMutex mutex;
    std::deque<PendingWriter> writers;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> captured;
    std::map<std::uint32_t, QueueWrites> queues;
    std::atomic<std::uint64_t> waits{0};
    std::atomic<std::uint64_t> timeouts{0};
    std::atomic<std::uint64_t> hazards{0};
};

PendingWriters& pendingWriters() {
    static auto& writers = *new PendingWriters();
    return writers;
}

bool tracksWriters() {
    static const bool tracks = std::getenv("APS5_RECODE_SETTLE_CAPTURE") != nullptr && Loop::OwnsLoop();
    return tracks;
}

FastTlsScalar resolvingQueueTls;

std::uint32_t currentResolvingQueue() noexcept {
    return static_cast<std::uint32_t>(resolvingQueueTls.Get() ^ ~std::uint64_t{0});
}

void setResolvingQueue(std::uint32_t queue) noexcept {
    resolvingQueueTls.Get() = static_cast<std::uint64_t>(queue) ^ ~std::uint64_t{0};
}

bool capturedOverlaps(const PendingWriters& all, std::uint64_t begin, std::uint64_t end) {
    return std::ranges::any_of(all.captured, [&](const auto& range) { return range.first < end && begin < range.second; });
}

bool passed(const PendingWriter& writer) {
    return Loop::Passed(writer.queue, writer.submission, writer.packetOffset);
}

void pruneQueueWrites(QueueWrites& writes) {
    while (!writes.entries.empty() && passed(writes.entries.front())) {
        const auto& entry = writes.entries.front();
        for (auto page = entry.begin / PendingWriters::CapturedGrain; page * PendingWriters::CapturedGrain < entry.end; ++page) {
            if (const auto found = writes.pages.find(page); found != writes.pages.end() && --found->second == 0u) writes.pages.erase(found);
        }
        writes.entries.pop_front();
    }
    while (!writes.large.empty() && passed(writes.large.front())) writes.large.pop_front();
}

bool censusesRepeats() {
    static const bool on = std::getenv("APS5_RECODE_REPEAT_CENSUS") != nullptr;
    return on;
}

bool censusesSegments() {
    static const bool on = std::getenv("APS5_RECODE_SEGMENT_CENSUS") != nullptr;
    return on;
}

struct SegmentCensus {
    struct Run {
        std::uint64_t programs = 0;
        std::uint64_t images = 0;
        std::uint32_t ops = 0;
        std::uint32_t dispatches = 0;
    };
    static constexpr std::size_t Sizes = 5;
    SrwMutex mutex;
    std::unordered_map<std::uint32_t, Run> open;
    std::array<std::unordered_map<std::uint64_t, std::uint32_t>, 2> now;
    std::array<std::unordered_map<std::uint64_t, std::uint32_t>, 2> before;
    bool haveBefore = false;
    std::uint64_t frames = 0;
    std::uint64_t runs = 0;
    std::uint64_t ops = 0;
    std::uint64_t dispatches = 0;
    std::array<std::uint64_t, 2> matchedOps{};
    std::array<std::uint64_t, 2> matchedDispatches{};
    std::array<std::uint64_t, Sizes> opsBySize{};
    std::uint32_t largest = 0;
    std::chrono::steady_clock::time_point reported = std::chrono::steady_clock::now();
};

SegmentCensus& segmentCensus() {
    static auto& census = *new SegmentCensus();
    return census;
}

struct RepeatCensus {
    static constexpr std::size_t Levels = 7;
    static constexpr std::size_t Depth = 4;
    SrwMutex mutex;
    std::size_t framesHeld = 0;
    std::array<std::unordered_map<std::uint64_t, std::uint32_t>, Levels> now;
    std::array<std::array<std::unordered_map<std::uint64_t, std::uint32_t>, Levels>, Depth> before;
    std::array<std::array<std::uint64_t, Levels>, 2> last{};
    std::array<std::array<std::uint64_t, Levels>, 2> recent{};
    std::array<std::uint64_t, 2> counted{};
    std::uint64_t frames = 0;
    std::uint64_t sizes = 0;
    std::uint64_t tracedProgram = 0;
    bool tracedThisFrame = false;
    std::deque<std::vector<std::uint64_t>> traced;
    std::chrono::steady_clock::time_point reported = std::chrono::steady_clock::now();
};

RepeatCensus& repeatCensus() {
    static auto& census = *new RepeatCensus();
    return census;
}

std::uint64_t mixRepeat(std::uint64_t hash, std::uint64_t value) {
    hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    return hash * 0xbf58476d1ce4e5b9ull;
}

void closeSegment(SegmentCensus& census, SegmentCensus::Run& run) {
    if (run.ops == 0u) return;
    census.runs++;
    census.ops += run.ops;
    census.dispatches += run.dispatches;
    census.largest = std::max(census.largest, run.ops);
    const std::size_t size = run.ops == 1u ? 0u : run.ops < 8u ? 1u : run.ops < 32u ? 2u : run.ops < 128u ? 3u : 4u;
    census.opsBySize[size] += run.ops;
    const std::array<std::uint64_t, 2> keys{mixRepeat(run.programs, run.ops), mixRepeat(run.images, run.ops)};
    for (std::size_t level = 0; level < 2u; ++level) {
        census.now[level][keys[level]]++;
        if (!census.haveBefore) continue;
        auto& previous = census.before[level];
        if (const auto found = previous.find(keys[level]); found != previous.end()) {
            census.matchedOps[level] += run.ops;
            census.matchedDispatches[level] += run.dispatches;
            if (--found->second == 0u) previous.erase(found);
        }
    }
    run = {};
}

void noteSegmentOp(const Operation& operation, std::uint64_t programs, std::uint64_t images) {
    auto& census = segmentCensus();
    std::lock_guard lock(census.mutex);
    auto& run = census.open[operation.queue];
    if (run.ops == 0u) {
        run.programs = operation.queue + 1u;
        run.images = operation.queue + 1u;
    }
    run.programs = mixRepeat(run.programs, programs);
    run.images = mixRepeat(run.images, images);
    run.ops++;
    if (IsDispatch(operation.kind)) run.dispatches++;
}

void reportSegments(SegmentCensus& census) {
    const auto clock = std::chrono::steady_clock::now();
    if (clock - census.reported < std::chrono::seconds(10) || census.frames == 0u || census.ops == 0u) return;
    census.reported = clock;
    const auto frames = static_cast<double>(census.frames);
    const auto share = [](std::uint64_t part, std::uint64_t whole) { return whole != 0u ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0; };
    std::fprintf(stderr, "[recode-segments] (10 s, %llu frames) runs between sync points %.1f a frame, operations %.1f a frame (dispatches %.1f), largest run %u; operations in runs equal to a run of the frame before: programs %.1f %% (dispatches %.1f %%), + images %.1f %% (dispatches %.1f %%); operations by run size 1 / 2-7 / 8-31 / 32-127 / 128+: %.1f / %.1f / %.1f / %.1f / %.1f %%\n",
                 static_cast<unsigned long long>(census.frames), static_cast<double>(census.runs) / frames, static_cast<double>(census.ops) / frames, static_cast<double>(census.dispatches) / frames, census.largest,
                 share(census.matchedOps[0], census.ops), share(census.matchedDispatches[0], census.dispatches), share(census.matchedOps[1], census.ops), share(census.matchedDispatches[1], census.dispatches),
                 share(census.opsBySize[0], census.ops), share(census.opsBySize[1], census.ops), share(census.opsBySize[2], census.ops), share(census.opsBySize[3], census.ops), share(census.opsBySize[4], census.ops));
    census.frames = 0;
    census.runs = 0;
    census.ops = 0;
    census.dispatches = 0;
    census.matchedOps = {};
    census.matchedDispatches = {};
    census.opsBySize = {};
    census.largest = 0;
}

void noteSegmentCut(const Operation& operation) {
    if (!censusesSegments() || IsDraw(operation.kind) || IsDispatch(operation.kind) || operation.kind == OpKind::Marker) return;
    auto& census = segmentCensus();
    std::lock_guard lock(census.mutex);
    if (const auto found = census.open.find(operation.queue); found != census.open.end()) closeSegment(census, found->second);
    if (operation.kind != OpKind::Flip) return;
    for (auto& [queue, run] : census.open) closeSegment(census, run);
    census.before = std::move(census.now);
    for (auto& level : census.now) level.clear();
    census.haveBefore = true;
    census.frames++;
    reportSegments(census);
}

void noteRepeatFrame() {
    if (!censusesRepeats()) return;
    auto& census = repeatCensus();
    std::lock_guard lock(census.mutex);
    if (census.now[0].empty()) return;
    for (std::size_t depth = RepeatCensus::Depth - 1u; depth > 0u; --depth) census.before[depth] = std::move(census.before[depth - 1u]);
    census.before[0] = std::move(census.now);
    for (auto& level : census.now) level.clear();
    census.framesHeld = std::min(census.framesHeld + 1u, RepeatCensus::Depth);
    census.frames++;
    census.tracedThisFrame = false;
}

void noteRepeat(const Operation& operation, const ResolvedDraw* resolved) {
    if (resolved == nullptr || (!censusesRepeats() && !censusesSegments())) return;
    const auto kind = IsDispatch(operation.kind) ? 1u : 0u;
    std::array<std::uint64_t, RepeatCensus::Levels> hashes{};
    std::uint64_t hash = kind + 1u;
    for (const auto& stage : resolved->stages) {
        hash = mixRepeat(hash, stage.program.codeAddress);
        hash = mixRepeat(hash, reinterpret_cast<std::uintptr_t>(stage.program.variant.get()));
    }
    hashes[0] = hash;
    for (const auto& stage : resolved->stages) {
        for (const auto& image : stage.deferredImages) {
            hash = mixRepeat(hash, image.index);
            hash = mixRepeat(hash, image.request.flags);
            for (const auto word : image.request.words) hash = mixRepeat(hash, word);
        }
    }
    hashes[1] = hash;
    if (censusesSegments()) noteSegmentOp(operation, hashes[0], hashes[1]);
    if (!censusesRepeats()) return;
    std::uint64_t sizes = hash;
    std::uint64_t layout = hash;
    std::uint64_t first = 0;
    bool haveFirst = false;
    for (const auto& stage : resolved->stages) {
        for (const auto& known : stage.knownBuffers) {
            sizes = mixRepeat(sizes, known.bytes);
            if (!haveFirst) {
                first = known.address;
                haveFirst = true;
            }
            layout = mixRepeat(layout, known.address - first);
            layout = mixRepeat(layout, known.bytes);
        }
    }
    hashes[2] = sizes;
    hashes[3] = layout;
    for (const auto& stage : resolved->stages) {
        for (const auto& known : stage.knownBuffers) {
            hash = mixRepeat(hash, known.address);
            hash = mixRepeat(hash, known.bytes);
        }
    }
    hashes[4] = hash;
    for (const auto& use : resolved->uses) {
        hash = mixRepeat(hash, use.address);
        hash = mixRepeat(hash, use.size * 2u + (use.write ? 1u : 0u));
    }
    hashes[5] = hash;
    std::uint64_t bytes = 0;
    for (const auto& stage : resolved->stages) {
        for (const auto slot : stage.slots) hash = mixRepeat(hash, slot);
        const auto& push = stage.program.words.pushConstants;
        bytes += push.size();
        for (std::size_t at = 0; at < push.size(); at += 8u) {
            std::uint64_t value = 0;
            std::memcpy(&value, push.data() + at, std::min<std::size_t>(8u, push.size() - at));
            hash = mixRepeat(hash, value);
        }
        for (const auto& [binding, words] : stage.program.words.bindings) {
            hash = mixRepeat(hash, binding);
            bytes += words.size() * sizeof(std::uint32_t);
            for (const auto word : words) hash = mixRepeat(hash, word);
        }
    }
    hashes[6] = hash;
    auto& census = repeatCensus();
    std::lock_guard lock(census.mutex);
    for (std::size_t level = 0; level < RepeatCensus::Levels; ++level) census.now[level][hashes[level]]++;
    if (!resolved->stages.empty() && !census.tracedThisFrame) {
        const auto& stage = resolved->stages.back();
        if (census.tracedProgram == 0u && stage.knownBuffers.size() >= 2u) census.tracedProgram = stage.program.codeAddress;
        if (stage.program.codeAddress == census.tracedProgram) {
            std::vector<std::uint64_t> addresses;
            for (const auto& known : stage.knownBuffers) {
                if (addresses.size() < 4u) addresses.push_back(known.address);
            }
            census.traced.push_back(std::move(addresses));
            if (census.traced.size() > 6u) census.traced.pop_front();
            census.tracedThisFrame = true;
        }
    }
    if (census.framesHeld != 0u) {
        census.counted[kind]++;
        census.sizes += bytes;
        for (std::size_t level = 0; level < RepeatCensus::Levels; ++level) {
            auto& previous = census.before[0][level];
            if (const auto found = previous.find(hashes[level]); found != previous.end()) {
                census.last[kind][level]++;
                if (--found->second == 0u) previous.erase(found);
                census.recent[kind][level]++;
                continue;
            }
            for (std::size_t depth = 1; depth < census.framesHeld; ++depth) {
                if (census.before[depth][level].contains(hashes[level])) {
                    census.recent[kind][level]++;
                    break;
                }
            }
        }
    }
    const auto clock = std::chrono::steady_clock::now();
    if (clock - census.reported < std::chrono::seconds(10)) return;
    census.reported = clock;
    const auto share = [](std::uint64_t part, std::uint64_t whole) { return whole != 0u ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0; };
    static const char* const names[] = {"programs", "+ images", "+ known buffer sizes", "+ known buffer layout", "+ known buffer addresses", "+ uses", "+ slots and constants"};
    std::string line;
    for (std::size_t kindIndex = 0; kindIndex < 2u; ++kindIndex) {
        char part[128];
        std::snprintf(part, sizeof(part), "%s%s %llu:", kindIndex == 0u ? "" : "; ", kindIndex == 0u ? "draws" : "dispatches", static_cast<unsigned long long>(census.counted[kindIndex]));
        line += part;
        for (std::size_t level = 0; level < RepeatCensus::Levels; ++level) {
            std::snprintf(part, sizeof(part), "%s %s %.1f/%.1f %%", level == 0u ? "" : ",", names[level], share(census.last[kindIndex][level], census.counted[kindIndex]), share(census.recent[kindIndex][level], census.counted[kindIndex]));
            line += part;
        }
    }
    std::fprintf(stderr, "[recode-repeat] (10 s, %llu frames; equal to an operation of the frame before / of one of the last %zu frames) %s; constant bytes %.0f an operation\n", static_cast<unsigned long long>(census.frames), RepeatCensus::Depth, line.c_str(),
                 census.counted[0] + census.counted[1] != 0u ? static_cast<double>(census.sizes) / static_cast<double>(census.counted[0] + census.counted[1]) : 0.0);
    std::string trace;
    for (const auto& addresses : census.traced) {
        trace += " [";
        for (const auto address : addresses) {
            char word[24];
            std::snprintf(word, sizeof(word), " 0x%llx", static_cast<unsigned long long>(address));
            trace += word;
        }
        trace += " ]";
    }
    std::fprintf(stderr, "[recode-repeat] first known buffers of program %016llx's first operation in each of the last frames:%s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(census.tracedProgram)), trace.c_str());
    census.counted = {};
    census.last = {};
    census.recent = {};
    census.frames = 0;
    census.sizes = 0;
}

void dropTableUpdates(const Operation& operation, const ResolvedDraw& resolved) {
    const auto program = resolved.stages.empty() ? 0u : resolved.stages.back().program.codeAddress;
    for (const auto& use : resolved.uses) {
        if (use.write) TableUpdates::NoteWrite({operation.queue, operation.submission, operation.packetOffset}, use.address, use.size, program);
    }
}

void noteWriters(const Operation& operation, const ResolvedDraw* resolved) {
    noteRepeat(operation, resolved);
    if (resolved != nullptr) dropTableUpdates(operation, *resolved);
    if (resolved == nullptr || !tracksWriters()) return;
    auto& all = pendingWriters();
    std::lock_guard lock(all.mutex);
    auto& writes = all.queues[operation.queue];
    pruneQueueWrites(writes);
    if (!all.captured.empty()) std::erase_if(all.writers, passed);
    for (const auto& use : resolved->uses) {
        if (!use.write || use.size == 0u) continue;
        const PendingWriter writer{operation.queue, operation.submission, operation.packetOffset, use.address, use.address + use.size};
        if (use.size > PendingWriters::LargeBytes) {
            if (writes.large.size() < PendingWriters::Bound) writes.large.push_back(writer);
        } else if (writes.entries.size() < PendingWriters::Bound) {
            writes.entries.push_back(writer);
            for (auto page = writer.begin / PendingWriters::CapturedGrain; page * PendingWriters::CapturedGrain < writer.end; ++page) ++writes.pages[page];
        }
        if (!capturedOverlaps(all, writer.begin, writer.end)) continue;
        if (all.writers.size() >= PendingWriters::Bound) all.writers.pop_front();
        all.writers.push_back(writer);
    }
}

struct LaneWatch {
    std::atomic<const char*> stage{"idle"};
    std::atomic<std::uint64_t> submission{0};
    std::atomic<std::uint32_t> offset{0};
    std::atomic<std::uint32_t> kind{0};
    std::atomic<std::uint32_t> queue{~0u};
    std::atomic<std::int64_t> since{0};
    std::array<std::atomic<const char*>, 16> stageNames{};
    std::array<std::atomic<std::uint64_t>, 16> stageNanoseconds{};
};

bool timesLaneStages() {
    static const bool on = std::getenv("APS5_RECODE_LANE_LAG") != nullptr;
    return on;
}

std::array<LaneWatch, 8>& laneWatches() {
    static std::array<LaneWatch, 8> watches;
    return watches;
}

std::int64_t watchNow() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

LaneWatch& laneWatch(std::uint32_t queue) {
    return laneWatches()[(queue >> 3u) & 7u];
}

const char* swapLaneStage(std::uint32_t queue, const char* stage) {
    auto& watch = laneWatch(queue);
    watch.queue.store(queue, std::memory_order_relaxed);
    const auto now = watchNow();
    const auto before = watch.since.exchange(now, std::memory_order_relaxed);
    const char* previous = watch.stage.exchange(stage, std::memory_order_relaxed);
    if (timesLaneStages() && before != 0) {
        for (std::size_t slot = 0; slot < watch.stageNames.size(); ++slot) {
            const char* name = watch.stageNames[slot].load(std::memory_order_relaxed);
            if (name == nullptr) {
                watch.stageNames[slot].store(previous, std::memory_order_relaxed);
                name = previous;
            }
            if (name != previous) continue;
            watch.stageNanoseconds[slot].fetch_add(static_cast<std::uint64_t>(now - before), std::memory_order_relaxed);
            break;
        }
    }
    return previous;
}

class LaneStage {
public:
    LaneStage(std::uint32_t queue, const char* stage) : queue(queue), previous(swapLaneStage(queue, stage)) {}
    ~LaneStage() { swapLaneStage(queue, previous); }
    LaneStage(const LaneStage&) = delete;
    LaneStage& operator=(const LaneStage&) = delete;

private:
    std::uint32_t queue;
    const char* previous;
};

void waitCapturedWriters(std::uint32_t queue) {
    if (!tracksWriters()) return;
    auto& all = pendingWriters();
    std::vector<PendingWriter> due;
    {
        std::lock_guard lock(all.mutex);
        std::erase_if(all.writers, [](const PendingWriter& writer) { return Loop::Passed(writer.queue, writer.submission, writer.packetOffset); });
        std::ranges::copy_if(all.writers, std::back_inserter(due), [&](const PendingWriter& writer) { return writer.queue == queue; });
    }
    const LaneStage watched(queue, "awaiting captured writers");
    for (const auto& writer : due) {
        all.waits.fetch_add(1, std::memory_order_relaxed);
        if (Loop::WaitPassed(writer.queue, writer.submission, writer.packetOffset, std::chrono::milliseconds(2000))) continue;
        if (all.timeouts.fetch_add(1, std::memory_order_relaxed) < 20u) std::fprintf(stderr, "[recode-capture-writer] waited 2 s for queue 0x%x submission %llu offset %u (writes 0x%llx+0x%llx) to be recorded\n", writer.queue, static_cast<unsigned long long>(writer.submission), writer.packetOffset, static_cast<unsigned long long>(writer.begin), static_cast<unsigned long long>(writer.end - writer.begin));
        std::lock_guard lock(all.mutex);
        std::erase_if(all.writers, [&](const PendingWriter& held) { return held.queue == writer.queue && held.submission == writer.submission && held.packetOffset == writer.packetOffset; });
    }
}

bool parallelResolveEnabled() {
    static const bool on = std::getenv("APS5_RECODE_SERIAL_RESOLVE") == nullptr;
    return on;
}

void copyBuildState(QueueState& into, const QueueState& live) {
    static const bool full = std::getenv("APS5_RECODE_FULL_BUILD_STATE") != nullptr;
    if (full) {
        into = live;
        return;
    }
    into.shader = live.shader;
    into.context = live.context;
    into.userConfig = live.userConfig;
    into.indexBase = live.indexBase;
    into.drawIndirectBase = live.drawIndirectBase;
    into.dispatchIndirectBase = live.dispatchIndirectBase;
    into.indexBufferSize = live.indexBufferSize;
    into.indexType = live.indexType;
    into.instanceCount = live.instanceCount;
    into.predication = live.predication;
    into.sampleDumpBlocks = live.sampleDumpBlocks;
    into.splitRenderExtent = live.splitRenderExtent;
    into.splitPrepare = live.splitPrepare;
}

bool tracesLaneWaits() {
    static const bool on = std::getenv("APS5_RECODE_TRACE_LANE_WAITS") != nullptr;
    return on;
}

bool poolsDispatches() {
    static const bool on = std::getenv("APS5_RECODE_NO_POOL_DISPATCHES") == nullptr;
    return on;
}

bool workerCommits() {
    static const bool on = std::getenv("APS5_RECODE_NO_WORKER_COMMIT") == nullptr;
    return on;
}

std::size_t pendingLimit() {
    static const std::size_t limit = [] {
        const char* value = std::getenv("APS5_RECODE_PENDING_LIMIT");
        const auto parsed = value != nullptr ? std::strtoull(value, nullptr, 10) : 0ull;
        return parsed != 0ull ? static_cast<std::size_t>(parsed) : std::size_t{24};
    }();
    return limit;
}

std::size_t poolWorkers() {
    static const std::size_t workers = [] {
        const char* value = std::getenv("APS5_RECODE_POOL_WORKERS");
        const auto defaultWorkers = std::clamp<unsigned long long>(std::thread::hardware_concurrency() / 2u, 4ull, 8ull);
        const auto parsed = value == nullptr || *value == '\0' ? defaultWorkers : std::strtoull(value, nullptr, 10);
        return static_cast<std::size_t>(std::clamp<unsigned long long>(parsed, 1ull, 16ull));
    }();
    return workers;
}

bool checksParallelBuilds() {
    static const bool on = std::getenv("APS5_RECODE_PARALLEL_CHECK") != nullptr;
    return on;
}

bool tracksQueueLoad() {
    static const bool on = std::getenv("APS5_RECODE_RESOLVE_QUEUES") != nullptr;
    return on;
}

struct QueueLoad {
    static constexpr std::size_t Slots = 8;
    struct Slot {
        std::atomic<std::uint32_t> queue{0};
        std::atomic<std::uint64_t> operations{0};
        std::atomic<std::uint64_t> dispatches{0};
        std::atomic<std::uint64_t> waitNanoseconds{0};
        std::atomic<std::uint64_t> heldNanoseconds{0};
    };
    std::array<Slot, Slots> slots;
    std::atomic<std::int64_t> reported{0};
};

QueueLoad& queueLoad() {
    static auto& held = *new QueueLoad();
    return held;
}

void reportQueueLoad(std::chrono::steady_clock::time_point now) {
    auto& load = queueLoad();
    const auto ticks = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    auto last = load.reported.load(std::memory_order_relaxed);
    if (last == 0) {
        load.reported.compare_exchange_strong(last, ticks, std::memory_order_relaxed);
        return;
    }
    if (ticks - last < 10000 || !load.reported.compare_exchange_strong(last, ticks, std::memory_order_relaxed)) return;
    std::string line = "[recode-resolve-queues] (10 s) per queue: operations (dispatches), resolver lock wait and held ms:";
    for (auto& slot : load.slots) {
        const auto operations = slot.operations.exchange(0, std::memory_order_relaxed);
        const auto dispatches = slot.dispatches.exchange(0, std::memory_order_relaxed);
        const auto wait = slot.waitNanoseconds.exchange(0, std::memory_order_relaxed);
        const auto held = slot.heldNanoseconds.exchange(0, std::memory_order_relaxed);
        if (operations == 0u) continue;
        char text[160];
        std::snprintf(text, sizeof(text), " 0x%x %llu (%llu), wait %.0f, held %.0f;", slot.queue.load(std::memory_order_relaxed), static_cast<unsigned long long>(operations), static_cast<unsigned long long>(dispatches), static_cast<double>(wait) / 1e6, static_cast<double>(held) / 1e6);
        line += text;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
}

class QueueLoadScope {
public:
    QueueLoadScope(std::uint32_t queue, bool dispatch, std::chrono::steady_clock::time_point waitStarted) : queue(queue), dispatch(dispatch), waitStarted(waitStarted) {
        if (waitStarted != std::chrono::steady_clock::time_point{}) acquired = std::chrono::steady_clock::now();
    }
    ~QueueLoadScope() {
        if (waitStarted == std::chrono::steady_clock::time_point{}) return;
        const auto now = std::chrono::steady_clock::now();
        auto& slot = queueLoad().slots[(queue >> 3u) & (QueueLoad::Slots - 1u)];
        slot.queue.store(queue, std::memory_order_relaxed);
        slot.operations.fetch_add(1, std::memory_order_relaxed);
        if (dispatch) slot.dispatches.fetch_add(1, std::memory_order_relaxed);
        slot.waitNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(acquired - waitStarted).count()), std::memory_order_relaxed);
        slot.heldNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - acquired).count()), std::memory_order_relaxed);
        reportQueueLoad(now);
    }
    QueueLoadScope(const QueueLoadScope&) = delete;
    QueueLoadScope& operator=(const QueueLoadScope&) = delete;

private:
    std::uint32_t queue;
    bool dispatch;
    std::chrono::steady_clock::time_point waitStarted;
    std::chrono::steady_clock::time_point acquired{};
};

std::chrono::steady_clock::time_point queueLoadStart() {
    return tracksQueueLoad() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
}

bool hasPendingWriters(std::uint32_t queue) {
    if (!tracksWriters()) return false;
    auto& all = pendingWriters();
    std::lock_guard lock(all.mutex);
    for (const auto& writer : all.writers) {
        if (writer.queue == queue && !Loop::Passed(writer.queue, writer.submission, writer.packetOffset)) return true;
    }
    return false;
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

bool resolvesAfterRecord(std::uint32_t queue) {
    static const std::vector<std::uint32_t> queues = [] {
        std::vector<std::uint32_t> parsed;
        const char* text = std::getenv("APS5_RECODE_RESOLVE_AFTER_RECORD");
        if (text == nullptr || !Loop::OwnsLoop()) return parsed;
        if (std::strcmp(text, "all") == 0) {
            parsed.push_back(~0u);
            return parsed;
        }
        while (*text != 0) {
            char* end = nullptr;
            const auto value = std::strtoul(text, &end, 16);
            if (end == text) break;
            parsed.push_back(static_cast<std::uint32_t>(value));
            text = *end == ',' ? end + 1 : end;
        }
        return parsed;
    }();
    return std::ranges::any_of(queues, [&](std::uint32_t listed) { return listed == ~0u || listed == queue; });
}

bool resolvesAfterWaits(std::uint32_t queue) {
    static const int mode = [] {
        const char* text = std::getenv("APS5_RECODE_RESOLVE_AFTER_WAITS");
        if (!Loop::OwnsLoop() || (text != nullptr && std::strcmp(text, "0") == 0)) return 0;
        return text != nullptr && std::strcmp(text, "all") == 0 ? 2 : 1;
    }();
    return mode == 2 || (mode == 1 && queue != 0u);
}

bool orderingWait(const Operation& operation) {
    if (operation.kind != OpKind::Wait || operation.address == 0u || operation.function == 0u) return false;
    return operation.function != 5u || operation.value != 0u;
}

void notePushed(const Operation& operation) {
    noteSegmentCut(operation);
    if (!resolvesAfterRecord(operation.queue) && !(resolvesAfterWaits(operation.queue) && orderingWait(operation))) return;
    auto& state = catchUp();
    std::lock_guard lock(state.mutex);
    state.lastPushed[operation.queue] = {operation.submission, operation.packetOffset};
}

void awaitOwnRecord(std::uint32_t queue) {
    if (!resolvesAfterRecord(queue) && !resolvesAfterWaits(queue)) return;
    auto& state = catchUp();
    std::pair<std::uint64_t, std::uint32_t> last;
    {
        std::lock_guard lock(state.mutex);
        const auto found = state.lastPushed.find(queue);
        if (found == state.lastPushed.end()) return;
        last = found->second;
    }
    if (Loop::Passed(queue, last.first, last.second)) return;
    state.waits.fetch_add(1, std::memory_order_relaxed);
    const LaneStage watched(queue, "awaiting its own record"); 
    if (!resolvesAfterRecord(queue)) {
        for (std::uint32_t round = 0; round < 10u; ++round) {
            if (Loop::WaitPassed(queue, last.first, last.second, std::chrono::milliseconds(2000))) return;
        }
    } else if (Loop::WaitPassed(queue, last.first, last.second, std::chrono::milliseconds(2000))) return;
    if (state.timeouts.fetch_add(1, std::memory_order_relaxed) < 20u) std::fprintf(stderr, "[recode-resolve-after-record] queue 0x%x waited 2 s for submission %llu offset %u to be recorded\n", queue, static_cast<unsigned long long>(last.first), last.second);
}

struct BuiltDrawJob {
    Operation operation;
    QueueState queueState;
    const DriverDetail::Submission* submission = nullptr;
    Loop::Item item;
    const Graphics::Context* context = nullptr;
    ShaderRecompiler::SpirvTarget target;
    bool fixedSlots = false;
    TemplateTable* templates = nullptr;
    bool verify = false;
    bool dispatch = false;
    bool passthrough = false;
    bool replayed = false;
    bool learn = false;
    std::shared_ptr<const ResolvedDraw> check;
    std::vector<PatchWord> patch;
    std::vector<Plans::StageLearn> learned;
    ShaderRecompiler::SpirvTarget wave32;
    ShaderRecompiler::SpirvTarget wave64;
    ProgramSet programs;
    std::string reason;
    bool built = false;
    std::uint64_t buildNanoseconds = 0;
    std::int64_t submittedAt = 0;
    std::atomic<std::int64_t> startedAt{0};
    std::uint64_t laneWaitQueued = 0;
    std::uint64_t laneWaitBuilding = 0;
    std::uint64_t parkedNanoseconds = 0;
    ShaderMemory::ThreadCosts memoryCosts;
    std::uint64_t readBackNanoseconds = 0;
    MemoryCore::FlushCosts flushCosts;
    std::atomic<bool> done{false};
    SrwMutex doneMutex;
    SrwCondVar doneCv;
};

class KnownBufferAnalyzer {
public:
    static KnownBufferAnalyzer& Get() {
        static auto* analyzer = new KnownBufferAnalyzer;
        return *analyzer;
    }

    void Submit(const ShaderRecompiler::SharedSpirv& spirv, std::uint32_t knownDword, std::uint32_t knownCount, std::vector<Graphics::KnownBufferGuestBase> guestBases) {
        std::lock_guard lock(mutex);
        if (!started) {
            std::thread([this] {
                AgcDriver::DriverDetail::NameDriverThread("rc analysis");
                run();
            }).detach();
            started = true;
        }
        queue.push_back({spirv, knownDword, knownCount, std::move(guestBases)});
        cv.notify_one();
    }

private:
    struct Job {
        ShaderRecompiler::SharedSpirv spirv;
        std::uint32_t knownDword = 0;
        std::uint32_t knownCount = 0;
        std::vector<Graphics::KnownBufferGuestBase> guestBases;
    };

    void run() {
        for (;;) {
            std::optional<Job> job;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return !queue.empty(); });
                job.emplace(std::move(queue.front()));
                queue.pop_front();
            }
            try {
                static_cast<void>(Graphics::ShaderAnalyzeKnownBuffers(job->spirv, job->knownDword, job->knownCount, job->guestBases));
            } catch (const std::exception& error) {
                std::fprintf(stderr, "[recode-resolve] shader analysis ahead failed: %s\n", error.what());
            }
        }
    }

    SrwMutex mutex;
    SrwCondVar cv;
    std::deque<Job> queue;
    bool started = false;
};

class ProgramBuilderPool {
public:

    void Submit(std::shared_ptr<BuiltDrawJob> job, const std::function<void(std::uint32_t)>& onDone, const std::function<void(ProgramSet&)>& onBuilt) {
        job->submittedAt = watchNow();
        std::lock_guard lock(mutex);
        if (!started) {
            committed = onDone;
            prepare = onBuilt;
            started = true;
            for (std::size_t i = 0; i < poolWorkers(); ++i) std::thread([this, i] {
                char name[16];
                std::snprintf(name, sizeof(name), "rc builder %zu", i);
                AgcDriver::DriverDetail::NameDriverThread(name);
                HostStall::MarkGuestBlockingThread();
                if (i == 0u) StartBuilderSampler();
                worker();
            }).detach();
        }
        queue.push_back(std::move(job));
        cv.notify_one();
    }

private:
    void worker() {
        for (;;) {
            std::shared_ptr<BuiltDrawJob> job;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return !queue.empty(); });
                job = std::move(queue.front());
                queue.pop_front();
            }
            const auto startedAt = std::chrono::steady_clock::now();
            job->startedAt.store(watchNow(), std::memory_order_relaxed);
            const auto parkedBefore = MemoryCore::ThreadParkedNanoseconds();
            const auto costsBefore = ShaderMemory::ThreadCostsOf();
            const auto readBackBefore = MemoryCore::ThreadReadBackNanoseconds();
            const auto flushBefore = MemoryCore::ThreadFlushCosts();
            setResolvingQueue(job->operation.queue);
            const TableUpdates::PointScope tablePoint({job->operation.queue, job->operation.submission, job->operation.packetOffset});
            try {
                ProgramInputs inputs{job->queueState, *job->submission->shaders, *job->context, job->target, job->fixedSlots, job->templates, job->verify};
                if (job->dispatch) {
                    inputs.computeWave32 = &job->wave32;
                    inputs.computeWave64 = &job->wave64;
                    job->built = BuildComputeProgram(inputs, job->operation.dispatch, job->programs, job->reason);
                } else {
                    job->built = BuildPrograms(inputs, job->operation.draw, job->programs, job->reason);
                }
                if (job->built && prepare) prepare(job->programs);
            } catch (const std::exception& error) {
                job->built = false;
                job->reason = error.what();
            }
            setResolvingQueue(~0u);
            job->parkedNanoseconds = MemoryCore::ThreadParkedNanoseconds() - parkedBefore;
            const auto& costsAfter = ShaderMemory::ThreadCostsOf();
            job->readBackNanoseconds = MemoryCore::ThreadReadBackNanoseconds() - readBackBefore;
            const auto& flushAfter = MemoryCore::ThreadFlushCosts();
            job->flushCosts = {flushAfter.lockWait - flushBefore.lockWait, flushAfter.staged - flushBefore.staged, flushAfter.protect - flushBefore.protect};
            job->memoryCosts = {costsAfter.slowReads - costsBefore.slowReads, costsAfter.slowNanoseconds - costsBefore.slowNanoseconds, costsAfter.prepareNanoseconds - costsBefore.prepareNanoseconds, costsAfter.pages - costsBefore.pages, costsAfter.spanNanoseconds - costsBefore.spanNanoseconds, costsAfter.guardNanoseconds - costsBefore.guardNanoseconds, costsAfter.flushNanoseconds - costsBefore.flushNanoseconds, costsAfter.mirrorNanoseconds - costsBefore.mirrorNanoseconds};
            job->buildNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - startedAt).count());
            {
                std::lock_guard doneLock(job->doneMutex);
                job->done.store(true, std::memory_order_release);
            }
            job->doneCv.notify_all();
            if (committed && workerCommits()) committed(job->operation.queue);
        }
    }

    SrwMutex mutex;
    SrwCondVar cv;
    std::deque<std::shared_ptr<BuiltDrawJob>> queue;
    std::function<void(std::uint32_t)> committed;
    std::function<void(ProgramSet&)> prepare;
    bool started = false;
};

class Resolver {
public:
    void Attach(const std::shared_ptr<VulkanDevice>& device) {
        if (device.get() == attachedDevice.load(std::memory_order_acquire)) return;
        drainAllQueues();
        std::scoped_lock lock(mutex, attachmentMutex);
        if (device.get() == attached.get()) return;
        if (attached != nullptr && surfaces != nullptr) {
            publishedSurfaces.store(nullptr, std::memory_order_release);
            targetViews.reset();
            surfaces.reset();
            surfaceDevice.reset();
            std::fprintf(stderr, "[recode-resolve] device replaced: image records dropped, they refill from guest memory\n");
        }
        Plans::Clear();
        attached = device;
        attachedShared.store(device, std::memory_order_release);
        attachedDevice.store(device.get(), std::memory_order_release);
        published.store(nullptr, std::memory_order_release);
        publishedTable.store(nullptr, std::memory_order_release);
        mirror.reset();
        fastTables.fill({});
        fastLayouts.fill({});
        rectangles.Clear();
        fastStages.fill({});
        heap.reset();
        GpuImages::Install(nullptr);
        Images::LogChangedSurfaces(false);
        Images::LogReadyImages(false);
        gpuImages.reset();
        table.reset();
        memo.reset();
        hasRefill.store(false, std::memory_order_release);
        refill.reset();
        if (device == nullptr) {
            context.reset();
            return;
        }
        context = std::make_unique<Graphics::Context>(device->graphicsContext());
        target = HeapTarget(device->Target());
        computeWave32 = HeapTarget(device->ComputeTarget(32u));
        computeWave64 = HeapTarget(device->ComputeTarget(64u));
        fixedSlots = device->GraphicsPipelineLibraries();
        try {
            if (!Heap::VulkanHeapDevice::Supported(*context)) {
                std::fprintf(stderr, "[recode-resolve] descriptor heap unsupported: indexing %d, runtime arrays %d, partially bound %d, sampled update after bind %d\n", context->descriptorIndexing, context->runtimeDescriptorArray, context->partiallyBound, context->sampledImageUpdateAfterBind);
                return;
            }
            if (GpuImages::Current().enabled) {
                try {
                    gpuImages = std::make_unique<GpuImages::DeviceTable>(*context);
                } catch (const std::exception& error) {
                    std::fprintf(stderr, "[recode-gpu-images] device image table unavailable: %s\n", error.what());
                }
            }
            heap = std::make_unique<Heap::VulkanHeapDevice>(*context, gpuImages != nullptr ? gpuImages->HeaderBuffer() : 0u, gpuImages != nullptr ? gpuImages->HeaderBytes() : 0u);
            GpuImages::Install(gpuImages.get());
            Images::LogChangedSurfaces(gpuImages != nullptr);
            Images::LogReadyImages(gpuImages != nullptr);
            table = std::make_unique<Heap::SlotTable>(*heap, heap->SampledSlotCount(), heap->SamplerSlotCount(), heap->StorageSlotCount());
            memo = std::make_unique<Heap::Memo>(Events::Shared(), Events::Images());
            refill = std::make_unique<Heap::Refill>(*table, *memo, [this](const Heap::SlotRequest& request) { return image(request); }, [this](const Heap::SlotRequest& request) { return sampler(request); });
            if (dispatchesRouted() && storageDispatches()) refill->SetDeferTest([this](const Heap::SlotRequest& request) { return storageWrittenRead(request); });
            mirror = std::make_unique<Tables::TableMirror>(*refill, Events::Shared(), Events::Images());
            if (imagesRouted() && surfaces == nullptr) {
                surfaceDevice = std::make_unique<Images::VulkanSurfaceDevice>(*context);
                surfaces = std::make_unique<Images::SurfaceTable>(*surfaceDevice, Events::Shared(), Events::GpuWrites(), surfaceBudget(*context));
                targetViews = std::make_unique<Images::TargetViews>(*context);
                publishedSurfaces.store(surfaces.get(), std::memory_order_release);
            }
            mirror->SetDeferredStable(surfaces != nullptr && Images::OwnersEnabled() && SampledRecordsAll());
            hasRefill.store(true, std::memory_order_release);
            published.store(heap.get(), std::memory_order_release);
            publishedTable.store(table.get(), std::memory_order_release);
            std::fprintf(stderr, "[recode-resolve] descriptor heap: %u sampled, %u storage, %u sampler slots\n", heap->SampledSlotCount(), heap->StorageSlotCount(), heap->SamplerSlotCount());
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[recode-resolve] descriptor heap unavailable: %s\n", error.what());
            hasRefill.store(false, std::memory_order_release);
            mirror.reset();
        fastTables.fill({});
        fastLayouts.fill({});
        fastStages.fill({});
            heap.reset();
            table.reset();
            memo.reset();
            refill.reset();
        }
    }

    static DrawOffsets frontOffsets(const ProgramSet& programs) {
        if (programs.stages.empty() || programs.stages.front().result == nullptr || programs.decode.programs.empty()) return {};
        const auto& front = programs.decode.programs.front();
        return OffsetsOf(*programs.stages.front().result, front.userData, front.firstUserSgpr, front.userDataBase, front.hiddenUserWords);
    }

    static std::optional<Graphics::DepthExpandPass> depthExpandOf(const QueueState& state) {
        try {
            return Graphics::DecodeDepthExpandPass(state);
        } catch (const std::runtime_error&) {
            return std::nullopt;
        }
    }

    static Loop::Item loopItem(const Operation& operation, std::shared_ptr<const ResolvedDraw> resolved, const ResolveInput& state) {
        Loop::Ensure(operation.queue);
        if (operation.kind == OpKind::Flip) {
            static const bool traced = std::getenv("APS5_RECODE_TRACE_LOOP") != nullptr;
            if (traced) std::fprintf(stderr, "[recode-loop-trace] flip decoded q%u submission %llu offset %u\n", operation.queue, static_cast<unsigned long long>(operation.submission), operation.packetOffset);
        }
        Loop::Item item{operation, std::move(resolved), state.Held(), std::nullopt, {}, {}, state.Guards(), state.Live().sampleDumpBlocks};
        const auto* submission = state.CurrentSubmission();
        if (submission == nullptr || operation.packetOffset >= submission->commands.size()) return item;
        const auto header = submission->commands[operation.packetOffset];
        const auto count = std::min<std::size_t>(Pm4::PacketWords(header), submission->commands.size() - operation.packetOffset);
        const auto packet = std::span(submission->commands).subspan(operation.packetOffset, count);
        try {
            if (IsDraw(operation.kind)) {
                if (const auto* predecoded = state.DecodedDraw(); predecoded != nullptr) item.parameters = *predecoded;
                else item.parameters = Pm4::ResolveDraw(packet, state.Live());
                if (item.resolved != nullptr) item.offsetRefusal = ApplyDrawOffsets(*item.resolved, *item.parameters);
            } else if (IsDispatch(operation.kind)) {
                if (packet.size() >= 5u) {
                    item.groups = {packet[1], packet[2], packet[3]};
                    if ((packet[4] & 0x20u) != 0u) {
                        for (std::uint32_t axis = 0; axis < 3u; ++axis) item.groups[axis] = DriverDetail::ThreadDimensionGroups(item.groups[axis], std::max(DriverDetail::readRegister(state.Live().shader, 0x207 + axis) & 0xffffu, 1u));
                    }
                }
            } else {
                item.words.assign(packet.begin(), packet.end());
                if (operation.opcode == 0x83u) {
                    if (const auto dump = Pm4::ResolveStore(packet, state.Live(), std::numeric_limits<std::size_t>::max())) {
                        const auto bytes = dump->Bytes();
                        item.payload.assign(bytes.begin(), bytes.end());
                    }
                }
            }
        } catch (const std::exception&) {
        }
        return item;
    }

    void applyTableUpdate(const Operation& operation, const ResolveInput& state) {
        const auto& facts = operation.dispatch;
        const auto* submission = state.CurrentSubmission();
        if (submission == nullptr || submission->shaders == nullptr) return;
        const auto& shader = state.Live().shader;
        const auto written = [&](std::uint32_t offset) {
            const auto found = shader.find(offset);
            return found == shader.end() ? 0u : static_cast<std::uint32_t>(found->second);
        };
        const auto address = (static_cast<std::uint64_t>(written(0x20c)) << 8u) | (static_cast<std::uint64_t>(written(0x20d) & 0xffu) << 40u);
        const auto entryBytes = TableUpdates::ScatterEntryBytes(*submission->shaders, address);
        if (entryBytes == 0u) return;
        const TableUpdates::Point at{operation.queue, operation.submission, operation.packetOffset};
        const bool plain = !facts.indirect && facts.groupsY == 1u && facts.groupsZ == 1u && ((written(0x213) >> 1u) & 0x1fu) == 12u && (written(0x207) & 0xffffu) == TableUpdates::Scatter::ThreadsPerGroup && written(0x204) == 0u;
        std::array<std::uint32_t, 12> userData{};
        for (std::uint32_t index = 0; index < userData.size(); ++index) userData[index] = written(0x240u + index);
        const auto scatter = plain ? TableUpdates::DecodeScatter(userData, facts.groupsX, entryBytes) : std::nullopt;
        if (scatter) TableUpdates::Apply(*scatter, at);
        else TableUpdates::Drop(0, ~std::uint64_t{0}, address);
        TableUpdates::NoteApplied(at);
    }

    void Consume(const Operation& operation, const ResolveInput& state) {
        const TableUpdates::Point tablePoint{operation.queue, operation.submission, operation.packetOffset};
        const TableUpdates::PointScope tableScope(tablePoint);
        if (TableUpdates::Enabled()) {
            if (operation.kind == OpKind::SubmissionEnd) TableUpdates::NoteDecoded(operation.queue, operation.submission);
            else if (operation.kind == OpKind::Copy || operation.kind == OpKind::Fill) TableUpdates::Drop(operation.address, operation.size);
            else if (IsDraw(operation.kind) || IsDispatch(operation.kind)) {
                if (operation.queue < tableAwaited.size() && std::exchange(tableAwaited[operation.queue], operation.submission) != operation.submission) TableUpdates::AwaitEarlier(tablePoint);
                if (operation.kind == OpKind::Dispatch) applyTableUpdate(operation, state);
            }
        }
        auto& watch = laneWatch(operation.queue);
        watch.submission.store(operation.submission, std::memory_order_relaxed);
        watch.offset.store(operation.packetOffset, std::memory_order_relaxed);
        watch.kind.store(static_cast<std::uint32_t>(operation.kind), std::memory_order_relaxed);
        const LaneStage watched(operation.queue, "resolving");
        if (operation.kind == OpKind::Flip) {
            noteRepeatFrame();
            NoteLaneFlip();
            if (Plans::Enabled()) Plans::NoteFlip();
        }
        if (IsDispatch(operation.kind)) {
            if (!routesQueue(operation.queue)) return;
            if (poolsDispatches() && parallelResolveEnabled() && Loop::OwnsLoop() && attachedDevice.load(std::memory_order_acquire) != nullptr && hasRefill.load(std::memory_order_acquire) && state.CurrentSubmission() != nullptr && state.CurrentSubmission()->shaders != nullptr) {
                if (hasPendingWriters(operation.queue)) {
                    drainQueue(operation.queue, 0u, false, "awaiting builds: pending writers before a pooled dispatch");
                    waitCapturedWriters(operation.queue);
                }
                awaitOwnRecord(operation.queue);
                auto attempt = Plans::Enabled() ? attemptReplay(operation, state, true) : PlanAttempt{};
                if (attempt.resolved != nullptr && !attempt.verify) {
                    pushReplayed(operation, state, std::move(attempt.resolved), true);
                    return;
                }
                auto job = std::make_shared<BuiltDrawJob>();
                job->operation = operation;
                copyBuildState(job->queueState, state.Live());
                job->submission = state.CurrentSubmission();
                job->item = loopItem(operation, nullptr, state);
                job->context = context.get();
                job->target = target;
                job->fixedSlots = fixedSlots;
                job->templates = &templates;
                job->verify = verifyTemplates();
                job->dispatch = true;
                takeAttempt(*job, std::move(attempt));
                job->wave32 = computeWave32;
                job->wave64 = computeWave64;
                {
                    std::lock_guard pendingLock(pendingMutex);
                    pushPendingLocked(operation.queue, job);
                }
                builderPool.Submit(job, [this](std::uint32_t queue) { askCommit(queue); }, [this](ProgramSet& programs) { prepareTables(programs); });
                drainQueue(operation.queue, pendingLimit(), false, "awaiting builds: pending limit at a dispatch");
                drainQueue(operation.queue, 0u, true);
                return;
            }
            drainQueue(operation.queue, 0u, false, "awaiting builds: before a serial dispatch");
            std::shared_ptr<const ResolvedDraw> dispatch;
            std::shared_ptr<VulkanDevice> device;
            const Graphics::Context* bound = nullptr;
            awaitOwnRecord(operation.queue);
            waitCapturedWriters(operation.queue);
            {
                const auto loadStarted = queueLoadStart();
                std::lock_guard lock(mutex);
                const QueueLoadScope loadScope(operation.queue, true, loadStarted);
                setResolvingQueue(operation.queue);
                const auto costStarted = Downgrades::CostStart();
                dispatch = resolveDispatch(operation, state);
                if (costStarted != 0 && dispatch != nullptr && !dispatch->stages.empty()) Downgrades::NoteCost(dispatch->stages.back().program.codeAddress, Downgrades::Cost::Resolve, costStarted);
                setResolvingQueue(~0u);
                device = attached;
                bound = context.get();
            }
            noteWriters(operation, dispatch.get());
            if (dispatch != nullptr && device != nullptr && bound != nullptr) Record::PrebuildDispatch(*bound, *device, *dispatch);
            if (Loop::OwnsLoop()) {
                Loop::QueueFor(operation.queue).Push(loopItem(operation, std::move(dispatch), state));
                notePushed(operation);
                return;
            }
            dispatchHandoff.Offer(operation.queue, operation.submission, operation.packetOffset, std::move(dispatch));
            return;
        }
        if (!IsDraw(operation.kind)) {
            if (Plans::Enabled()) Plans::Note(Plans::Miss::Sync);
            if (workerCommits() && Loop::OwnsLoop() && (!orderingWait(operation) || (!resolvesAfterRecord(operation.queue) && !resolvesAfterWaits(operation.queue))) && deferBehindBuilds(operation, state)) return;
            drainQueue(operation.queue, 0u, false, "awaiting builds: before a non-draw");
            if (Loop::OwnsLoop()) {
                Loop::QueueFor(operation.queue).Push(loopItem(operation, nullptr, state));
                notePushed(operation);
            }
            return;
        }
        if (operation.resolved) {
            if (const auto metadata = Graphics::DecodeColorMetadataPass(state.Live())) {
                drainQueue(operation.queue, 0u, false, "awaiting builds: before a color metadata pass");
                if (Loop::OwnsLoop()) {
                    auto item = loopItem(operation, nullptr, state);
                    item.colorMetadataPass = std::make_shared<Graphics::ColorMetadataPass>(*metadata);
                    Loop::QueueFor(operation.queue).Push(std::move(item));
                    notePushed(operation);
                    return;
                }
            } else if (operation.kind == OpKind::Draw && Loop::OwnsLoop()) {
                if (auto expand = depthExpandOf(state.Live())) {
                    drainQueue(operation.queue, 0u, false, "awaiting builds: before a depth expand pass");
                    auto item = loopItem(operation, nullptr, state);
                    item.depthExpandPass = std::make_shared<Graphics::DepthExpandPass>(*expand);
                    if (item.parameters && !item.parameters->indirect && item.parameters->indexCount && item.parameters->instanceCount && tracksWriters()) {
                        ResolvedDraw writes;
                        const auto& source = expand->source;
                        const auto texel = source.format == VK_FORMAT_D16_UNORM || source.format == VK_FORMAT_D16_UNORM_S8_UINT ? 2u : 4u;
                        if (expand->destination) writes.uses.push_back({expand->destination, Graphics::DepthSliceBytes(source.extent, texel), true, true});
                        if (expand->stencilDestination) writes.uses.push_back({expand->stencilDestination, Graphics::DepthSliceBytes(source.extent, 1u), true, true});
                        noteWriters(operation, &writes);
                    }
                    Loop::QueueFor(operation.queue).Push(std::move(item));
                    notePushed(operation);
                    return;
                }
            }
        }
        if (operation.resolved && parallelResolveEnabled() && Loop::OwnsLoop() && attachedDevice.load(std::memory_order_acquire) != nullptr && hasRefill.load(std::memory_order_acquire) && state.CurrentSubmission() != nullptr && state.CurrentSubmission()->shaders != nullptr) {
            if (hasPendingWriters(operation.queue)) {
                drainQueue(operation.queue, 0u, false, "awaiting builds: pending writers before a pooled draw");
                waitCapturedWriters(operation.queue);
            }
            awaitOwnRecord(operation.queue);
            auto attempt = Plans::Enabled() ? attemptReplay(operation, state, false) : PlanAttempt{};
            if (attempt.resolved != nullptr && !attempt.verify) {
                pushReplayed(operation, state, std::move(attempt.resolved), false);
                return;
            }
            auto job = std::make_shared<BuiltDrawJob>();
            job->operation = operation;
            copyBuildState(job->queueState, state.Live());
            job->submission = state.CurrentSubmission();
            job->item = loopItem(operation, nullptr, state);
            job->context = context.get();
            job->target = target;
            job->fixedSlots = fixedSlots;
            job->templates = &templates;
            job->verify = verifyTemplates();
            takeAttempt(*job, std::move(attempt));
            {
                std::lock_guard pendingLock(pendingMutex);
                pushPendingLocked(operation.queue, job);
            }
            builderPool.Submit(job, [this](std::uint32_t queue) { askCommit(queue); }, [this](ProgramSet& programs) { prepareTables(programs); });
            drainQueue(operation.queue, pendingLimit(), false, "awaiting builds: pending limit at a draw");
            drainQueue(operation.queue, 0u, true);
            return;
        }
        drainQueue(operation.queue, 0u, false, "awaiting builds: before a serial draw");
        std::shared_ptr<const ResolvedDraw> draw;
        std::shared_ptr<VulkanDevice> device;
        const Graphics::Context* bound = nullptr;
        if (operation.resolved) {
            awaitOwnRecord(operation.queue);
            waitCapturedWriters(operation.queue);
            const auto loadStarted = queueLoadStart();
            std::lock_guard lock(mutex);
            const QueueLoadScope loadScope(operation.queue, false, loadStarted);
            setResolvingQueue(operation.queue);
            const auto costStarted = Downgrades::CostStart();
            draw = resolve(operation, state);
            if (costStarted != 0 && draw != nullptr && !draw->stages.empty()) Downgrades::NoteCost(draw->stages.back().program.codeAddress, Downgrades::Cost::Resolve, costStarted);
            setResolvingQueue(~0u);
            device = attached;
            bound = context.get();
        }
        noteWriters(operation, draw.get());
        if (draw != nullptr && device != nullptr && bound != nullptr) static_cast<void>(Record::RecordDrawPipelinePending(*bound, *draw, false));
        if (Loop::OwnsLoop()) {
            Loop::QueueFor(operation.queue).Push(loopItem(operation, std::move(draw), state));
            notePushed(operation);
            return;
        }
        handoff.Offer(operation.queue, operation.submission, operation.packetOffset, std::move(draw));
    }

    void ConsumeFailed(const Operation& operation, const char* what) {
        const std::string reason = std::string("resolve threw: ") + what;
        {
            std::lock_guard lock(refusalMutex);
            lastRefusal = reason;
            if (thrown.insert(reason.substr(0, 80)).second) std::fprintf(stderr, "[recode-resolve] first exception while resolving: %s\n", what);
        }
        if (Loop::OwnsLoop()) {
            Loop::Item failed;
            failed.operation = operation;
            Loop::QueueFor(operation.queue).Push(std::move(failed));
        }
        else if (IsDispatch(operation.kind)) dispatchHandoff.Offer(operation.queue, operation.submission, operation.packetOffset, nullptr);
        else if (IsDraw(operation.kind)) handoff.Offer(operation.queue, operation.submission, operation.packetOffset, nullptr);
    }

    std::shared_ptr<VulkanDevice> AttachedDevice() {
        return attachedShared.load(std::memory_order_acquire);
    }

    PacketTable<ResolvedDraw>& Table() { return handoff; }
    PacketTable<ResolvedDraw>& DispatchTable() { return dispatchHandoff; }
    const Heap::VulkanHeapDevice* Device() const { return published.load(std::memory_order_acquire); }
    SurfaceAccess TrySurfaces() {
        std::unique_lock hold(attachmentMutex, std::try_to_lock);
        if (!hold) return {};
        return {std::move(hold), SurfaceTableOf(), attached};
    }

    Images::SurfaceTable* SurfaceTableOf() const { return publishedSurfaces.load(std::memory_order_acquire); }

    struct DecodedSpanEntry {
        std::array<std::uint32_t, 8> words{};
        Heap::Span span{};
        bool valid = false;
    };

    static std::optional<Heap::Span> decodedSpanCached(const std::array<std::uint32_t, 8>& words) {
        static FastTls<std::array<DecodedSpanEntry, 512>> cacheTls;
        auto& cache = cacheTls.Get();
        std::uint64_t h = 0xcbf29ce484222325ull;
        for (const auto w : words) h = (h ^ w) * 0x100000001b3ull;
        auto& entry = cache[(h ^ (h >> 32u)) & (cache.size() - 1u)];
        if (entry.valid && entry.words == words) return entry.span;
        try {
            const auto resource = Graphics::DecodeTextureResource(words);
            const Heap::Span span{resource.baseAddress, Graphics::SurfaceGuestBytes(resource)};
            entry = {words, span, true};
            return span;
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }

    std::optional<Heap::Span> storageWrittenRead(const Heap::SlotRequest& request) {
        if ((request.flags & Heap::RequestFlag::Storage) != 0u) return std::nullopt;
        if (surfaces != nullptr && Images::OwnersEnabled() && SampledRecordsAll()) return decodedSpanCached(request.words);
        if (storageWrittenVersion.load(std::memory_order_acquire) == 0u) return std::nullopt;
        const auto span = decodedSpanCached(request.words);
        if (!span.has_value() || span->bytes == 0u) return std::nullopt;
        const auto begin = span->address;
        const auto end = begin + span->bytes;
        std::shared_lock lock(storageWrittenMutex);
        auto it = storageWritten.upper_bound(begin);
        if (it != storageWritten.begin() && std::prev(it)->second > begin) return span;
        if (it != storageWritten.end() && it->first < end) return span;
        return std::nullopt;
    }


    std::shared_ptr<Images::Surface> BindDeferredRecord(const Heap::SlotRequest& request, std::uint32_t& slot) {
        if (table == nullptr || (request.flags & Heap::RequestFlag::Atomic64) != 0u) return nullptr;
        auto record = storageRecordFor(request);
        if (record == nullptr) return nullptr;
        return BindRecordSlot(request, std::move(record), slot);
    }

    static bool StorageRecordShape(const Heap::SlotRequest& request) {
        if (!storageRecordsOn() || !recordStorageAtomics(request)) return false;
        return recordStorageShape((request.kind - Heap::LastSampledKind - 1u) % StorageShapes);
    }

    std::shared_ptr<Images::Surface> BindRecordSlot(const Heap::SlotRequest& request, std::shared_ptr<Images::Surface> record, std::uint32_t& slot, std::uint32_t layer = 0, std::uint32_t reserveSlots = 0u, bool* heapFull = nullptr) {
        if (heapFull != nullptr) *heapFull = false;
        if (table == nullptr || record == nullptr) return nullptr;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan == nullptr) return noteRecordRefusal("storage surface without a Vulkan image");
        std::string why;
        try {
            const auto shape = (request.kind - Heap::LastSampledKind - 1u) % StorageShapes;
            const auto resource = Graphics::DecodeTextureResource(request.words);
            const auto mip = std::min(request.flags >> Heap::RequestFlag::MipShift, std::max(resource.mipCount, 1u) - 1u);
            const bool wide = (request.flags & Heap::RequestFlag::Atomic64) != 0u;
            if (wide && (!StorageRecordShape(request) || layer != 0u || record->retired || !record->seeded || record->state != Images::State::Ready)) return noteRecordRefusal("unprepared 64-bit atomic storage");
            const auto view = vulkan->ShapedStorageView(mip, storageShapeOf(shape), (request.flags & Heap::RequestFlag::UintView) != 0u, (request.flags & Heap::RequestFlag::Atomic) != 0u, why, layer + resource.baseArray, resource.format, wide);
            if (view == VK_NULL_HANDLE) return noteRecordRefusal(why);
            auto slotOwner = record->StorageSlotOwner();
            if (slotOwner == nullptr) return noteRecordRefusal("retired storage surface");
            slot = table->ImageSlot(request.kind, {reinterpret_cast<std::uint64_t>(view), static_cast<std::uint32_t>(VK_IMAGE_LAYOUT_GENERAL), std::move(slotOwner), record->device}, reserveSlots);
            if (slot == Heap::NoSlot) {
                if (heapFull != nullptr) {
                    *heapFull = true;
                    return nullptr;
                }
                return noteRecordRefusal("image heap full");
            }
        } catch (const std::exception& error) {
            return noteRecordRefusal(std::string("storage record: ") + error.what());
        }
        std::lock_guard lock(recordMutex);
        storageRecords++;
        return record;
    }

    bool StorageHeapPressure() const noexcept {
        const auto* current = publishedTable.load(std::memory_order_acquire);
        return current != nullptr && current->StoragePressure();
    }

    std::size_t SweepStorageHeap() {
        auto* current = publishedTable.load(std::memory_order_acquire);
        return current != nullptr ? current->SweepStorage() : 0u;
    }

    void NoteStorageHeapFull() {
        static_cast<void>(noteRecordRefusal("image heap full"));
    }

private:
    static bool storageRecordsOn() {
        static const bool records = std::getenv("APS5_RECODE_STORAGE_RECORDS") != nullptr || Images::OwnersEnabled();
        return records;
    }

public:
    bool BindViewSlot(const Heap::SlotRequest& request, std::uint64_t view, std::uint32_t layout, std::shared_ptr<const void> owner, std::uint32_t& slot, std::shared_ptr<const void> viewOwner = {}) {
        if (table == nullptr || view == 0u || owner == nullptr) return false;
        slot = table->ImageSlot(request.kind, {view, layout, std::move(owner), std::move(viewOwner)});
        return slot != Heap::NoSlot;
    }

    bool BindImageSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner) {
        if (table == nullptr) return false;
        const auto resolved = image(request);
        if (!resolved.has_value() || resolved->deferred || resolved->image.owner == nullptr) return false;
        slot = table->ImageSlot(request.kind, resolved->image);
        owner = resolved->image.owner;
        return slot != Heap::NoSlot;
    }

    bool BindSamplerSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner) {
        if (table == nullptr) return false;
        const auto resolved = sampler(request);
        if (!resolved.has_value() || resolved->keep == nullptr) return false;
        slot = table->SamplerSlot(resolved->sampler, resolved->keep);
        owner = resolved->keep;
        return slot != Heap::NoSlot;
    }

private:

    std::shared_ptr<Images::Surface> storageRecordFor(const Heap::SlotRequest& request) {
        if (!storageRecordsOn() || surfaces == nullptr) return nullptr;
        if (!recordStorageAtomics(request)) return noteStaticRecordRefusal(StaticRefusalAtomic, "atomic storage");
        if (!recordStorageShape((request.kind - Heap::LastSampledKind - 1u) % StorageShapes)) return noteStaticRecordRefusal(StaticRefusalShape, "storage shape");
        std::string why;
        const auto key = Images::KeyOf(request.words, why);
        if (!key.has_value()) return noteRecordRefusal("storage key: " + why);
        if ((request.flags & Heap::RequestFlag::Atomic64) != 0u && !surfaces->Holds(key->surface.address, key->surface.bytes)) return nullptr;
        const auto found = surfaces->Find(key->surface, request.words, why);
        if (!found.has_value()) return noteRecordRefusal("storage surface: " + why);
        if (found->surface == nullptr) return noteStaticRecordRefusal(StaticRefusalOtherOwner, "storage written by another owner");
        return found->surface;
    }

    static constexpr std::size_t StaticRefusalAtomic = 0;
    static constexpr std::size_t StaticRefusalShape = 1;
    static constexpr std::size_t StaticRefusalOtherOwner = 2;
    static constexpr std::size_t StaticRefusalCount = 3;

    std::shared_ptr<Images::Surface> noteStaticRecordRefusal(std::size_t slot, const char* why) {
        if (staticRefusalCounts[slot].fetch_add(1, std::memory_order_relaxed) == 0u) {
            std::fprintf(stderr, "[recode-resolve] first storage record refusal: %s\n", why);
        }
        return nullptr;
    }

    std::shared_ptr<Images::Surface> noteRecordRefusal(const std::string& why) {
        std::lock_guard lock(recordMutex);
        storageRecordRefusals++;
        if (recordRefusalReasons.size() < 24u || recordRefusalReasons.contains(why)) {
            if (recordRefusalReasons[why]++ == 0u) std::fprintf(stderr, "[recode-resolve] first storage record refusal: %s\n", why.c_str());
        }
        return nullptr;
    }

    std::array<std::atomic<std::uint64_t>, StaticRefusalCount> staticRefusalCounts{};

    std::array<std::atomic<std::uint64_t>, SampledClassCount> sampledAhead{};
    std::array<std::atomic<std::uint64_t>, SampledClassCount> sampledAtRecord{};
    std::array<std::atomic<std::uint64_t>, ChoiceCount> viewChoices{};
    SrwMutex refusalMutex;
    std::string lastRefusal;
    std::set<std::string> thrown;
    SrwMutex recordMutex;
    std::uint64_t storageRecords = 0;
    std::uint64_t storageRecordRefusals = 0;
    std::map<std::string, std::uint64_t> recordRefusalReasons;

    std::uint64_t parallelChecks = 0;
    std::uint64_t parallelMismatches = 0;
    std::uint64_t parallelMismatchesReported = 0;
    std::uint64_t dispatchMismatchesReported = 0;
    std::map<std::string, std::uint64_t> parallelMismatchKinds;
    std::chrono::steady_clock::time_point parallelReported = std::chrono::steady_clock::now();

    void checkBuiltDraw(BuiltDrawJob& job) {
        ProgramSet serial;
        std::string reason;
        const ProgramInputs inputs{job.queueState, *job.submission->shaders, *job.context, job.target, job.fixedSlots, job.templates, job.verify};
        bool built = false;
        try {
            if (job.dispatch) {
                ProgramInputs computeInputs = inputs;
                computeInputs.computeWave32 = &job.wave32;
                computeInputs.computeWave64 = &job.wave64;
                built = BuildComputeProgram(computeInputs, job.operation.dispatch, serial, reason);
            } else {
                built = BuildPrograms(inputs, job.operation.draw, serial, reason);
            }
        } catch (const std::exception& error) {
            built = false;
            reason = error.what();
        }
        parallelChecks++;
        std::string difference;
        if (built != job.built) difference = built ? "only the serial build succeeded" : "only the pool's build succeeded";
        else if (built) difference = ProgramSetDifference(job.programs, serial);
        if (!difference.empty()) {
            parallelMismatches++;
            const auto program = job.programs.stages.empty() ? (serial.stages.empty() ? 0u : serial.stages.back().codeAddress) : job.programs.stages.back().codeAddress;
            auto kind = difference;
            if (const auto word = kind.find(" word "); word != std::string::npos) kind = kind.substr(0, word);
            if (const auto reads = kind.find("decode reads "); reads != std::string::npos) kind = kind.substr(0, reads + 12u);
            if (job.dispatch) kind = "dispatch " + kind;
            parallelMismatchKinds[kind.substr(0, 120)]++;
            const bool readsOnly = difference.rfind("decode reads", 0) == 0;
            const bool reported = job.dispatch ? !readsOnly && dispatchMismatchesReported < 40u : parallelMismatchesReported < 60u;
            if (reported) {
                if (job.dispatch) dispatchMismatchesReported++;
                else parallelMismatchesReported++;
                std::fprintf(stderr, "[recode-parallel-check] queue 0x%x submission %llu offset %u program %016llx: %s\n", job.operation.queue, static_cast<unsigned long long>(job.operation.submission), job.operation.packetOffset, static_cast<unsigned long long>(Downgrades::ProgramHash(program)), difference.c_str());
            }
        }
        job.programs = std::move(serial);
        job.built = built;
        job.reason = std::move(reason);
        const auto now = std::chrono::steady_clock::now();
        if (now - parallelReported < std::chrono::seconds(10)) return;
        parallelReported = now;
        std::string kinds;
        for (const auto& [name, count] : parallelMismatchKinds) kinds += " [" + name + "] " + std::to_string(count) + ";";
        std::fprintf(stderr, "[recode-parallel-check] %llu pool builds rebuilt serially, %llu differed:%s\n", static_cast<unsigned long long>(parallelChecks), static_cast<unsigned long long>(parallelMismatches), kinds.c_str());
    }

    std::shared_ptr<const ResolvedDraw> finishBuiltDispatch(BuiltDrawJob& job, std::vector<Plans::StageLearn>* learned = nullptr) {
        dispatchTotals.draws++;
        if (refill == nullptr) {
            dispatchTotals.noDevice++;
            noteRefusal("no device");
            return nullptr;
        }
        for (std::size_t phase = 0; phase < PhaseCount; ++phase) dispatchTotals.phases[phase] += job.programs.nanoseconds[phase];
        dispatchTotals.programNanoseconds += job.buildNanoseconds;
        if (!job.built) {
            refuse(dispatchTotals, job.reason);
            return nullptr;
        }
        const auto slotsStarted = std::chrono::steady_clock::now();
        ResolvedDraw dispatch{job.operation, {}, {}, true};
        const auto& facts = job.operation.dispatch;
        if (facts.indirect) {
            dispatchTotals.indirect++;
            if (facts.indirectAddress != 0u) dispatch.uses.push_back({facts.indirectAddress, 3u * sizeof(std::uint32_t), false});
            else dispatch.complete = false;
        }
        dispatch.decodeReads = job.programs.decodeReads;
        for (const auto& [address, size] : dispatch.decodeReads) {
            if (address != 0u && size != 0u) dispatch.uses.push_back({address, size, false});
        }
        const auto beforeTargets = dispatch.uses.size();
        auto resolved = resolveStages(dispatchTotals, std::move(dispatch), job.programs, job.queueState, beforeTargets, slotsStarted, learned);
        if (resolved != nullptr && !resolved->stages.empty() && ChecksReads(resolved->stages.front().program.codeAddress)) {
            resolved->readHashes.clear();
            for (std::size_t index = 0; index < resolved->uses.size(); ++index) {
                const auto& use = resolved->uses[index];
                resolved->readHashes.push_back(use.write || index >= resolved->imageBegin || use.size > (1ull << 20u) ? 0u : HashGuestRange(use.address, use.size));
            }
        }
        return resolved;
    }

    std::shared_ptr<const ResolvedDraw> finishBuiltDraw(BuiltDrawJob& job, std::vector<Plans::StageLearn>* learned = nullptr) {
        totals.draws++;
        if (refill == nullptr) {
            totals.noDevice++;
            noteRefusal("no device");
            return nullptr;
        }
        for (std::size_t phase = 0; phase < PhaseCount; ++phase) totals.phases[phase] += job.programs.nanoseconds[phase];
        if (job.programs.templateMismatches != 0) {
            totals.templateMismatches += job.programs.templateMismatches;
            totals.templateMismatch = job.programs.templateMismatch;
        }
        totals.programNanoseconds += job.buildNanoseconds;
        if (!job.built) {
            std::vector<GuestUse> targets;
            TargetUses(job.queueState, targets);
            noteTargetWrites(targets);
            refuse(totals, job.reason);
            return nullptr;
        }
        const auto slotsStarted = std::chrono::steady_clock::now();
        if (!firstBuilt) {
            firstBuilt = true;
            std::fprintf(stderr, "[recode-resolve] first program set: %zu stages\n", job.programs.stages.size());
        }
        ResolvedDraw draw{job.operation, {}, {}, true};
        const auto& facts = job.operation.draw;
        if (facts.indexed && facts.indexAddress != 0u) draw.uses.push_back({facts.indexAddress, static_cast<std::uint64_t>(facts.indexCount) * facts.indexSize, false});
        if (facts.indirect) {
            totals.indirect++;
            if (facts.indirectAddress != 0u && facts.indirectBytes != 0u) draw.uses.push_back({facts.indirectAddress, facts.indirectBytes, false});
            else draw.complete = false;
            if (facts.countAddress != 0u) draw.uses.push_back({facts.countAddress, sizeof(std::uint32_t), false});
        }
        draw.decodeReads = job.programs.decodeReads;
        for (const auto& [address, size] : draw.decodeReads) {
            if (address != 0u && size != 0u) draw.uses.push_back({address, size, false});
        }
        const auto beforeTargets = draw.uses.size();
        TargetUses(job.programs.decode.state, draw.uses);
        noteTargetWrites(std::span<const GuestUse>(draw.uses).subspan(beforeTargets));
        totals.targetUses += draw.uses.size() - beforeTargets;
        draw.targetBegin = beforeTargets;
        draw.targetEnd = draw.uses.size();
        draw.state = std::make_shared<const Graphics::State>(job.programs.decode.state);
        draw.offsets = frontOffsets(job.programs);
        return resolveStages(totals, std::move(draw), job.programs, job.queueState, beforeTargets, slotsStarted, learned);
    }

    struct PlanAttempt {
        std::shared_ptr<const ResolvedDraw> resolved;
        bool verify = false;
        bool learn = false;
        std::vector<PatchWord> patch;
    };

    std::array<std::uint64_t, 64> tableAwaited{};

    static std::shared_ptr<const DriverDetail::ShaderSnapshot> lookupProgram(const void* registry, std::uint64_t address, std::uint8_t type) {
        return DriverDetail::ProgramSnapshot(*static_cast<const DriverDetail::ShaderRegistry*>(registry), address, {type});
    }

    PlanAttempt attemptReplay(const Operation& operation, const ResolveInput& state, bool dispatch) {
        PlanAttempt attempt;
        const auto started = std::chrono::steady_clock::now();
        const auto frame = Plans::Frame();
        const auto patch = state.Patch();
        auto miss = Plans::Miss::NoPlan;
        auto check = Plans::Check::Count;
        std::shared_ptr<const Plans::Plan> used;
        if (const auto gate = Plans::Gate(operation, patch.size()); gate != Plans::Miss::None) {
            miss = gate;
        } else {
            const auto found = Plans::Lookup(operation.structure.key, frame);
            if (found.poisoned) {
                miss = Plans::Miss::Poisoned;
            } else if (found.count != 0u && found.plans[0]->refusal != nullptr) {
                miss = Plans::Miss::Unplanned;
            } else {
                attempt.learn = true;
                if (found.count != 0u && memo != nullptr) {
                    struct ProgramCache {
                        const void* registry = nullptr;
                        struct Item {
                            std::uint64_t address = 0;
                            std::uint8_t type = 0;
                            std::shared_ptr<const DriverDetail::ShaderSnapshot> snapshot;
                        };
                        std::array<Item, 8> items{};
                        std::size_t count = 0;
                    } programCache{state.CurrentSubmission()->shaders.get(), {}, 0u};
                    const auto cachedLookup = [](const void* raw, std::uint64_t address, std::uint8_t type) -> std::shared_ptr<const DriverDetail::ShaderSnapshot> {
                        auto& cache = *const_cast<ProgramCache*>(static_cast<const ProgramCache*>(raw));
                        for (std::size_t i = 0; i < cache.count; ++i) {
                            if (cache.items[i].address == address && cache.items[i].type == type) return cache.items[i].snapshot;
                        }
                        auto snap = Resolver::lookupProgram(cache.registry, address, type);
                        if (cache.count < cache.items.size()) cache.items[cache.count++] = {address, type, snap};
                        return snap;
                    };
                    ReadLists::GuestPageCache cache;
                    Plans::Live live;
                    live.operation = &operation;
                    live.patch = patch;
                    live.shader = &state.Live().shader;
                    live.registry = found.count > 1u ? static_cast<const void*>(&programCache) : state.CurrentSubmission()->shaders.get();
                    live.lookup = found.count > 1u ? static_cast<Plans::ProgramLookup>(cachedLookup) : &Resolver::lookupProgram;
                    live.bufferUses = &Resolver::bufferUses;
                    live.reader = ReadLists::GuestReader(&cache);
                    live.cache = &cache;
                    live.allocationsGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
                    live.storageWrittenVersion = storageWrittenVersion.load(std::memory_order_relaxed);
                    live.now = memo->Now();
                    for (std::size_t index = 0; index < found.count; ++index) {
                        ResolvedDraw out;
                        auto failed = Plans::Check::Count;
                        bool moved = false;
                        const auto result = Plans::Replay(*found.plans[index], live, out, failed, &moved);
                        if (result == Plans::Miss::None) {
                            if (moved) Plans::Note(Plans::Count::TargetsMoved);
                            if (dispatch && !out.stages.empty() && ChecksReads(out.stages.front().program.codeAddress)) {
                                for (std::size_t use = 0; use < out.uses.size(); ++use) {
                                    const auto& entry = out.uses[use];
                                    out.readHashes.push_back(entry.write || use >= out.imageBegin || entry.size > (1ull << 20u) ? 0u : HashGuestRange(entry.address, entry.size));
                                }
                            }
                            if (RecordPlans::Enabled()) out.lanePlan = found.plans[index];
                            attempt.resolved = std::make_shared<const ResolvedDraw>(std::move(out));
                            used = found.plans[index];
                            miss = Plans::Miss::None;
                            break;
                        }
                        if (index == 0u) {
                            miss = result;
                            check = failed;
                        }
                    }
                }
            }
        }
        if (attempt.resolved != nullptr) {
            attempt.learn = false;
            Plans::Touch(*used, frame);
            if (Plans::VerifyFrame(frame)) {
                attempt.verify = true;
                miss = Plans::Miss::VerifyFrame;
            } else if (Downgrades::Active()) {
                for (const auto& stage : used->stages) {
                    if (stage.learn.samplerDowngrades.empty()) continue;
                    const Downgrades::ProgramScope programScope(stage.program.codeAddress);
                    for (const auto& [code, message] : stage.learn.samplerDowngrades) Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, code, message);
                }
            }
        } else if (miss == Plans::Miss::GpuOwned) {
            attempt.learn = false;
        }
        if (miss == Plans::Miss::Check && check != Plans::Check::Count) Plans::NoteCheck(check);
        if (attempt.learn) attempt.patch.assign(patch.begin(), patch.end());
        if (miss != Plans::Miss::GpuWritten && Plans::IsIndirectDraw(operation)) Plans::Note(miss == Plans::Miss::None ? Plans::Count::IndirectReplayed : Plans::Count::IndirectMissed);
        Plans::Note(miss);
        StageCosts::Note(StageCosts::Stage::Replay, elapsed(started), miss == Plans::Miss::None ? 1u : 0u);
        return attempt;
    }

    static void takeAttempt(BuiltDrawJob& job, PlanAttempt attempt) {
        job.learn = attempt.learn;
        job.patch = std::move(attempt.patch);
        if (attempt.verify) job.check = std::move(attempt.resolved);
    }

    void finishReplayed(const Operation& operation, const ResolvedDraw& draw, bool dispatch) {
        if (!dispatch) noteTargetWrites(std::span<const GuestUse>(draw.uses).subspan(draw.targetBegin, draw.targetEnd - draw.targetBegin));
        noteWriters(operation, &draw);
        const auto device = attachedShared.load(std::memory_order_acquire);
        const auto* bound = context.get();
        if (device == nullptr || bound == nullptr) return;
        if (dispatch) Record::PrebuildDispatch(*bound, *device, draw);
        else static_cast<void>(Record::RecordDrawPipelinePending(*bound, draw, false));
    }

    void pushReplayed(const Operation& operation, const ResolveInput& state, std::shared_ptr<const ResolvedDraw> resolved, bool dispatch) {
        const auto queue = operation.queue;
        auto item = loopItem(operation, resolved, state);
        if (queue < FastQueueCounts && inFlightQueueCounts[queue].load(std::memory_order_acquire) == 0u) {
            finishReplayed(operation, *resolved, dispatch);
            Loop::QueueFor(queue).Push(std::move(item));
            notePushed(operation);
            return;
        }
        struct Pending {
            Resolver* resolver;
            std::uint32_t queue;
        } pending{this, queue};
        const auto builds = [](void* raw) {
            auto& self = *static_cast<Pending*>(raw);
            if (self.queue < FastQueueCounts) return self.resolver->pendingQueueCounts[self.queue].load(std::memory_order_acquire) != 0u;
            std::lock_guard pendingLock(self.resolver->pendingMutex);
            const auto found = self.resolver->pendingBuilds.find(self.queue);
            return found != self.resolver->pendingBuilds.end() && !found->second.empty();
        };
        Plans::PushInOrder(commitMutexFor(queue), +builds, &pending, [&] {
            auto job = std::make_shared<BuiltDrawJob>();
            job->operation = operation;
            job->passthrough = true;
            job->replayed = true;
            job->dispatch = dispatch;
            job->item = std::move(item);
            job->done.store(true, std::memory_order_release);
            {
                std::lock_guard pendingLock(pendingMutex);
                pushPendingLocked(queue, std::move(job));
            }
            askCommit(queue);
        }, [&] {
            finishReplayed(operation, *resolved, dispatch);
            Loop::QueueFor(queue).Push(std::move(item));
            notePushed(operation);
        });
    }

    void verifyReplay(const BuiltDrawJob& job, const ResolvedDraw* full) {
        Plans::Note(Plans::Count::VerifyCompared);
        const auto difference = full == nullptr ? std::string("full resolve refused") : Plans::Difference(*job.check, *full);
        if (difference.empty()) return;
        Plans::Note(Plans::Count::VerifyMismatches);
        Plans::Poison(job.operation.structure.key, Plans::Frame());
        const auto code = job.check->stages.empty() ? 0u : job.check->stages.back().program.codeAddress;
        Downgrades::Note(code, Downgrades::Kind::ReplayMismatch, job.dispatch ? 1u : 0u, difference);
    }

    void learnPlan(const BuiltDrawJob& job, const ResolvedDraw& draw) {
        const auto frame = Plans::Frame();
        const auto key = job.operation.structure.key;
        const auto refuse = [&](const char* reason) {
            Plans::Note(Plans::Count::Refused);
            Plans::NoteRefusal(reason);
            auto marker = std::make_shared<Plans::Plan>();
            marker->key = key;
            marker->dispatch = job.dispatch;
            marker->refusal = reason;
            marker->until = frame + Plans::RefusalFrames;
            marker->bytes = sizeof(Plans::Plan);
            Plans::Store(std::move(marker), frame);
        };
        if (!draw.complete) return refuse("incomplete");
        if (!fastStagesEnabled()) return refuse("fast stages off");
        if (job.learned.size() != draw.stages.size() || draw.stages.empty()) return refuse("stages not learned");
        if (job.patch.size() != job.operation.structure.patchCount) return refuse("patch truncated");
        auto plan = std::make_shared<Plans::Plan>();
        plan->key = key;
        plan->dispatch = job.dispatch;
        plan->patchCount = static_cast<std::uint32_t>(job.patch.size());
        Plans::LearnPatch(*plan, job.patch);
        std::vector<Plans::StageSource> sources;
        if (job.dispatch) {
            if (draw.stages.size() != 1u || job.programs.computeSnapshot == nullptr || !job.programs.compute.has_value()) return refuse("dispatch without its program");
            plan->compute = job.programs.compute;
            auto applied = *job.programs.compute;
            ApplyPartialThreads(applied, job.operation.dispatch, job.queueState.shader);
            plan->partialThreads = applied.partialThreads;
            Plans::StageSource source;
            source.snapshot = job.programs.computeSnapshot;
            source.address = draw.stages.front().program.codeAddress;
            source.type = 0u;
            source.resourceRegister = 0x213u;
            source.userDataBase = 0x240u;
            source.compute = true;
            sources.push_back(std::move(source));
        } else {
            const auto& decode = job.programs.decode;
            const auto& stages = decode.state.stages;
            if (stages.mesh || stages.tessellation || stages.tessellationGeometry) return refuse("mesh or tessellation");
            if (decode.programs.size() != draw.stages.size()) return refuse("program count");
            for (const auto& program : decode.programs) {
                if (program.snapshot == nullptr) return refuse("program without a snapshot");
                if (program.merged) return refuse("merged program");
                if (program.tailContinuation != nullptr) return refuse("user data tail continuation");
                const auto stage = program.binary.stage;
                if (stage != ShaderRecompiler::ShaderStage::Vertex && stage != ShaderRecompiler::ShaderStage::Fragment) return refuse("stage kind");
                Plans::StageSource source;
                source.snapshot = program.snapshot;
                source.address = program.binary.codeAddress;
                source.type = stage == ShaderRecompiler::ShaderStage::Fragment ? 1u : 2u;
                source.resourceRegister = program.resourceRegister;
                source.userDataBase = program.userDataBase;
                source.hiddenUserWords = 8u - std::min(program.firstUserSgpr, 8u);
                source.nullPixel = program.nullPixel;
                source.decodesVertex = stage != ShaderRecompiler::ShaderStage::Fragment;
                if (job.submission == nullptr || job.submission->shaders == nullptr || lookupProgram(job.submission->shaders.get(), source.address, source.type) != program.snapshot) return refuse("program snapshot not stable");
                sources.push_back(std::move(source));
            }
            if (draw.state == nullptr) return refuse("no state");
            plan->targetUses.assign(draw.uses.begin() + static_cast<std::ptrdiff_t>(draw.targetBegin), draw.uses.begin() + static_cast<std::ptrdiff_t>(draw.targetEnd));
            plan->state = draw.state;
            Plans::OverlapPattern(draw, plan->overlaps);
        }
        for (std::size_t index = 0; index < draw.stages.size(); ++index) {
            const auto& resolved = draw.stages[index];
            const auto& learned = job.learned[index];
            if (!learned.plannable) return refuse(learned.refusal != nullptr ? learned.refusal : "stage not plannable");
            if (resolved.program.readList == nullptr) return refuse("stage without a read list");
            const bool servedTable = resolved.tableMap != nullptr && resolved.tableMap == servedTableMap();
            if (resolved.tableMap != nullptr && !servedTable) return refuse("image tables");
            const bool cpuTableMap = false;
            if (!resolved.program.targetMerges.empty()) return refuse("target merges");
            if (resolved.program.capture == nullptr || resolved.program.variant == nullptr || resolved.program.result == nullptr) return refuse("stage without its program");
            if (resolved.program.stage != (job.dispatch ? ShaderRecompiler::ShaderStage::Compute : job.programs.decode.programs[index].binary.stage) || resolved.program.codeAddress != sources[index].address) return refuse("stage order");
            bool allDirectImagesDeferred = learned.owners.empty() && !resolved.deferredImages.empty();
            std::vector<std::uint16_t> deferredImageIndex;
            std::vector<std::uint16_t> deferredUseIndex;
            if (allDirectImagesDeferred) {
                const auto imageCount = resolved.program.capture->snapshot.images.size();
                deferredImageIndex.reserve(resolved.deferredImages.size());
                deferredUseIndex.reserve(resolved.deferredImages.size());
                std::vector<std::uint8_t> useClaimed(learned.imageUses.size(), 0u);
                for (const auto& deferred : resolved.deferredImages) {
                    if ((deferred.request.flags & Heap::RequestFlag::Written) != 0u || deferred.request.resource >= imageCount || deferred.request.resource > 0xfffeu) {
                        allDirectImagesDeferred = false;
                        break;
                    }
                    deferredImageIndex.push_back(static_cast<std::uint16_t>(deferred.request.resource));
                    std::uint16_t matchedUse = 0xffffu;
                    try {
                        const auto baseAddr = Graphics::DecodeTextureResource(deferred.request.words).baseAddress;
                        if (baseAddr != 0u) {
                            const bool isWrite = (deferred.request.flags & Heap::RequestFlag::Written) != 0u;
                            for (std::size_t u = 0; u < learned.imageUses.size() && u <= 0xfffeu; ++u) {
                                if (useClaimed[u] == 0u && learned.imageUses[u].memory.address == baseAddr && learned.imageUses[u].write == isWrite) {
                                    useClaimed[u] = 1u;
                                    matchedUse = static_cast<std::uint16_t>(u);
                                    break;
                                }
                            }
                        }
                    } catch (const std::exception&) {
                    }
                    if (matchedUse == 0xffffu) {
                        allDirectImagesDeferred = false;
                        break;
                    }
                    deferredUseIndex.push_back(matchedUse);
                }
                if (allDirectImagesDeferred && !std::ranges::all_of(useClaimed, [](std::uint8_t claimed) { return claimed != 0u; })) {
                    allDirectImagesDeferred = false;
                }
                if (!allDirectImagesDeferred) {
                    deferredImageIndex.clear();
                    deferredUseIndex.clear();
                }
            }
            plan->stages.push_back({std::move(sources[index]), resolved.program, resolved.slots, resolved.deferredImages, learned, resolved.tableMap, cpuTableMap, allDirectImagesDeferred, std::move(deferredImageIndex), std::move(deferredUseIndex)});
        }
        plan->layout = draw.layout;
        plan->bytes = Plans::EstimateBytes(*plan);
        Plans::Note(Plans::Count::Learned);
        if (Plans::IsIndirectDraw(job.operation)) Plans::Note(Plans::Count::IndirectLearned);
        Plans::Store(std::move(plan), frame);
    }

    bool deferBehindBuilds(const Operation& operation, const ResolveInput& state) {
        if (operation.queue < FastQueueCounts && pendingQueueCounts[operation.queue].load(std::memory_order_acquire) == 0u) return false;
        auto job = std::make_shared<BuiltDrawJob>();
        job->operation = operation;
        job->passthrough = true;
        job->done.store(true, std::memory_order_release);
        {
            std::lock_guard pendingLock(pendingMutex);
            auto found = pendingBuilds.find(operation.queue);
            if (found == pendingBuilds.end() || found->second.empty()) return false;
        }
        job->item = loopItem(operation, nullptr, state);
        {
            std::lock_guard pendingLock(pendingMutex);
            pushPendingLocked(operation.queue, std::move(job));
        }
        askCommit(operation.queue);
        return true;
    }

    void askCommit(std::uint32_t queue) {
        {
            std::lock_guard lock(commitThreadMutex);
            commitAsked.insert(queue);
            if (!commitThreadStarted) {
                commitThreadStarted = true;
                std::thread([this] {
                    AgcDriver::DriverDetail::NameDriverThread("rc commit");
                    commitLoop();
                }).detach();
            }
        }
        commitThreadCv.notify_one();
    }

    void commitLoop() {
        for (;;) {
            std::set<std::uint32_t> queues;
            {
                std::unique_lock lock(commitThreadMutex);
                commitThreadCv.wait(lock, [&] { return !commitAsked.empty(); });
                queues.swap(commitAsked);
            }
            for (const auto queue : queues) commitReady(queue);
        }
    }

    SrwMutex& commitMutexFor(std::uint32_t queue) {
        std::lock_guard pendingLock(pendingMutex);
        auto& slot = commitMutexes[queue];
        if (slot == nullptr) slot = std::make_unique<SrwMutex>();
        return *slot;
    }

    std::shared_ptr<BuiltDrawJob> takeReady(std::uint32_t queue, std::size_t keepLimit, std::shared_ptr<BuiltDrawJob>& waitFor) {
        std::lock_guard pendingLock(pendingMutex);
        auto found = pendingBuilds.find(queue);
        if (found == pendingBuilds.end() || found->second.size() <= keepLimit) return nullptr;
        if (!found->second.front()->done.load(std::memory_order_acquire)) {
            waitFor = found->second.front();
            return nullptr;
        }
        auto job = std::move(found->second.front());
        found->second.pop_front();
        if (queue < FastQueueCounts) pendingQueueCounts[queue].fetch_sub(1u, std::memory_order_acq_rel);
        return job;
    }

    struct LaneWaitTally {
        std::uint64_t jobs = 0;
        std::uint64_t waited = 0;
        std::uint64_t queued = 0;
        std::uint64_t build = 0;
        std::uint64_t delay = 0;
        std::uint64_t parked = 0;
        std::uint64_t slow = 0;
        std::array<std::uint64_t, PhaseCount> phases{};
        ShaderMemory::ThreadCosts memory;
        std::uint64_t readBack = 0;
        MemoryCore::FlushCosts flush;
    };

    void noteLaneWait(const BuiltDrawJob& job, std::uint64_t codeAddress) {
        std::lock_guard lock(laneWaitMutex);
        auto& all = laneWaitTotals;
        all.jobs++;
        all.build += job.buildNanoseconds;
        all.parked += job.parkedNanoseconds;
        if (job.buildNanoseconds >= 200'000u) all.slow++;
        const auto started = job.startedAt.load(std::memory_order_relaxed);
        if (started > job.submittedAt) all.delay += static_cast<std::uint64_t>(started - job.submittedAt);
        const auto waited = job.laneWaitQueued + job.laneWaitBuilding;
        if (waited != 0u) {
            auto& entry = laneWaits[Downgrades::ProgramHash(codeAddress)];
            entry.jobs++;
            entry.waited += waited;
            entry.queued += job.laneWaitQueued;
            entry.build += job.buildNanoseconds;
            entry.parked += job.parkedNanoseconds;
            for (std::size_t phase = 0; phase < PhaseCount; ++phase) entry.phases[phase] += job.programs.nanoseconds[phase];
            entry.memory.slowReads += job.memoryCosts.slowReads;
            entry.memory.slowNanoseconds += job.memoryCosts.slowNanoseconds;
            entry.memory.prepareNanoseconds += job.memoryCosts.prepareNanoseconds;
            entry.memory.pages += job.memoryCosts.pages;
            entry.memory.spanNanoseconds += job.memoryCosts.spanNanoseconds;
            entry.memory.guardNanoseconds += job.memoryCosts.guardNanoseconds;
            entry.memory.flushNanoseconds += job.memoryCosts.flushNanoseconds;
            entry.memory.mirrorNanoseconds += job.memoryCosts.mirrorNanoseconds;
            entry.readBack += job.readBackNanoseconds;
            entry.flush.lockWait += job.flushCosts.lockWait;
            entry.flush.staged += job.flushCosts.staged;
            entry.flush.protect += job.flushCosts.protect;
            all.waited += waited;
            all.queued += job.laneWaitQueued;
        }
        const auto now = watchNow();
        if (laneWaitReported == 0) laneWaitReported = now;
        if (now - laneWaitReported < 10'000'000'000ll) return;
        laneWaitReported = now;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> order;
        for (const auto& [hash, entry] : laneWaits) order.emplace_back(entry.waited, hash);
        std::sort(order.begin(), order.end(), std::greater<>());
        std::string line;
        for (std::size_t index = 0; index < order.size() && index < 12u; ++index) {
            const auto& entry = laneWaits[order[index].second];
            const auto each = [&](std::uint64_t value) { return entry.jobs != 0u ? value / 1e3 / static_cast<double>(entry.jobs) : 0.0; };
            const auto count = [&](std::uint64_t value) { return entry.jobs != 0u ? static_cast<double>(value) / static_cast<double>(entry.jobs) : 0.0; };
            char text[640];
            std::snprintf(text, sizeof(text), "; %016llx %llu jobs waited %.1f ms (queued %.1f), build %.0f us each (parked %.0f; decode %.0f, prepare %.0f, capture %.0f, materialize %.0f, variant %.0f; slow reads %.1f taking %.0f, pages %.1f prepared in %.0f: span %.0f, guard %.0f, flush %.0f, mirror %.0f; read back %.0f, lock wait %.0f, staged %.0f, protect %.0f)",static_cast<unsigned long long>(order[index].second), static_cast<unsigned long long>(entry.jobs), entry.waited / 1e6, entry.queued / 1e6, each(entry.build), each(entry.parked), each(entry.phases[PhaseDecode]), each(entry.phases[PhasePrepare]), each(entry.phases[PhaseCapture]), each(entry.phases[PhaseMaterialize]), each(entry.phases[PhaseVariant]), count(entry.memory.slowReads), each(entry.memory.slowNanoseconds), count(entry.memory.pages), each(entry.memory.prepareNanoseconds), each(entry.memory.spanNanoseconds), each(entry.memory.guardNanoseconds), each(entry.memory.flushNanoseconds), each(entry.memory.mirrorNanoseconds), each(entry.readBack), each(entry.flush.lockWait), each(entry.flush.staged), each(entry.flush.protect));
            line += text;
        }
        std::fprintf(stderr, "[recode-lane-waits] 10 s: %llu jobs (%llu of them built in 200 us or more, %.1f ms parked in all), build %.0f us and start delay %.0f us each; lane waited %.1f ms on %zu programs (%.1f ms on jobs not yet started)%s\n", static_cast<unsigned long long>(all.jobs), static_cast<unsigned long long>(all.slow), all.parked / 1e6, all.jobs != 0u ? all.build / 1e3 / static_cast<double>(all.jobs) : 0.0, all.jobs != 0u ? all.delay / 1e3 / static_cast<double>(all.jobs) : 0.0, all.waited / 1e6, laneWaits.size(), all.queued / 1e6, line.c_str());
        laneWaits.clear();
        laneWaitTotals = {};
    }

    SrwMutex laneWaitMutex;
    std::unordered_map<std::uint64_t, LaneWaitTally> laneWaits;
    LaneWaitTally laneWaitTotals;
    std::int64_t laneWaitReported = 0;

    void commitJob(std::uint32_t queue, BuiltDrawJob& job) {
        if (job.passthrough) {
            if (job.replayed && job.item.resolved != nullptr) finishReplayed(job.operation, *job.item.resolved, job.dispatch);
            Loop::QueueFor(queue).Push(std::move(job.item));
            notePushed(job.operation);
            return;
        }
        StageCosts::Note(StageCosts::Stage::Resolve, 0u, 1u);
        std::shared_ptr<const ResolvedDraw> draw;
        std::shared_ptr<VulkanDevice> device;
        const Graphics::Context* bound = nullptr;
        if (checksParallelBuilds()) waitCapturedWriters(queue);
        {
            std::lock_guard lock(mutex);
            if (checksParallelBuilds()) checkBuiltDraw(job);
            auto* learned = job.learn ? &job.learned : nullptr;
            draw = job.dispatch ? finishBuiltDispatch(job, learned) : finishBuiltDraw(job, learned);
            device = attached;
            bound = context.get();
        }
        if (job.check != nullptr) verifyReplay(job, draw.get());
        if (job.learn && draw != nullptr) learnPlan(job, *draw);
        noteWriters(job.operation, draw.get());
        if (tracesLaneWaits()) noteLaneWait(job, draw != nullptr && !draw->stages.empty() ? draw->stages.back().program.codeAddress : 0u);
        if (draw != nullptr && device != nullptr && bound != nullptr) {
            if (job.dispatch) Record::PrebuildDispatch(*bound, *device, *draw);
            else static_cast<void>(Record::RecordDrawPipelinePending(*bound, *draw, false));
        }
        if (!job.dispatch && draw != nullptr && job.item.parameters) job.item.offsetRefusal = ApplyDrawOffsets(*draw, *job.item.parameters);
        job.item.resolved = std::move(draw);
        Loop::QueueFor(queue).Push(std::move(job.item));
        notePushed(job.operation);
    }

    void commitReady(std::uint32_t queue) {
        auto& commitMutex = commitMutexFor(queue);
        std::lock_guard commitLock(commitMutex);
        const auto previous = currentResolvingQueue();
        setResolvingQueue(queue);
        for (;;) {
            std::shared_ptr<BuiltDrawJob> waitFor;
            auto job = takeReady(queue, 0u, waitFor);
            if (job == nullptr) break;
            const InFlightRelease release{this, queue};
            try {
                commitJob(queue, *job);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "[recode-resolve] commit on a builder threw: %s\n", error.what());
                job->item.resolved = nullptr;
                Loop::QueueFor(queue).Push(std::move(job->item));
                notePushed(job->operation);
            }
        }
        setResolvingQueue(previous);
    }

    bool lockForCommit(std::unique_lock<SrwMutex>& commitLock, std::uint32_t queue, std::size_t keepLimit) {
        if (keepLimit != 0u && queue < FastQueueCounts) {
            constexpr auto SpinLimit = std::chrono::microseconds(100);
            const auto started = std::chrono::steady_clock::now();
            while (!commitLock.try_lock()) {
                if (pendingQueueCounts[queue].load(std::memory_order_acquire) <= keepLimit) return false;
                if (std::chrono::steady_clock::now() - started >= SpinLimit) {
                    commitLock.lock();
                    return true;
                }
                Waits::Pause();
            }
            return true;
        }
        commitLock.lock();
        return true;
    }

    void drainQueue(std::uint32_t queue, std::size_t keepLimit = 0u, bool onlyReady = false, const char* why = nullptr) {
        if (queue < FastQueueCounts) {
            if (onlyReady) {
                if (pendingQueueCounts[queue].load(std::memory_order_acquire) == 0u) return;
            } else if (keepLimit == 0u) {
                if (inFlightQueueCounts[queue].load(std::memory_order_acquire) == 0u) return;
            } else {
                if (pendingQueueCounts[queue].load(std::memory_order_acquire) <= keepLimit) return;
            }
        }
        auto& commitMutex = commitMutexFor(queue);
        for (;;) {
            std::shared_ptr<BuiltDrawJob> waitFor;
            {
                std::unique_lock commitLock(commitMutex, std::defer_lock);
                if (onlyReady) {
                    if (!commitLock.try_lock()) return;
                } else if (!lockForCommit(commitLock, queue, keepLimit)) {
                    return;
                }
                for (;;) {
                    auto job = takeReady(queue, keepLimit, waitFor);
                    if (job == nullptr) break;
                    const InFlightRelease release{this, queue};
                    commitJob(queue, *job);
                }
            }
            if (waitFor == nullptr || onlyReady) return;
            const auto wallStarted = std::chrono::steady_clock::now();
            const bool queued = tracesLaneWaits() && waitFor->startedAt.load(std::memory_order_relaxed) == 0;
            {
                const LaneStage watched(queue, why != nullptr ? why : waitFor->dispatch ? "awaiting a pooled dispatch build" : "awaiting a pooled draw build");
                std::unique_lock doneLock(waitFor->doneMutex);
                waitFor->doneCv.wait(doneLock, [&] { return waitFor->done.load(std::memory_order_acquire); });
            }
            if (tracesLaneWaits()) {
                const auto waited = elapsed(wallStarted);
                if (queued) {
                    const auto started = waitFor->startedAt.load(std::memory_order_relaxed);
                    const auto now = watchNow();
                    const auto building = started > 0 && now > started ? static_cast<std::uint64_t>(now - started) : 0u;
                    waitFor->laneWaitBuilding += std::min(building, waited);
                    waitFor->laneWaitQueued += waited - std::min(building, waited);
                } else {
                    waitFor->laneWaitBuilding += waited;
                }
            }
            StageCosts::Note(StageCosts::Stage::Resolve, elapsed(wallStarted), 0u);
        }
    }

    void drainAllQueues() {
        std::vector<std::uint32_t> queues;
        {
            std::lock_guard pendingLock(pendingMutex);
            for (const auto& [queue, list] : pendingBuilds) {
                if (!list.empty()) queues.push_back(queue);
            }
        }
        for (const auto queue : queues) drainQueue(queue);
    }

    std::shared_ptr<const ResolvedDraw> resolve(const Operation& operation, const ResolveInput& state) {
        totals.draws++;
        const auto* submission = state.CurrentSubmission();
        if (refill == nullptr || submission == nullptr || submission->shaders == nullptr) {
            totals.noDevice++;
            noteRefusal("no device");
            return nullptr;
        }
        const auto started = std::chrono::steady_clock::now();
        std::string reason;
        ProgramSet programs;
        const ProgramInputs inputs{state.Live(), *submission->shaders, *context, target, fixedSlots, &templates, verifyTemplates()};
        const bool built = BuildPrograms(inputs, operation.draw, programs, reason);
        for (std::size_t phase = 0; phase < PhaseCount; ++phase) totals.phases[phase] += programs.nanoseconds[phase];
        if (programs.templateMismatches != 0) {
            totals.templateMismatches += programs.templateMismatches;
            totals.templateMismatch = programs.templateMismatch;
        }
        if (!built) {
            std::vector<GuestUse> targets;
            TargetUses(state.Live(), targets);
            noteTargetWrites(targets);
            refuse(totals, reason);
            noteProgram(totals.programNanoseconds, started);
            return nullptr;
        }
        const auto slotsStarted = std::chrono::steady_clock::now();
        noteProgram(totals.programNanoseconds, started);
        if (!firstBuilt) {
            firstBuilt = true;
            std::fprintf(stderr, "[recode-resolve] first program set: %zu stages\n", programs.stages.size());
        }
        ResolvedDraw draw{operation, {}, {}, true};
        const auto& facts = operation.draw;
        if (facts.indexed && facts.indexAddress != 0u) draw.uses.push_back({facts.indexAddress, static_cast<std::uint64_t>(facts.indexCount) * facts.indexSize, false});
        if (facts.indirect) {
            totals.indirect++;
            if (facts.indirectAddress != 0u && facts.indirectBytes != 0u) draw.uses.push_back({facts.indirectAddress, facts.indirectBytes, false});
            else draw.complete = false;
            if (facts.countAddress != 0u) draw.uses.push_back({facts.countAddress, sizeof(std::uint32_t), false});
        }
        draw.decodeReads = programs.decodeReads;
        for (const auto& [address, size] : draw.decodeReads) {
            if (address != 0u && size != 0u) draw.uses.push_back({address, size, false});
        }
        const auto beforeTargets = draw.uses.size();
        TargetUses(programs.decode.state, draw.uses);
        noteTargetWrites(std::span<const GuestUse>(draw.uses).subspan(beforeTargets));
        totals.targetUses += draw.uses.size() - beforeTargets;
        draw.targetBegin = beforeTargets;
        draw.targetEnd = draw.uses.size();
        draw.state = std::make_shared<const Graphics::State>(programs.decode.state);
        draw.offsets = frontOffsets(programs);
        return resolveStages(totals, std::move(draw), programs, inputs.queue, beforeTargets, slotsStarted);
    }

    std::shared_ptr<const ResolvedDraw> resolveDispatch(const Operation& operation, const ResolveInput& state) {
        dispatchTotals.draws++;
        const auto* submission = state.CurrentSubmission();
        if (refill == nullptr || submission == nullptr || submission->shaders == nullptr) {
            dispatchTotals.noDevice++;
            noteRefusal("no device");
            return nullptr;
        }
        const auto started = std::chrono::steady_clock::now();
        std::string reason;
        ProgramSet programs;
        ProgramInputs inputs{state.Live(), *submission->shaders, *context, target, fixedSlots, &templates, verifyTemplates()};
        inputs.computeWave32 = &computeWave32;
        inputs.computeWave64 = &computeWave64;
        const bool built = BuildComputeProgram(inputs, operation.dispatch, programs, reason);
        for (std::size_t phase = 0; phase < PhaseCount; ++phase) dispatchTotals.phases[phase] += programs.nanoseconds[phase];
        noteProgram(dispatchTotals.programNanoseconds, started);
        if (!built) {
            refuse(dispatchTotals, reason);
            return nullptr;
        }
        const auto slotsStarted = std::chrono::steady_clock::now();
        ResolvedDraw dispatch{operation, {}, {}, true};
        const auto& facts = operation.dispatch;
        if (facts.indirect) {
            dispatchTotals.indirect++;
            if (facts.indirectAddress != 0u) dispatch.uses.push_back({facts.indirectAddress, 3u * sizeof(std::uint32_t), false});
            else dispatch.complete = false;
        }
        dispatch.decodeReads = programs.decodeReads;
        for (const auto& [address, size] : dispatch.decodeReads) {
            if (address != 0u && size != 0u) dispatch.uses.push_back({address, size, false});
        }
        const auto beforeTargets = dispatch.uses.size();
        auto resolved = resolveStages(dispatchTotals, std::move(dispatch), programs, inputs.queue, beforeTargets, slotsStarted);
        if (resolved != nullptr && !resolved->stages.empty() && ChecksReads(resolved->stages.front().program.codeAddress)) {
            resolved->readHashes.clear();
            for (std::size_t index = 0; index < resolved->uses.size(); ++index) {
                const auto& use = resolved->uses[index];
                resolved->readHashes.push_back(use.write || index >= resolved->imageBegin || use.size > (1ull << 20u) ? 0u : HashGuestRange(use.address, use.size));
            }
        }
        return resolved;
    }

    static void prepareAnalysis(const StageProgram& stage) {
        if (stage.result == nullptr || stage.variant == nullptr) return;
        struct Prepared {
            const void* result = nullptr;
            const void* variant = nullptr;
            const void* plan = nullptr;
        };
        static FastTls<std::array<Prepared, 1024>> preparedTls;
        const auto* plan = stage.capture != nullptr ? stage.capture->plan.get() : nullptr;
        const auto mixed = (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(stage.result.get())) * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(stage.variant.get())) * 0xbf58476d1ce4e5b9ull) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(plan)) * 0x94d049bb133111ebull);
        auto& entry = preparedTls.Get()[static_cast<std::size_t>(mixed >> 54u)];
        if (entry.result == stage.result.get() && entry.variant == stage.variant.get() && entry.plan == plan) return;
        const auto& bindings = stage.variant->info.bindings;
        KnownBufferAnalyzer::Get().Submit(stage.result->spirv, bindings.KnownBufferDword(), bindings.knownBufferCount, Graphics::CollectKnownBufferGuestBases(stage.variant->info, plan));
        entry = {stage.result.get(), stage.variant.get(), plan};
    }

    void prepareTables(ProgramSet& programs) {
        for (const auto& stage : programs.stages) prepareAnalysis(stage);
        if (!memoizesTables()) return;
        for (auto& stage : programs.stages) {
            if (stage.capture == nullptr || stage.variant == nullptr || stage.result == nullptr || !stage.result->directHeap) continue;
            const auto memoKey = stage.variant->artifact.variantId;
            const auto& snapshot = stage.capture->snapshot;
            if (memoKey == 0u || snapshot.tables.tables.empty()) continue;
            if (std::ranges::none_of(stage.result->bindings, [](const ShaderRecompiler::DescriptorBinding& binding) { return binding.role == ShaderRecompiler::DescriptorRole::ImageTableMap; })) continue;
            try {
                const auto& info = stage.variant->info.info;
                auto found = resolutions.FindPrepared(info, snapshot, memoKey, [&] { return ShaderRecompiler::ResourceMaterializer::ResolveImageTablesShared(info, snapshot, memoKey); }, Tables::PrepareTables);
                stage.tables = std::move(found.tables);
                stage.preparedTables = std::move(found.prepared);
            } catch (const std::exception&) {
                stage.tables = nullptr;
                stage.preparedTables = nullptr;
            }
        }
    }

    std::shared_ptr<const ResolvedDraw> resolveStages(Totals& counts, ResolvedDraw draw, ProgramSet& programs, const QueueState& queue, std::size_t beforeTargets, std::chrono::steady_clock::time_point slotsStarted, std::vector<Plans::StageLearn>* learned = nullptr) {
        if (learned != nullptr) learned->clear();
        std::string reason;
        const auto beforeBuffers = draw.uses.size();
        const auto placeholdersBefore = refill->Counts().placeholders;
        auto& imageUses = imageUsesScratch;
        auto& tableUses = tableUsesScratch;
        imageUses.clear();
        tableUses.clear();
        std::uint64_t tablePlaceholdersHere = 0;
        for (auto& stage : programs.stages) {
            const Downgrades::ProgramScope programScope(stage.codeAddress);
            const auto builtTables = std::exchange(stage.tables, nullptr);
            const auto preparedTables = std::exchange(stage.preparedTables, nullptr);
            const bool allowStorage = storageDispatches() && (&counts == &dispatchTotals || storageDraws());
            const bool canFastStage = programs.borderColors.empty() && fastStagesEnabled() && stage.targetMerges.empty() && stage.capture != nullptr && stage.variant != nullptr && stage.result != nullptr;
            const auto* capturePtr = stage.capture.get();
            const auto* variantPtr = stage.variant.get();
            const auto* resultPtr = stage.result.get();
            const std::size_t fastStageSlot = ((reinterpret_cast<std::uintptr_t>(capturePtr) >> 6u) ^ (reinterpret_cast<std::uintptr_t>(variantPtr) >> 6u) ^ (reinterpret_cast<std::uintptr_t>(resultPtr) >> 6u)) & (fastStages.size() - 1u);
            if (!canFastStage) counts.fastStageWhy[0]++;
            if (canFastStage) {
                auto& entry = fastStages[fastStageSlot];
                bool fastHit = entry.capturePtr == capturePtr && entry.variantPtr == variantPtr && entry.resultPtr == resultPtr && entry.allowStorage == allowStorage && !entry.capture.expired() && !entry.variant.expired() && !entry.result.expired();
                if (entry.capturePtr == nullptr) counts.fastStageWhy[1]++;
                else if (entry.capturePtr != capturePtr && entry.variantPtr == variantPtr && entry.resultPtr == resultPtr) counts.fastStageWhy[2]++;
                else if (entry.capturePtr != capturePtr) counts.fastStageWhy[3]++;
                else if (!fastHit) counts.fastStageWhy[4]++;
                const bool pointersMatched = fastHit;
                if (fastHit && !entry.nonDeferredImageSpans.empty()) {
                    if (entry.storageWrittenVersion != storageWrittenVersion.load(std::memory_order_relaxed)) {
                        fastHit = false;
                    } else {
                        const auto now = memo->Now();
                        if (now.shared != entry.stamps.shared || now.images != entry.stamps.images) {
                            for (const auto& span : entry.nonDeferredImageSpans) {
                                if (Events::Shared().ChangedSince(span.address, span.bytes, entry.stamps.shared) || Events::Images().ChangedSince(span.address, span.bytes, entry.stamps.images)) {
                                    fastHit = false;
                                    break;
                                }
                            }
                        }
                    }
                }
                std::vector<std::shared_ptr<const void>> lockedOwners;
                if (fastHit) {
                    lockedOwners.reserve(entry.owners.size());
                    for (const auto& weakOwner : entry.owners) {
                        auto locked = weakOwner.lock();
                        if (locked == nullptr) {
                            fastHit = false;
                            break;
                        }
                        lockedOwners.push_back(std::move(locked));
                    }
                }
                if (pointersMatched && !fastHit) counts.fastStageWhy[4]++;
                if (fastHit) {
                    counts.fastStageHits++;
                    if (Downgrades::Active()) {
                        for (const auto& [code, message] : entry.samplerDowngrades) Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, code, message);
                    }
                    draw.uses.insert(draw.uses.end(), entry.bufferUses.begin(), entry.bufferUses.end());
                    ResolvedStage resolved{std::move(stage), entry.slots, {}, std::move(lockedOwners), entry.deferredImages, entry.knownBuffers};
                    if (!PatchSlots(*resolved.program.result, resolved.slots, resolved.program.words, reason)) {
                        refuse(counts, reason);
                        noteSlots(counts, slotsStarted);
                        return nullptr;
                    }
                    imageUses.insert(imageUses.end(), entry.imageUses.begin(), entry.imageUses.end());
                    counts.slots += resolved.slots.size();
                    const auto beforeStageTableUses = tableUses.size();
                    std::uint64_t stageTablePlaceholders = 0;
                    if (entry.gpuServed) {
                        if (entry.hasTableMap) resolved.tableMap = servedTableMap();
                        counts.tableStages++;
                    } else if (entry.hasTableMap) {
                        const auto partStarted = std::chrono::steady_clock::now();
                        const auto tablePlaceholders = refill->Counts().placeholders;
                        const auto mirrorsBefore = mirror->Counts();
                        if (entry.tables != nullptr) resolved.tableMap = mirror->Build(entry.tables, reason, &tableUses);
                        const auto mirrorSpent = elapsed(partStarted);
                        counts.mirrorNanoseconds += mirrorSpent;
                        const auto mirrorsAfter = mirror->Counts();
                        if (mirrorsAfter.unchanged != mirrorsBefore.unchanged) counts.mirrorUnchangedNanoseconds += mirrorSpent;
                        else if (mirrorsAfter.inPlace != mirrorsBefore.inPlace) counts.mirrorInPlaceNanoseconds += mirrorSpent;
                        if (resolved.tableMap == nullptr) {
                            refuse(counts, reason);
                            noteSlots(counts, slotsStarted);
                            return nullptr;
                        }
                        stageTablePlaceholders = refill->Counts().placeholders - tablePlaceholders;
                        tablePlaceholdersHere += stageTablePlaceholders;
                        counts.tableStages++;
                    }
                    if (learned != nullptr) {
                        Plans::StageLearn learn;
                        const bool badTable = entry.hasTableMap && !entry.gpuServed && (stageTablePlaceholders != 0u || resolved.tableMap == nullptr || !resolved.tableMap->owners.empty());
                        learn.refusal = badTable ? "image table owners" : nullptr;
                        learn.plannable = learn.refusal == nullptr;
                        if (entry.gpuServed && learn.plannable) {
                            if (auto* table = GpuImages::Installed(); table != nullptr) table->NoteEligible(false, true);
                        }
                        learn.stamps = entry.stamps;
                        learn.storageWrittenVersion = entry.storageWrittenVersion;
                        learn.owners = entry.owners;
                        learn.imageUses = entry.imageUses;
                        if (entry.hasTableMap && !entry.gpuServed) learn.tableUses.assign(tableUses.begin() + static_cast<std::ptrdiff_t>(beforeStageTableUses), tableUses.end());
                        learn.imageSpans = entry.nonDeferredImageSpans;
                        learn.samplerDowngrades = entry.samplerDowngrades;
                        learned->push_back(std::move(learn));
                    }
                    draw.stages.push_back(std::move(resolved));
                    continue;
                }
            }
            const auto beforeStageUses = draw.uses.size();
            const auto beforeStageImageUses = imageUses.size();
            const auto stagePlaceholdersBefore = refill->Counts().placeholders;
            const auto beforeStamps = memo->Now();
            const auto beforeStorageVer = storageWrittenVersion.load(std::memory_order_relaxed);
            auto partStarted = std::chrono::steady_clock::now();
            std::vector<KnownBufferMemo> knownMemo;
            bufferUses(stage.variant, stage.capture->plan, stage.capture->snapshot, draw.uses, &knownMemo);
            counts.bufferNanoseconds += elapsed(partStarted);
            partStarted = std::chrono::steady_clock::now();
            auto& requests = requestsScratch;
            requests.clear();
            if (stage.result->directHeap) {
                Heap::SlotStatistics statistics;
                const ShaderRecompiler::ResourceSnapshot* snapshot = &stage.capture->snapshot;
                ShaderRecompiler::ResourceSnapshot merged;
                if (!stage.targetMerges.empty() && snapshot->images.size() + stage.targetMerges.size() == stage.variant->info.info.images.size()) {
                    merged = *snapshot;
                    for (const auto& words : stage.targetMerges) {
                        ShaderRecompiler::DescriptorValue descriptor;
                        std::ranges::copy(words, descriptor.dwords.begin());
                        descriptor.dwordCount = 8u;
                        descriptor.availableDwordMask = 0xffu;
                        merged.images.push_back(descriptor);
                    }
                    snapshot = &merged;
                }
                if (!Heap::BuildSlotRequests(stage.variant->info, *snapshot, requests, statistics, reason, allowStorage)) {
                    refuse(counts, reason);
                    noteSlots(counts, slotsStarted);
                    return nullptr;
                }
            }
            if (!programs.borderColors.empty()) {
                for (auto& request : requests) {
                    if (!(request.flags & Heap::RequestFlag::Sampler)) continue;
                    const auto index = Graphics::BorderColorTableIndex(std::span(request.words).first(4));
                    if (!index) continue;
                    const auto found = std::ranges::find_if(programs.borderColors, [&](const auto& entry) { return entry.first == *index; });
                    if (found == programs.borderColors.end()) {
                        refuse(counts, "missing captured border color");
                        noteSlots(counts, slotsStarted);
                        return nullptr;
                    }
                    request.flags |= Heap::RequestFlag::TableColor;
                    std::ranges::copy(found->second, request.words.begin() + 4);
                }
            }
            counts.requestNanoseconds += elapsed(partStarted);
            std::vector<std::pair<std::uint32_t, const char*>> stageSamplerDowngrades;
            if (Downgrades::Active()) {
                for (std::size_t index = 0; index < requests.size(); ++index) {
                    const auto& request = requests[index];
                    if ((request.flags & Heap::RequestFlag::Sampler) == 0u) continue;
                    if (((request.words[0] >> 20u) & 1u) != 0u) {
                        const char* msg = "sampler forces sRGB decoding; its texture is bound without an sRGB view";
                        Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, static_cast<std::uint32_t>(index), msg);
                        stageSamplerDowngrades.emplace_back(static_cast<std::uint32_t>(index), msg);
                    }
                    if (((request.words[0] >> 15u) & 1u) != 0u && (request.flags & Heap::RequestFlag::Unnormalized) == 0u) {
                        const char* msg = "sampler uses unnormalized coordinates; bound as normalized";
                        Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, static_cast<std::uint32_t>(index), msg);
                        stageSamplerDowngrades.emplace_back(static_cast<std::uint32_t>(index), msg);
                    }
                }
                std::uint32_t bindingIndex = 0;
                for (const auto& binding : stage.result->bindings) {
                    const auto any = [](const ShaderRecompiler::ElementFlags& flags) {
                        for (std::size_t element = 0; element < flags.size(); ++element) {
                            if (flags[element]) return true;
                        }
                        return false;
                    };
                    bool unnormalizedAcrossLevels = false;
                    for (std::size_t element = 0; element < binding.imageUnnormalized.size(); ++element) {
                        if (binding.imageUnnormalized[element] && (element >= binding.imageUnnormalizedBaseLevel.size() || !binding.imageUnnormalizedBaseLevel[element])) unnormalizedAcrossLevels = true;
                    }
                    if (unnormalizedAcrossLevels) {
                        const char* msg = "image fetched with unnormalized coordinates beyond its base level; bound with all its levels";
                        Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, 0x100u + bindingIndex, msg);
                        stageSamplerDowngrades.emplace_back(0x100u + bindingIndex, msg);
                    }
                    if (any(binding.samplerIntegerBorder)) {
                        const char* msg = "sampler with an integer border colour; bound with a float border";
                        Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, 0x300u + bindingIndex, msg);
                        stageSamplerDowngrades.emplace_back(0x300u + bindingIndex, msg);
                    }
                    ++bindingIndex;
                }
            }
            partStarted = std::chrono::steady_clock::now();
            ResolvedStage resolved{std::move(stage), {}};
            resolved.knownBuffers = std::move(knownMemo);
            if (!refill->Fill(requests, resolved.slots, reason, &imageUses, &resolved.owners, &resolved.deferredImages) ||!PatchSlots(*resolved.program.result, resolved.slots, resolved.program.words, reason)) {
                refuse(counts, reason);
                noteSlots(counts, slotsStarted);
                return nullptr;
            }
            counts.fillNanoseconds += elapsed(partStarted);
            counts.slots += resolved.slots.size();
            const bool hasTableMap = std::ranges::any_of(resolved.program.result->bindings, [](const ShaderRecompiler::DescriptorBinding& binding) { return binding.role == ShaderRecompiler::DescriptorRole::ImageTableMap; });
            std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> resolvedTables;
            const auto beforeStageTableUses = tableUses.size();
            std::uint64_t stageTablePlaceholders = 0;
            const bool gpuServed = resolved.program.capture != nullptr && resolved.program.variant != nullptr && resolved.program.capture->snapshot.tables.tables.empty() && GpuImages::Served(resolved.program.result.get(), resolved.program.variant->info);
            if (gpuServed) {
                if (hasTableMap) resolved.tableMap = servedTableMap();
                counts.tableStages++;
                if (auto* table = GpuImages::Installed(); table != nullptr) table->Register(GpuImages::UsesOf(resolved.program.variant->info, resolved.program.capture->snapshot));
            } else if (hasTableMap) {
                if (!resolved.program.result->directHeap) {
                    refuse(counts, "image tables outside heap mode");
                    noteSlots(counts, slotsStarted);
                    return nullptr;
                }
                std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> tables;
                partStarted = std::chrono::steady_clock::now();
                const auto resolutionsBefore = ShaderRecompiler::ResourceMaterializer::TableReuse().resolutions;
                const auto* stageCapturePtr = resolved.program.capture.get();
                const void* stageVariantPtr = resolved.program.variant.get();
                const auto memoKey = resolved.program.variant->artifact.variantId;
                const bool useFastTable = memoizesTables() && memoKey != 0u;
                const std::size_t fastTableSlot = ((reinterpret_cast<std::uintptr_t>(stageCapturePtr) >> 6u) ^ memoKey) & (fastTables.size() - 1u);
                auto& fastTable = fastTables[fastTableSlot];
                if (useFastTable && fastTable.tables != nullptr && fastTable.capturePtr == stageCapturePtr && fastTable.variantPtr == stageVariantPtr && fastTable.memoKey == memoKey && !fastTable.capture.expired()) {
                    tables = fastTable.tables;
                } else if (useFastTable && builtTables != nullptr) {
                    tables = builtTables;
                    fastTable = {resolved.program.capture, stageCapturePtr, stageVariantPtr, memoKey, tables};
                } else {
                    if (++fastMisses % FastSweepMisses == 0u) {
                        for (auto& entry : fastTables) {
                            if (entry.tables != nullptr && entry.capture.expired()) entry = {};
                        }
                        for (auto& entry : fastStages) {
                            if (entry.tables != nullptr && (entry.capture.expired() || entry.variant.expired() || entry.result.expired())) entry = {};
                        }
                    }
                    try {
                        const auto& info = resolved.program.variant->info.info;
                        const auto& snapshot = resolved.program.capture->snapshot;
                        const auto resolveShared = [&] { return ShaderRecompiler::ResourceMaterializer::ResolveImageTablesShared(info, snapshot, memoKey); };
                        tables = useFastTable && !snapshot.tables.tables.empty() ? resolutions.Find(info, snapshot, memoKey, resolveShared) : resolveShared();
                        if (tables != nullptr && useFastTable) fastTable = {resolved.program.capture, stageCapturePtr, stageVariantPtr, memoKey, tables};
                    } catch (const std::exception& error) {
                        reason = std::string("image tables: ") + error.what();
                    }
                }
                const auto tableSpent = elapsed(partStarted);
                counts.tableNanoseconds += tableSpent;
                if (ShaderRecompiler::ResourceMaterializer::TableReuse().resolutions != resolutionsBefore) {
                    counts.tableMisses++;
                    counts.tableMissNanoseconds += tableSpent;
                }
                partStarted = std::chrono::steady_clock::now();
                const auto tablePlaceholders = refill->Counts().placeholders;
                const auto mirrorsBefore = mirror->Counts();
                if (tables != nullptr) resolved.tableMap = mirror->Build(tables, reason, &tableUses, tables == builtTables ? preparedTables.get() : nullptr);
                const auto mirrorSpent = elapsed(partStarted);
                counts.mirrorNanoseconds += mirrorSpent;
                const auto mirrorsAfter = mirror->Counts();
                if (mirrorsAfter.unchanged != mirrorsBefore.unchanged) counts.mirrorUnchangedNanoseconds += mirrorSpent;
                else if (mirrorsAfter.inPlace != mirrorsBefore.inPlace) counts.mirrorInPlaceNanoseconds += mirrorSpent;
                if (resolved.tableMap == nullptr) {
                    refuse(counts, reason);
                    noteSlots(counts, slotsStarted);
                    return nullptr;
                }
                resolvedTables = std::move(tables);
                stageTablePlaceholders = refill->Counts().placeholders - tablePlaceholders;
                tablePlaceholdersHere += stageTablePlaceholders;
                counts.tableStages++;
            }
            if (learned != nullptr) {
                Plans::StageLearn learn;
                const bool placeholders = refill->Counts().placeholders != stagePlaceholdersBefore;
                const bool badTable = hasTableMap && !gpuServed && (stageTablePlaceholders != 0u || resolved.tableMap == nullptr || !resolved.tableMap->owners.empty());
                learn.refusal = !canFastStage ? "stage not memoizable" : badTable ? "image table owners" : placeholders ? "placeholders" : nullptr;
                learn.plannable = learn.refusal == nullptr;
                if (gpuServed && learn.plannable) {
                    if (auto* table = GpuImages::Installed(); table != nullptr) table->NoteEligible(false, true);
                }
                learn.stamps = beforeStamps;
                learn.storageWrittenVersion = beforeStorageVer;
                for (const auto& owner : resolved.owners) learn.owners.push_back(owner);
                learn.imageUses.assign(imageUses.begin() + static_cast<std::ptrdiff_t>(beforeStageImageUses), imageUses.end());
                if (hasTableMap && !gpuServed) learn.tableUses.assign(tableUses.begin() + static_cast<std::ptrdiff_t>(beforeStageTableUses), tableUses.end());
                if (!resolved.owners.empty()) {
                    for (const auto& use : learn.imageUses) {
                        if (use.memory.bytes != 0u) learn.imageSpans.push_back(use.memory);
                    }
                }
                learn.samplerDowngrades = stageSamplerDowngrades;
                learned->push_back(std::move(learn));
            }
            counts.fastStageMisses++;
            if (canFastStage && refill->Counts().placeholders != stagePlaceholdersBefore) counts.fastStageWhy[6]++;
            if (canFastStage && refill->Counts().placeholders == stagePlaceholdersBefore) {
                {
                    auto& entry = fastStages[fastStageSlot];
                    entry.capture = resolved.program.capture;
                    entry.variant = resolved.program.variant;
                    entry.result = resolved.program.result;
                    entry.capturePtr = resolved.program.capture.get();
                    entry.variantPtr = resolved.program.variant.get();
                    entry.resultPtr = resolved.program.result.get();
                    entry.allowStorage = allowStorage;
                    entry.hasTableMap = hasTableMap;
                    entry.gpuServed = gpuServed;
                    entry.stamps = beforeStamps;
                    entry.storageWrittenVersion = beforeStorageVer;
                    entry.bufferUses.assign(draw.uses.begin() + static_cast<std::ptrdiff_t>(beforeStageUses), draw.uses.end());
                    entry.knownBuffers = resolved.knownBuffers;
                    entry.slots = resolved.slots;
                    entry.owners.clear();
                    entry.owners.reserve(resolved.owners.size());
                    for (const auto& owner : resolved.owners) entry.owners.push_back(owner);
                    entry.deferredImages = resolved.deferredImages;
                    entry.imageUses.assign(imageUses.begin() + static_cast<std::ptrdiff_t>(beforeStageImageUses), imageUses.end());
                    entry.nonDeferredImageSpans.clear();
                    if (!resolved.owners.empty()) {
                        for (const auto& use : entry.imageUses) {
                            if (use.memory.bytes != 0u) entry.nonDeferredImageSpans.push_back(use.memory);
                        }
                    }
                    entry.tables = std::move(resolvedTables);
                    entry.samplerDowngrades = std::move(stageSamplerDowngrades);
                }
            }
            draw.stages.push_back(std::move(resolved));
        }
        const auto layoutStarted = std::chrono::steady_clock::now();
        draw.imageBegin = draw.uses.size();
        auto& held = heldScratch;
        held.clear();
        for (auto index = beforeTargets; index < beforeBuffers; ++index) held.emplace_back(draw.uses[index].address, draw.uses[index].address + draw.uses[index].size);
        draw.uses.reserve(draw.uses.size() + tableUses.size() + imageUses.size());
        for (const auto& use : tableUses) {
            const auto useBegin = use.memory.address;
            const auto useEnd = useBegin + use.memory.bytes;
            bool overlapsHeld = false;
            for (const auto& [hBegin, hEnd] : held) {
                if (useBegin < hEnd && hBegin < useEnd) {
                    overlapsHeld = true;
                    break;
                }
            }
            if (!overlapsHeld) {
                draw.uses.push_back({useBegin, use.memory.bytes, use.write});
                counts.tableUses++;
            } else {
                const auto pieces = Tables::Outside({useBegin, useEnd}, held);
                if (pieces.size() != 1u || pieces.front().second - pieces.front().first != use.memory.bytes) counts.tableTargetHolds++;
                for (const auto& [begin, end] : pieces) {
                    draw.uses.push_back({begin, end - begin, use.write});
                    counts.tableUses++;
                }
            }
        }
        counts.tablePlaceholders += tablePlaceholdersHere;
        if (draw.state != nullptr && draw.state->rectList) {
            try {
                rectangles.Expand(draw, queue, target);
            } catch (const std::exception& error) {
                refuse(counts, error.what());
                noteSlots(counts, slotsStarted);
                return nullptr;
            }
        }
        if (draw.stages.size() <= 4u) {
            std::size_t layoutHash = draw.stages.size();
            for (const auto& stage : draw.stages) {
                layoutHash = layoutHash * 1315423911u ^ static_cast<std::size_t>(stage.program.stage) ^ (reinterpret_cast<std::uintptr_t>(stage.program.result.get()) >> 5u);
            }
            auto& fastLayout = fastLayouts[layoutHash & (fastLayouts.size() - 1u)];
            bool fastHit = fastLayout.count == draw.stages.size();
            if (fastHit) {
                for (std::size_t i = 0; i < fastLayout.count; ++i) {
                    if (fastLayout.stages[i] != draw.stages[i].program.stage || fastLayout.results[i] != draw.stages[i].program.result.get() || fastLayout.owners[i].expired()) {
                        fastHit = false;
                        break;
                    }
                }
            }
            if (fastHit) {
                draw.layout = fastLayout.layout;
            } else {
                std::array<Bindings::StageInput, 4> inputsStorage{};
                for (std::size_t i = 0; i < draw.stages.size(); ++i) inputsStorage[i] = {draw.stages[i].program.stage, draw.stages[i].program.result.get()};
                if (!Bindings::Describe(std::span<const Bindings::StageInput>(inputsStorage.data(), draw.stages.size()), draw.layout, reason)) {
                    refuse(counts, reason);
                    noteSlots(counts, slotsStarted);
                    return nullptr;
                }
                fastLayout.count = static_cast<std::uint32_t>(draw.stages.size());
                for (std::size_t i = 0; i < draw.stages.size(); ++i) {
                    fastLayout.stages[i] = draw.stages[i].program.stage;
                    fastLayout.results[i] = draw.stages[i].program.result.get();
                    fastLayout.owners[i] = draw.stages[i].program.result;
                }
                fastLayout.layout = draw.layout;
            }
        } else {
            std::vector<Bindings::StageInput> inputsOfLayout;
            inputsOfLayout.reserve(draw.stages.size());
            for (const auto& stage : draw.stages) inputsOfLayout.push_back({stage.program.stage, stage.program.result.get()});
            if (!Bindings::Describe(inputsOfLayout, draw.layout, reason)) {
                refuse(counts, reason);
                noteSlots(counts, slotsStarted);
                return nullptr;
            }
        }
        Bindings::CountSources(draw.layout, counts.sources);
        counts.bufferUses += draw.uses.size() - beforeBuffers;
        counts.imageUses += imageUses.size();
        for (const auto& use : imageUses) draw.uses.push_back({use.memory.address, use.memory.bytes, use.write});
        if (refill->Counts().placeholders - placeholdersBefore != tablePlaceholdersHere) {
            draw.complete = false;
            counts.placeholderDraws++;
        }
        counts.layoutNanoseconds += elapsed(layoutStarted);
        noteSlots(counts, slotsStarted);
        counts.stages += draw.stages.size();
        counts.uses += draw.uses.size();
        if (!draw.complete) counts.incomplete++;
        counts.resolved++;
        return std::make_shared<const ResolvedDraw>(std::move(draw));
    }

public:
    std::string Line() {
        std::lock_guard lock(mutex);
        char text[768];
        const auto perDraw = [&](std::uint64_t nanoseconds) { return totals.draws == 0 ? 0.0 : static_cast<double>(nanoseconds) / 1000.0 / static_cast<double>(totals.draws); };
        std::snprintf(text, sizeof(text), "[recode-resolve] %llu draws, %llu resolved, %llu refused, %llu without device; %llu stages, %llu slots; programs %.1f us, slots %.1f us per draw", static_cast<unsigned long long>(totals.draws), static_cast<unsigned long long>(totals.resolved), static_cast<unsigned long long>(totals.refused), static_cast<unsigned long long>(totals.noDevice), static_cast<unsigned long long>(totals.stages), static_cast<unsigned long long>(totals.slots), perDraw(totals.programNanoseconds), perDraw(totals.slotNanoseconds));
        std::string line = text;
        std::snprintf(text, sizeof(text), " (buffers %.1f, requests %.1f, fill %.1f, image tables %.1f [%llu misses %.1f], mirror %.1f [unchanged %.1f, in place %.1f], layout %.1f)", perDraw(totals.bufferNanoseconds), perDraw(totals.requestNanoseconds), perDraw(totals.fillNanoseconds), perDraw(totals.tableNanoseconds), static_cast<unsigned long long>(totals.tableMisses), perDraw(totals.tableMissNanoseconds), perDraw(totals.mirrorNanoseconds), perDraw(totals.mirrorUnchangedNanoseconds), perDraw(totals.mirrorInPlaceNanoseconds), perDraw(totals.layoutNanoseconds));
        line += text;
        if (refill != nullptr) {
            const auto refills = refill->Counts();
            const auto slotCounts = table->Counts();
            std::snprintf(text, sizeof(text), "; memo %llu hits, %llu lookups, %llu placeholders, %llu deferred to record; heap %llu writes, %llu recycled, %llu full", static_cast<unsigned long long>(refills.memoHits), static_cast<unsigned long long>(refills.lookups), static_cast<unsigned long long>(refills.placeholders), static_cast<unsigned long long>(refills.deferred), static_cast<unsigned long long>(slotCounts.writes), static_cast<unsigned long long>(slotCounts.recycled), static_cast<unsigned long long>(slotCounts.full));
            line += text;
            if (memo != nullptr) {
                const auto memoCounts = memo->Counts();
                line += " (descriptor memo " + std::to_string(memo->Size()) + " held, " + std::to_string(memoCounts.stale) + " stale, " + std::to_string(memoCounts.expired) + " expired, " + std::to_string(memoCounts.stores) + " stored, " + std::to_string(memoCounts.clears) + " cleared when full)";
            }
        }
        if (mirror != nullptr) {
            const auto mirrors = mirror->Counts();
            std::snprintf(text, sizeof(text), "; tables %llu stages, mirrors %llu built, %llu reused, %llu unchanged, %llu refilled in place, %llu inherited, %zu held (%zu of released tables, %zu named as predecessors), %llu dropped, %llu elements filled, %llu kept, %llu placeholders, %llu reads, %llu target holds", static_cast<unsigned long long>(totals.tableStages), static_cast<unsigned long long>(mirrors.built), static_cast<unsigned long long>(mirrors.reused), static_cast<unsigned long long>(mirrors.unchanged), static_cast<unsigned long long>(mirrors.inPlace), static_cast<unsigned long long>(mirrors.inherited), mirror->Size(), mirror->Expired(), mirror->Named(), static_cast<unsigned long long>(mirrors.dropped),static_cast<unsigned long long>(mirrors.elements), static_cast<unsigned long long>(mirrors.kept), static_cast<unsigned long long>(totals.tablePlaceholders), static_cast<unsigned long long>(totals.tableUses), static_cast<unsigned long long>(totals.tableTargetHolds));
            line += text;
            if (surfaces != nullptr) {
                const auto surfaceCounts = surfaces->TakeCounts();
                line += "; surfaces retired " + std::to_string(surfaceCounts.retired) + ", revived from a parked shape " + std::to_string(surfaceCounts.revived) + " (" + std::to_string(surfaceCounts.revivedElsewhere) + " at another address), recreated at a recently retired key " + std::to_string(surfaceCounts.recreatedSameKey) + " (" + std::to_string(surfaceCounts.recreatedSameDevice) + " on the same device), parked released for memory " + std::to_string(surfaceCounts.releasedForMemory) + " (" + std::to_string(surfaceCounts.retriedAfterRelease) + " creations then succeeded)";
                std::snprintf(text, sizeof(text), "; surfaces %zu held (%llu MiB), %llu evicted (%llu GPU-written kept), %llu lookups, %llu created, %llu ready, %llu pending, %llu stale, %llu detiled, %llu GPU-written to the existing cache, %llu refused", surfaces->Size(), static_cast<unsigned long long>(surfaces->HeldBytes() >> 20u), static_cast<unsigned long long>(surfaceCounts.evicted), static_cast<unsigned long long>(surfaceCounts.evictionsKept), static_cast<unsigned long long>(surfaceCounts.lookups), static_cast<unsigned long long>(surfaceCounts.created), static_cast<unsigned long long>(surfaceCounts.ready), static_cast<unsigned long long>(surfaceCounts.pending), static_cast<unsigned long long>(surfaceCounts.stale), static_cast<unsigned long long>(surfaceCounts.detiled), static_cast<unsigned long long>(surfaceCounts.gpuWritten), static_cast<unsigned long long>(totals.surfaceRefusals));
                line += text;
                for (const auto& [why, count] : surfaceReasons) line += "; surface " + why + " " + std::to_string(count);
                surfaceReasons.clear();
                const auto targetCounts = Images::Targets().TakeCounts();
                std::snprintf(text, sizeof(text), "; targets %llu noted, %llu read, %llu missed, %llu mismatched, %llu CPU-written", static_cast<unsigned long long>(targetCounts.noted), static_cast<unsigned long long>(targetCounts.hits), static_cast<unsigned long long>(targetCounts.misses), static_cast<unsigned long long>(targetCounts.mismatched), static_cast<unsigned long long>(targetCounts.cpuWritten));
                line += text;
            }
            const auto reuse = ShaderRecompiler::ResourceMaterializer::TableReuse();
            std::snprintf(text, sizeof(text), " (columns %llu, reused %llu unwritten, %llu compared, %llu words read, %llu resolved, %llu shared)", static_cast<unsigned long long>(reuse.columns), static_cast<unsigned long long>(reuse.unwritten), static_cast<unsigned long long>(reuse.compared), static_cast<unsigned long long>(reuse.wordsRead), static_cast<unsigned long long>(reuse.resolutions), static_cast<unsigned long long>(reuse.resolutionsShared));
            line += text;
            const auto memoCounts = resolutions.Counts();
            std::snprintf(text, sizeof(text), "; table memo %llu hits, %llu by content, %llu new, %llu changed, %llu samplers changed, %llu evicted, %llu held (%llu MiB)", static_cast<unsigned long long>(memoCounts.hits), static_cast<unsigned long long>(memoCounts.contentHits),static_cast<unsigned long long>(memoCounts.fresh), static_cast<unsigned long long>(memoCounts.changed), static_cast<unsigned long long>(memoCounts.samplersChanged), static_cast<unsigned long long>(memoCounts.evicted), static_cast<unsigned long long>(memoCounts.held), static_cast<unsigned long long>(memoCounts.bytes >> 20u));
            line += text;
            std::snprintf(text, sizeof(text), " (changed by: table count %llu, base %llu, size %llu, keys %llu, flags %llu, pointers %llu, codes %llu, views %llu, words only %llu, identities only %llu; moved %llu only, %llu with words, %llu with more; %llu moves patched, %llu mismatched; words-only changes differ in %llu of %llu entries)",static_cast<unsigned long long>(memoCounts.changedTables), static_cast<unsigned long long>(memoCounts.changedBase), static_cast<unsigned long long>(memoCounts.changedSize), static_cast<unsigned long long>(memoCounts.changedKeys), static_cast<unsigned long long>(memoCounts.changedFlags), static_cast<unsigned long long>(memoCounts.changedPointers), static_cast<unsigned long long>(memoCounts.changedCodes), static_cast<unsigned long long>(memoCounts.changedViews), static_cast<unsigned long long>(memoCounts.changedWords), static_cast<unsigned long long>(memoCounts.changedIdentities), static_cast<unsigned long long>(memoCounts.movedOnly), static_cast<unsigned long long>(memoCounts.movedWords), static_cast<unsigned long long>(memoCounts.movedMore), static_cast<unsigned long long>(memoCounts.movePatched), static_cast<unsigned long long>(memoCounts.moveMismatches), static_cast<unsigned long long>(memoCounts.wordsDiffering), static_cast<unsigned long long>(memoCounts.wordsCompared));
            line += text;
            std::snprintf(text, sizeof(text), "; table patches refused %llu", static_cast<unsigned long long>(memoCounts.patchRefused));
            line += text;
            for (const auto& [why, refused] : memoCounts.refusals) line += " [" + why + " " + std::to_string(refused) + "]";
        }
        std::snprintf(text, sizeof(text), "; per draw: decode %.1f, prepare %.1f, capture %.1f, materialize %.1f, variant %.1f us", perDraw(totals.phases[PhaseDecode]), perDraw(totals.phases[PhasePrepare]), perDraw(totals.phases[PhaseCapture]), perDraw(totals.phases[PhaseMaterialize]), perDraw(totals.phases[PhaseVariant]));
        line += text;
        line += "; gpu lock busy " + std::to_string(totals.lockBusy);
        const auto taken = [](std::array<std::atomic<std::uint64_t>, SampledClassCount>& counts) { return std::to_string(counts[SampledView].exchange(0, std::memory_order_relaxed)) + " views, " + std::to_string(counts[SampledCopy].exchange(0, std::memory_order_relaxed)) + " per-use copies, " + std::to_string(counts[SampledSnapshot].exchange(0, std::memory_order_relaxed)) + " snapshots"; };
        line += "; existing-cache sampled textures bound when resolved " + taken(sampledAhead) + "; bound when recorded " + taken(sampledAtRecord);
        line += "; their views " + std::to_string(viewChoices[ChoicePlain].exchange(0, std::memory_order_relaxed)) + " plain, " + std::to_string(viewChoices[ChoiceFirstLayer].exchange(0, std::memory_order_relaxed)) + " first layer, " + std::to_string(viewChoices[ChoiceArray].exchange(0, std::memory_order_relaxed)) + " array, " + std::to_string(viewChoices[ChoiceMismatch].exchange(0, std::memory_order_relaxed)) + " of another type than the slot";
        {
            static constexpr std::array<const char*, StaticRefusalCount> staticNames{"atomic storage", "storage shape", "storage written by another owner"};
            std::array<std::uint64_t, StaticRefusalCount> staticTotals{};
            std::uint64_t staticSum = 0;
            for (std::size_t idx = 0; idx < StaticRefusalCount; ++idx) {
                staticTotals[idx] = staticRefusalCounts[idx].load(std::memory_order_relaxed);
                staticSum += staticTotals[idx];
            }
            std::lock_guard recordLock(recordMutex);
            line += "; storage images on recode surfaces " + std::to_string(storageRecords) + ", " + std::to_string(storageRecordRefusals + staticSum) + " refused";
            for (std::size_t idx = 0; idx < StaticRefusalCount; ++idx) {
                if (staticTotals[idx] != 0u) line += " [" + std::string(staticNames[idx]) + " " + std::to_string(staticTotals[idx]) + "]";
            }
            for (const auto& [why, count] : recordRefusalReasons) line += " [" + why + " " + std::to_string(count) + "]";
        }
        const auto packets = handoff.TakeCounts();
        std::snprintf(text, sizeof(text), "; hand-off %llu offered (%llu refused), %llu found, %llu refused, %llu waited, %llu missed, %llu released, %llu dropped, %llu pending", static_cast<unsigned long long>(packets.offered), static_cast<unsigned long long>(packets.refusedOffers), static_cast<unsigned long long>(packets.found), static_cast<unsigned long long>(packets.refused), static_cast<unsigned long long>(packets.waited), static_cast<unsigned long long>(packets.missed), static_cast<unsigned long long>(packets.released), static_cast<unsigned long long>(packets.dropped), static_cast<unsigned long long>(packets.pending));
        line += text;
        std::snprintf(text, sizeof(text), "; access %.1f ranges per resolved draw, %llu incomplete (%llu indirect, %llu placeholder)", totals.resolved == 0 ? 0.0 : static_cast<double>(totals.uses) / static_cast<double>(totals.resolved), static_cast<unsigned long long>(totals.incomplete), static_cast<unsigned long long>(totals.indirect), static_cast<unsigned long long>(totals.placeholderDraws));
        line += text;
        std::snprintf(text, sizeof(text), " [targets %llu, buffers %llu, images %llu]", static_cast<unsigned long long>(totals.targetUses), static_cast<unsigned long long>(totals.bufferUses), static_cast<unsigned long long>(totals.imageUses));
        line += text;
        std::snprintf(text, sizeof(text), "; bindings words %llu, guest %llu, page table %llu, fault %llu, gds %llu, table map %llu", static_cast<unsigned long long>(totals.sources.words), static_cast<unsigned long long>(totals.sources.guest), static_cast<unsigned long long>(totals.sources.pageTable), static_cast<unsigned long long>(totals.sources.fault), static_cast<unsigned long long>(totals.sources.gds), static_cast<unsigned long long>(totals.sources.tableMap));
        line += text;
        const auto shapes = templates.TakeCounts();
        std::snprintf(text, sizeof(text), "; templates %llu hits, %llu builds (%llu stale), %llu evicted, %zu held, %.1f MiB; fast stages %llu hits, %llu misses", static_cast<unsigned long long>(shapes.hits), static_cast<unsigned long long>(shapes.builds), static_cast<unsigned long long>(shapes.rebuilds), static_cast<unsigned long long>(shapes.evictions), templates.Size(), static_cast<double>(templates.HeldBytes()) / 1048576.0, static_cast<unsigned long long>(totals.fastStageHits), static_cast<unsigned long long>(totals.fastStageMisses));
        line += text;
        {
            const auto why = [](const auto& counts) {
                char part[200];
                std::snprintf(part, sizeof(part), "cannot %llu, empty %llu, same program other capture %llu, other program %llu, invalidated %llu; not stored: storage written %llu, placeholders %llu", static_cast<unsigned long long>(counts.fastStageWhy[0]), static_cast<unsigned long long>(counts.fastStageWhy[1]), static_cast<unsigned long long>(counts.fastStageWhy[2]), static_cast<unsigned long long>(counts.fastStageWhy[3]), static_cast<unsigned long long>(counts.fastStageWhy[4]), static_cast<unsigned long long>(counts.fastStageWhy[5]), static_cast<unsigned long long>(counts.fastStageWhy[6]));
                return std::string(part);
            };
            line += std::string(" (draws: ") + why(totals) + "; dispatches: " + why(dispatchTotals) + ")";
        }
        if (verifyTemplates()) line += "; template mismatches " + std::to_string(totals.templateMismatches) + (totals.templateMismatch != nullptr ? std::string(" (") + totals.templateMismatch + ")" : std::string());
        for (const auto& [reason, count] : totals.reasons) line += "; " + reason + " " + std::to_string(count);
        if (dispatchesRouted()) {
            const auto& d = dispatchTotals;
            const auto perDispatch = [&](std::uint64_t nanoseconds) { return d.draws == 0 ? 0.0 : static_cast<double>(nanoseconds) / 1000.0 / static_cast<double>(d.draws); };
            std::snprintf(text, sizeof(text), "\n[recode-resolve] %llu dispatches, %llu resolved, %llu refused, %llu without device, %llu incomplete (%llu indirect, %llu placeholder); %llu slots, %.1f ranges per resolved dispatch [buffers %llu, images %llu]; programs %.1f us (capture %.1f, materialize %.1f), slots %.1f us per dispatch", static_cast<unsigned long long>(d.draws), static_cast<unsigned long long>(d.resolved), static_cast<unsigned long long>(d.refused), static_cast<unsigned long long>(d.noDevice), static_cast<unsigned long long>(d.incomplete), static_cast<unsigned long long>(d.indirect), static_cast<unsigned long long>(d.placeholderDraws), static_cast<unsigned long long>(d.slots), d.resolved == 0 ? 0.0 : static_cast<double>(d.uses) / static_cast<double>(d.resolved), static_cast<unsigned long long>(d.bufferUses), static_cast<unsigned long long>(d.imageUses), perDispatch(d.programNanoseconds), perDispatch(d.phases[PhaseCapture]), perDispatch(d.phases[PhaseMaterialize]), perDispatch(d.slotNanoseconds));
            line += text;
            std::snprintf(text, sizeof(text), " (buffers %.1f, requests %.1f, fill %.1f, image tables %.1f [%llu misses %.1f], mirror %.1f [unchanged %.1f, in place %.1f], layout %.1f)", perDispatch(d.bufferNanoseconds), perDispatch(d.requestNanoseconds), perDispatch(d.fillNanoseconds), perDispatch(d.tableNanoseconds), static_cast<unsigned long long>(d.tableMisses), perDispatch(d.tableMissNanoseconds), perDispatch(d.mirrorNanoseconds), perDispatch(d.mirrorUnchangedNanoseconds), perDispatch(d.mirrorInPlaceNanoseconds), perDispatch(d.layoutNanoseconds));
            line += text;
            const auto handed = dispatchHandoff.TakeCounts();
            std::snprintf(text, sizeof(text), "; hand-off %llu offered, %llu found, %llu waited, %llu missed, %llu released, %llu dropped, %llu pending", static_cast<unsigned long long>(handed.offered), static_cast<unsigned long long>(handed.found), static_cast<unsigned long long>(handed.waited), static_cast<unsigned long long>(handed.missed), static_cast<unsigned long long>(handed.released), static_cast<unsigned long long>(handed.dropped), static_cast<unsigned long long>(handed.pending));
            line += text;
            for (const auto& [reason, count] : d.reasons) line += "; " + reason + " " + std::to_string(count);
            dispatchTotals = {};
        }
        totals = {};
        return line;
    }

private:
    static bool knownBufferMemoEnabled() {
        static const bool enabled = std::getenv("APS5_RECODE_NO_KNOWN_MEMO") == nullptr;
        return enabled;
    }

    static bool cachesTranslations() {
        static const bool enabled = std::getenv("APS5_RECODE_NO_TRANSLATION_CACHE") == nullptr;
        return enabled;
    }

    static std::uint64_t translateKnownRead(std::uint64_t address, std::uint64_t bytes, std::uint64_t removals) {
        struct Entry {
            std::uint64_t address = 0;
            std::uint64_t bytes = 0;
            std::uint64_t removals = 0;
            std::uint64_t frame = 0;
            std::uint64_t mapped = 0;
            bool known = false;
        };
        static FastTls<std::array<Entry, 4096>> cacheTls;
        auto& cache = cacheTls.Get();
        static const bool cachesMisses = std::getenv("APS5_RECODE_KNOWN_READ_RETRY_MISSES") == nullptr;
        auto& residency = ResidencyService::Get();
        const auto frame = residency.Frame();
        auto& entry = cache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 52u)];
        if (cachesTranslations() && entry.known && (entry.mapped != 0u || cachesMisses) && entry.address == address && entry.bytes == bytes && entry.removals == removals && entry.frame == frame) return entry.mapped;
        const auto reach = std::max<std::uint64_t>(bytes, 32u);
        auto mapped = residency.TranslateMapped(address, reach);
        if (mapped == 0u && reach != bytes) mapped = residency.TranslateMapped(address, bytes);
        if (mapped != 0u || cachesMisses) entry = {address, bytes, removals, frame, mapped, true};
        return mapped;
    }

    static void bufferUses(const std::shared_ptr<const ShaderRecompiler::CompiledVariant>& variantShared, const std::shared_ptr<const ShaderRecompiler::IrResourcePlan>& planShared, const ShaderRecompiler::ResourceSnapshot& snapshot, std::vector<GuestUse>& uses, std::vector<KnownBufferMemo>* knownMemo = nullptr) {
        const auto& variant = *variantShared;
        const auto* plan = planShared.get();
        const auto& buffers = variant.info.info.buffers;
        for (std::size_t index = 0; index < buffers.size() && index < snapshot.buffers.size(); ++index) {
            const auto& value = snapshot.buffers[index];
            if (value.dwordCount < 4u) continue;
            const ShaderRecompiler::ShaderBufferResource descriptor{{value.dwords[0], value.dwords[1] & ~0x40000000u, value.dwords[2], value.dwords[3]}};
            const auto address = descriptor.Base48();
            const auto bytes = static_cast<std::uint64_t>(descriptor.GetSize());
            if (address == 0u || bytes == 0u) continue;
            uses.push_back({address, bytes, buffers[index].written || buffers[index].atomic, buffers[index].written && !buffers[index].read && !buffers[index].atomic});
        }
        const auto& known = variant.info.info.knownBuffers;
        const std::size_t memoCount = knownMemo != nullptr ? variant.info.bindings.knownBufferCount : 0u;
        const std::size_t loopCount = std::max(snapshot.knownBuffers.size(), memoCount);
        const bool anyWrittenKnown = std::ranges::any_of(known, [](const ShaderRecompiler::KnownBuffer& info) { return info.written && !info.Pointer(); });
        std::uint64_t writeOnlyMask = 0ull;
        if (anyWrittenKnown && variant.info.bindings.knownBufferCount != 0u) {
            struct WriteOnlyCacheEntry {
                const ShaderRecompiler::CompiledVariant* variant = nullptr;
                std::weak_ptr<const ShaderRecompiler::CompiledVariant> variantWeak;
                const ShaderRecompiler::IrResourcePlan* plan = nullptr;
                std::weak_ptr<const ShaderRecompiler::IrResourcePlan> planWeak;
                std::uint64_t hashLo = 0;
                std::uint64_t hashHi = 0;
                std::uint32_t knownDword = 0;
                std::uint32_t knownCount = 0;
                std::uint64_t mask = 0;
                bool valid = false;
            };
            static FastTls<std::array<WriteOnlyCacheEntry, 1024>> writeOnlyCacheTls;
            auto& writeOnlyCache = writeOnlyCacheTls.Get();
            const auto spirvHash = variant.artifact.spirv.ContentHash();
            const auto knownDword = variant.info.bindings.KnownBufferDword();
            const auto knownCount = variant.info.bindings.knownBufferCount;
            const auto slotKey = ((spirvHash.low * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(plan)) * 0xbf58476d1ce4e5b9ull) ^ (static_cast<std::uint64_t>(knownDword) << 16u) ^ knownCount) * 0x94d049bb133111ebull;
            const auto slot = static_cast<std::size_t>((slotKey >> 54u) & 1023u);
            auto& entry = writeOnlyCache[slot];
            if (entry.valid && entry.variant == variantShared.get() && !entry.variantWeak.expired() && entry.plan == plan && (plan == nullptr || !entry.planWeak.expired()) && entry.hashLo == spirvHash.low && entry.hashHi == spirvHash.high && entry.knownDword == knownDword && entry.knownCount == knownCount) {
                writeOnlyMask = entry.mask;
            } else {
                const auto guestBases = Graphics::CollectKnownBufferGuestBases(variant.info, plan);
                writeOnlyMask = Graphics::ShaderKnownBufferWriteOnlyMask(variant.artifact.spirv, knownDword, knownCount, guestBases);
                entry = {variantShared.get(), variantShared, plan, planShared, spirvHash.low, spirvHash.high, knownDword, knownCount, writeOnlyMask, true};
            }
        }
        const bool memoActive = knownMemo != nullptr && knownBufferMemoEnabled();
        const std::uint64_t removals = memoActive ? ResidencyService::Get().Removals() : 0u;
        if (knownMemo != nullptr) {
            knownMemo->clear();
            knownMemo->reserve(memoCount);
        }
        const bool cleanSnapshot = snapshot.srtPoison.empty() && snapshot.nullRootReads == 0u;
        for (std::size_t index = 0; index < loopCount; ++index) {
            const auto& info = index < known.size() ? known[index] : ShaderRecompiler::KnownBuffer{};
            const auto [address, bytes] = index < snapshot.knownBuffers.size() ? KnownBufferSpan(info, snapshot.knownBuffers[index]) : std::pair<std::uint64_t, std::uint64_t>{0u, 0u};
            const bool resolvedEmpty = cleanSnapshot && !info.Pointer() && index < snapshot.knownBuffers.size() && snapshot.knownBuffers[index].dwordCount >= 4u && (address == 0u || bytes == 0u);
            if (address != 0u && bytes != 0u && index < snapshot.knownBuffers.size()) {
                const auto [useAddress, useBytes] = info.written ? KnownWriteSpan(info, snapshot.knownBuffers[index], address, bytes) : std::pair<std::uint64_t, std::uint64_t>{address, bytes};
                bool writeOnly = info.written && !info.Pointer() && index < 64u && ((writeOnlyMask >> index) & 1ull) != 0ull;
                if (writeOnly) {
                    for (std::size_t other = 0; other < known.size(); ++other) {
                        if (other != index && !known[other].written && known[other].source == info.source) {
                            writeOnly = false;
                            break;
                        }
                    }
                }
                uses.push_back({useAddress, useBytes, info.written, writeOnly});
            }
            if (index < memoCount) {
                std::uint64_t mapped = 0u;
                std::uint64_t itemRemovals = 0u;
                if (memoActive && address != 0u && bytes != 0u && !info.written) {
                    mapped = translateKnownRead(address, bytes, removals);
                    if (mapped != 0u) itemRemovals = removals;
                }
                knownMemo->push_back({address, bytes, mapped, itemRemovals, info.written, info.Pointer(), resolvedEmpty});
            }
        }
    }

    static bool verifyTemplates() {
        static const bool enabled = [] {
            const auto* value = std::getenv("APS5_RECODE_TEMPLATE_VERIFY");
            return value != nullptr && value[0] == '1';
        }();
        return enabled;
    }

    static std::uint64_t surfaceBudget(const Graphics::Context& context) {
        const auto* value = std::getenv("APS5_RECODE_SURFACE_MB");
        if (value != nullptr && *value != '\0') return std::strtoull(value, nullptr, 10) << 20u;
        std::uint64_t deviceLocal = 0u;
        for (std::uint32_t i = 0; i < context.memory.memoryHeapCount; ++i) {
            const auto& heap = context.memory.memoryHeaps[i];
            if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) deviceLocal = std::max<std::uint64_t>(deviceLocal, heap.size);
        }
        if (deviceLocal == 0u) return std::uint64_t{3072} << 20u;
        return std::clamp<std::uint64_t>((deviceLocal / 8u) * 3u, std::uint64_t{2048} << 20u, std::uint64_t{12288} << 20u);
    }

    static std::uint64_t templateBudget() {
        const auto* value = std::getenv("APS5_RECODE_TEMPLATE_MB");
        const std::uint64_t megabytes = value == nullptr || *value == '\0' ? 512u : std::strtoull(value, nullptr, 10);
        return megabytes << 20u;
    }

    static std::uint64_t elapsed(std::chrono::steady_clock::time_point from) {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
    }

    static void noteProgram(std::uint64_t& total, std::chrono::steady_clock::time_point from) {
        const auto spent = elapsed(from);
        total += spent;
        StageCosts::Note(StageCosts::Stage::Resolve, spent, 1u);
    }

    template <typename Counts>
    static void noteSlots(Counts& counts, std::chrono::steady_clock::time_point from) {
        const auto spent = elapsed(from);
        counts.slotNanoseconds += spent;
        StageCosts::Note(StageCosts::Stage::Resolve, spent, 0u);
    }

    void noteRefusal(const std::string& reason) {
        std::lock_guard lock(refusalMutex);
        lastRefusal = reason;
    }

public:
    std::string TakeRefusal() {
        std::lock_guard lock(refusalMutex);
        return std::exchange(lastRefusal, {});
    }

private:
    void refuse(Totals& counts, const std::string& reason) {
        counts.refused++;
        noteRefusal(reason);
        Downgrades::NoteCurrent(Downgrades::Kind::ExistingPath, 0u, "resolve: " + reason);
        auto key = reason.substr(0, 60);
        if (seenReasons.insert((&counts == &dispatchTotals ? "dispatch " : "") + key).second) std::fprintf(stderr, "[recode-resolve] first %srefusal: %s\n", &counts == &dispatchTotals ? "dispatch " : "", reason.c_str());
        if (counts.reasons.size() < 16u || counts.reasons.contains(key)) counts.reasons[key]++;
    }

    std::optional<Heap::ResolvedImage> image(const Heap::SlotRequest& request) {
        if ((request.flags & Heap::RequestFlag::Storage) != 0u) return storageImage(request);
        if (!firstImage) {
            firstImage = true;
            std::fprintf(stderr, "[recode-resolve] first image lookup\n");
        }
        if (surfaces != nullptr && ownedByRecord(request)) return deferredImage(request);
        if (surfaces != nullptr) {
            bool fallback = false;
            auto resolved = surfaceImage(request, fallback);
            if (!fallback) return resolved;
        }
        return deferredImage(request);
    }

    std::optional<Heap::ResolvedImage> deferredImage(const Heap::SlotRequest& request) {
        if (const auto span = decodedSpanCached(request.words)) {
            Heap::ResolvedImage deferred;
            deferred.memory = *span;
            deferred.deferred = true;
            return deferred;
        }
        try {
            const auto resource = Graphics::DecodeTextureResource(request.words);
            Heap::ResolvedImage deferred;
            deferred.memory = {resource.baseAddress, Graphics::SurfaceGuestBytes(resource)};
            deferred.deferred = true;
            return deferred;
        } catch (const std::exception& error) {
            noteSurfaceReason(std::string("deferred image: ") + error.what());
            return std::nullopt;
        }
    }

    bool ownedByRecord(const Heap::SlotRequest& request) const {
        if (!Images::OwnersEnabled()) return false;
        if (SampledRecordsAll()) return decodedSpanCached(request.words).has_value();
        try {
            const auto resource = Graphics::DecodeTextureResource(request.words);
            return surfaces->Holds(resource.baseAddress, Graphics::SurfaceGuestBytes(resource)) || SampledRecordFor(resource.baseAddress, Graphics::SurfaceGuestBytes(resource));
        } catch (const std::exception&) {
            return false;
        }
    }

    void noteTargetWrites(std::span<const GuestUse> uses) {
        bool anyMissing = false;
        {
            std::shared_lock lock(writtenTargetsMutex);
            for (const auto& use : uses) {
                if (!use.write || use.size == 0u) continue;
                if (!writtenTargets.contains({use.address, use.size})) {
                    anyMissing = true;
                    break;
                }
            }
        }
        if (!anyMissing) return;
        std::lock_guard lock(writtenTargetsMutex);
        for (const auto& use : uses) {
            if (!use.write || use.size == 0u || !writtenTargets.emplace(use.address, use.size).second) continue;
            Events::GpuWrites().Note(use.address, use.size, Events::TargetOwner);
        }
    }

    void noteSurfaceReason(const std::string& why) {
        if (seenSurfaceReasons.insert(why).second) std::fprintf(stderr, "[recode-resolve] first surface refusal: %s\n", why.c_str());
        if (surfaceReasons.size() < 16u || surfaceReasons.contains(why)) surfaceReasons[why]++;
    }

    static bool storageDispatches() {
        static const bool storage = std::getenv("APS5_RECODE_NO_STORAGE_DISPATCHES") == nullptr;
        return storage;
    }

    static bool storageDraws() {
        static const bool storage = std::getenv("APS5_RECODE_NO_STORAGE_DRAWS") == nullptr;
        return storage;
    }

    std::optional<Heap::ResolvedImage> storageImage(const Heap::SlotRequest& request) {
        const auto shape = (request.kind - Heap::LastSampledKind - 1u) % StorageShapes;
        if (shape == MultisampleShape || shape == MultisampleArrayShape) {
            noteSurfaceReason("storage: multisampled");
            return std::nullopt;
        }
        try {
            const auto resource = Graphics::DecodeTextureResource(request.words);
            if (resource.mipCount == 0u) return std::nullopt;
            if (resource.dimension == Graphics::TextureDimension::k2DMsaa) {
                noteSurfaceReason("storage: multisampled surface");
                return std::nullopt;
            }
            Heap::ResolvedImage deferred;
            deferred.memory = {resource.baseAddress, Graphics::SurfaceGuestBytes(resource)};
            deferred.deferred = true;
            if ((request.flags & Heap::RequestFlag::Written) != 0u) {
                const GuestUse use{deferred.memory.address, deferred.memory.bytes, true};
                if (const auto record = storageRecordFor(request)) static_cast<void>(Events::GpuWrites().Note(record->key.address, record->key.bytes, Images::OwnerOf(*record)));
                else noteTargetWrites(std::span<const GuestUse>(&use, 1));
                if (!(surfaces != nullptr && Images::OwnersEnabled() && SampledRecordsAll())) {
                    const auto begin = deferred.memory.address;
                    const auto end = begin + deferred.memory.bytes;
                    if (end > begin) {
                        std::lock_guard lock(storageWrittenMutex);
                        auto it = storageWritten.upper_bound(begin);
                        if (it != storageWritten.begin() && std::prev(it)->second >= begin) --it;
                        if (it == storageWritten.end() || it->first > begin || it->second < end) {
                            auto mergedBegin = begin;
                            auto mergedEnd = end;
                            while (it != storageWritten.end() && it->first <= mergedEnd) {
                                mergedBegin = std::min(mergedBegin, it->first);
                                mergedEnd = std::max(mergedEnd, it->second);
                                it = storageWritten.erase(it);
                            }
                            storageWritten.emplace(mergedBegin, mergedEnd);
                            storageWrittenVersion.fetch_add(1, std::memory_order_release);
                        }
                    }
                }
            }
            return deferred;
        } catch (const std::exception& error) {
            if (seenSurfaceReasons.insert(std::string("words of storage: ") + error.what()).second) {
                const auto& words = request.words;
                std::fprintf(stderr, "[recode-resolve] storage descriptor refused (%s): %08x %08x %08x %08x %08x %08x %08x %08x, kind %u, flags 0x%x\n", error.what(), words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7], request.kind, request.flags);
            }
            noteSurfaceReason(std::string("storage: ") + error.what());
            return std::nullopt;
        }
    }

    std::optional<Heap::ResolvedImage> surfaceImage(const Heap::SlotRequest& request, bool& fallback) {
        std::string why;
        const auto key = Images::KeyOf(request.words, why);
        std::optional<Images::Found> found;
        std::uint64_t view = 0;
        if (key.has_value()) found = surfaces->Find(key->surface, request.words, why);
        if (found.has_value() && found->gpuWritten) {
            fallback = true;
            return std::nullopt;
        }
        if (found.has_value()) view = found->surface->device->View(key->view, request.kind, why);
        if (view == 0u) {
            totals.surfaceRefusals++;
            noteSurfaceReason(why);
            fallback = true;
            return std::nullopt;
        }
        Heap::ResolvedImage resolved;
        resolved.image = {view, found->surface->device->Layout(), found->surface};
        resolved.memory = {key->surface.address, key->surface.bytes};
        return resolved;
    }

    std::optional<Heap::ResolvedSampler> sampler(const Heap::SlotRequest& request) {
        if (context->samplerCache == nullptr) return std::nullopt;
        try {
            Graphics::BorderColor color{};
            const bool captured = (request.flags & Heap::RequestFlag::TableColor) != 0u;
            if (captured) std::ranges::copy(std::span(request.words).last(4), color.begin());
            const auto found = context->samplerCache->Get(*context, std::span<const std::uint32_t>(request.words).first(4), (request.flags & Heap::RequestFlag::Compare) != 0u, (request.flags & Heap::RequestFlag::Unnormalized) != 0u, true, false, std::nullopt, captured ? &color : nullptr);
            if (found == nullptr) return std::nullopt;
            return Heap::ResolvedSampler{reinterpret_cast<std::uint64_t>(found->Handle()), found};
        } catch (const std::exception& error) {
            noteSurfaceReason(std::string("sampler: ") + error.what());
            return std::nullopt;
        }
    }

    SrwMutex mutex;
    Mutex attachmentMutex;
    std::shared_ptr<VulkanDevice> attached;
    std::atomic<const VulkanDevice*> attachedDevice{nullptr};
    std::atomic<std::shared_ptr<VulkanDevice>> attachedShared;
    std::unique_ptr<Graphics::Context> context;
    ShaderRecompiler::SpirvTarget target;
    ShaderRecompiler::SpirvTarget computeWave32;
    ShaderRecompiler::SpirvTarget computeWave64;
    bool fixedSlots = false;
    std::unique_ptr<GpuImages::DeviceTable> gpuImages;
    std::unique_ptr<Heap::VulkanHeapDevice> heap;
    std::atomic<const Heap::VulkanHeapDevice*> published{nullptr};
    std::atomic<Heap::SlotTable*> publishedTable{nullptr};
    std::unique_ptr<Images::VulkanSurfaceDevice> surfaceDevice;
    std::unique_ptr<Images::SurfaceTable> surfaces;
    std::atomic<Images::SurfaceTable*> publishedSurfaces{nullptr};
    std::unique_ptr<Images::TargetViews> targetViews;
    std::unique_ptr<Heap::SlotTable> table;
    std::unique_ptr<Heap::Memo> memo;
    std::unique_ptr<Heap::Refill> refill;
    std::atomic<bool> hasRefill{false};
    static constexpr std::size_t FastQueueCounts = 64u;
    std::array<std::atomic<std::size_t>, FastQueueCounts> pendingQueueCounts{};
    std::array<std::atomic<std::size_t>, FastQueueCounts> inFlightQueueCounts{};
    struct InFlightRelease {
        Resolver* resolver;
        std::uint32_t queue;
        ~InFlightRelease() {
            if (queue < FastQueueCounts) resolver->inFlightQueueCounts[queue].fetch_sub(1u, std::memory_order_release);
        }
    };
    void pushPendingLocked(std::uint32_t queue, std::shared_ptr<BuiltDrawJob> job) {
        pendingBuilds[queue].push_back(std::move(job));
        if (queue < FastQueueCounts) {
            pendingQueueCounts[queue].fetch_add(1u, std::memory_order_release);
            inFlightQueueCounts[queue].fetch_add(1u, std::memory_order_release);
        }
    }
    SrwMutex pendingMutex;
    std::map<std::uint32_t, std::deque<std::shared_ptr<BuiltDrawJob>>> pendingBuilds;
    std::map<std::uint32_t, std::unique_ptr<SrwMutex>> commitMutexes;
    SrwMutex commitThreadMutex;
    SrwCondVar commitThreadCv;
    std::set<std::uint32_t> commitAsked;
    bool commitThreadStarted = false;
    ProgramBuilderPool builderPool;
    std::unique_ptr<Tables::TableMirror> mirror;
    static std::size_t tableMemoBudgetBytes() {
        static const std::size_t bytes = []() -> std::size_t {
            if (const char* value = std::getenv("APS5_RECODE_TABLE_MEMO_MB"); value != nullptr && *value != '\0') {
                return static_cast<std::size_t>(std::strtoull(value, nullptr, 10)) << 20u;
            }
            const auto total = BuildBudget::TotalMemoryBytes();
            if (total == 0u) return std::size_t{512} << 20u;
            return static_cast<std::size_t>(std::clamp<std::uint64_t>(total / 32u, Tables::ResolutionBytes, std::uint64_t{1024} << 20u));
        }();
        return bytes;
    }
    Tables::TableResolutions resolutions{tableMemoBudgetBytes(), std::getenv("APS5_RECODE_TABLE_MEMO_BY_STORAGE") == nullptr, std::getenv("APS5_RECODE_TABLE_MEMO_IDLE") != nullptr ? std::strtoull(std::getenv("APS5_RECODE_TABLE_MEMO_IDLE"), nullptr, 10) : Tables::ResolutionIdleFinds};
    struct FastTableEntry {
        std::weak_ptr<const ShaderRecompiler::ResourceCapture> capture;
        const ShaderRecompiler::ResourceCapture* capturePtr = nullptr;
        const void* variantPtr = nullptr;
        std::uint64_t memoKey = 0;
        std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> tables;
    };
    std::array<FastTableEntry, 256> fastTables{};
    std::uint64_t fastMisses = 0;
    struct FastLayoutEntry {
        std::uint32_t count = 0;
        std::array<decltype(StageProgram::stage), 4> stages{};
        std::array<const ShaderRecompiler::RecompileResult*, 4> results{};
        std::array<std::weak_ptr<const ShaderRecompiler::RecompileResult>, 4> owners{};
        Bindings::Layout layout;
    };
    Rectangles rectangles;
    std::array<FastLayoutEntry, 256> fastLayouts{};
    struct FastStageEntry {
        std::weak_ptr<const ShaderRecompiler::ResourceCapture> capture;
        std::weak_ptr<const ShaderRecompiler::CompiledVariant> variant;
        std::weak_ptr<const ShaderRecompiler::RecompileResult> result;
        const ShaderRecompiler::ResourceCapture* capturePtr = nullptr;
        const ShaderRecompiler::CompiledVariant* variantPtr = nullptr;
        const ShaderRecompiler::RecompileResult* resultPtr = nullptr;
        bool allowStorage = false;
        bool hasTableMap = false;
        bool gpuServed = false;
        Heap::Stamps stamps{};
        std::uint64_t storageWrittenVersion = 0;
        std::vector<GuestUse> bufferUses;
        std::vector<KnownBufferMemo> knownBuffers;
        std::vector<std::uint32_t> slots;
        std::vector<std::weak_ptr<const void>> owners;
        std::vector<Heap::DeferredImage> deferredImages;
        std::vector<Heap::ImageUse> imageUses;
        std::vector<Heap::Span> nonDeferredImageSpans;
        std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> tables;
        std::vector<std::pair<std::uint32_t, const char*>> samplerDowngrades;
    };
    std::array<FastStageEntry, 2048> fastStages{};
    std::vector<Heap::ImageUse> imageUsesScratch;
    std::vector<Heap::ImageUse> tableUsesScratch;
    std::vector<Heap::SlotRequest> requestsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> heldScratch;
    TemplateTable templates{templateBudget()};
    PacketTable<ResolvedDraw> handoff;
    PacketTable<ResolvedDraw> dispatchHandoff;
    Totals totals;
    Totals dispatchTotals;
    std::set<std::string> seenReasons;
    std::set<std::string> seenSurfaceReasons;
    std::set<std::uint64_t> missedTargets;
    struct RangePairHash {
        std::size_t operator()(const std::pair<std::uint64_t, std::uint64_t>& range) const noexcept {
            const auto h = range.first * 0x9e3779b97f4a7c15ull ^ (range.second * 0xc2b2ae3d27d4eb4full);
            return static_cast<std::size_t>(h ^ (h >> 32u));
        }
    };
    SrwMutex writtenTargetsMutex;
    std::unordered_set<std::pair<std::uint64_t, std::uint64_t>, RangePairHash> writtenTargets;
    SrwMutex storageWrittenMutex;
    std::map<std::uint64_t, std::uint64_t> storageWritten;
    std::atomic<std::uint64_t> storageWrittenVersion{0};
    std::map<std::string, std::uint64_t> surfaceReasons;
    bool firstBuilt = false;
    bool firstImage = false;
};

Resolver& shared() {
    static auto* resolver = new Resolver();
    return *resolver;
}

}

bool Active() {
    static const bool enabled = [] {
        const auto* value = RouteValue("APS5_RECODE_DRAW");
        const bool on = value != nullptr && (value[0] == '1' || std::string_view(value) == "record");
        if (on && std::getenv("APS5_RECODE_SRT_PRUNED_BRANCHES") == nullptr) {
            ShaderRecompiler::SetSrtAllBranches(true);
            ReadLists::SetAllBranches(true);
        }
        return on;
    }();
    return enabled;
}

void Attach(const std::shared_ptr<VulkanDevice>& device) {
    if (Active()) shared().Attach(device);
}

namespace {

bool resolvesOnOwnThread() {
    static const bool own = [] {
        const char* value = RouteValue("APS5_RECODE_RESOLVE_THREAD");
        return value != nullptr && std::string_view(value) == "1" && Loop::OwnsLoop();
    }();
    return own;
}

void consumeInput(const Operation& operation, const ResolveInput& input) {
    try {
        shared().Consume(operation, input);
    } catch (const std::exception& error) {
        shared().ConsumeFailed(operation, error.what());
    }
}

struct ResolveJobs {
    static constexpr std::size_t Bound = 4096;
    SrwMutex mutex;
    SrwCondVar ready;
    SrwCondVar room;
    std::deque<std::pair<Operation, ResolveInput>> jobs;
    bool started = false;
    std::uint64_t done = 0;
    std::uint64_t busyNanoseconds = 0;
    std::size_t deepest = 0;
    std::chrono::steady_clock::time_point reported = std::chrono::steady_clock::now();
};

ResolveJobs& resolveJobs() {
    static auto& jobs = *new ResolveJobs();
    return jobs;
}

void resolveLoop() {
    AgcDriver::DriverDetail::NameDriverThread("rc resolve");
    HostStall::MarkGuestBlockingThread();
    auto& jobs = resolveJobs();
    std::unique_lock lock(jobs.mutex);
    for (;;) {
        jobs.ready.wait(lock, [&] { return !jobs.jobs.empty(); });
        auto job = std::move(jobs.jobs.front());
        jobs.jobs.pop_front();
        jobs.room.notify_one();
        lock.unlock();
        const auto started = std::chrono::steady_clock::now();
        consumeInput(job.first, job.second);
        const auto finished = std::chrono::steady_clock::now();
        lock.lock();
        jobs.done++;
        jobs.busyNanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count());
        if (finished - jobs.reported >= std::chrono::seconds(10)) {
            std::fprintf(stderr, "[recode-resolve-thread] stage (10 s): %llu operations, busy %.0f ms, deepest queue %zu\n", static_cast<unsigned long long>(jobs.done), static_cast<double>(jobs.busyNanoseconds) / 1e6, jobs.deepest);
            jobs.reported = finished;
            jobs.done = 0;
            jobs.busyNanoseconds = 0;
            jobs.deepest = 0;
        }
    }
}

}

void Consume(const Operation& operation, const DecodeState& state) {
    if (!resolvesOnOwnThread()) {
        consumeInput(operation, viewOf(state, operation));
        return;
    }
    auto input = copyOf(state, operation);
    auto& jobs = resolveJobs();
    std::unique_lock lock(jobs.mutex);
    if (!jobs.started) {
        jobs.started = true;
        std::thread(resolveLoop).detach();
    }
    jobs.room.wait(lock, [&] { return jobs.jobs.size() < ResolveJobs::Bound; });
    jobs.jobs.emplace_back(operation, std::move(input));
    jobs.deepest = std::max(jobs.deepest, jobs.jobs.size());
    jobs.ready.notify_one();
}

void NoteCaptureHazard(std::uint64_t address, std::uint64_t bytes) {
    static const std::pair<std::uint64_t, std::uint64_t> window = [] {
        const char* value = std::getenv("APS5_RECODE_CAPTURE_HAZARD_WINDOW");
        if (value == nullptr) return std::pair<std::uint64_t, std::uint64_t>{0, ~std::uint64_t{0}};
        char* end = nullptr;
        const auto low = std::strtoull(value, &end, 16);
        const auto high = end != nullptr && *end == '-' ? std::strtoull(end + 1, nullptr, 16) : ~0ull;
        return std::pair<std::uint64_t, std::uint64_t>{low, high};
    }();
    const auto queue = currentResolvingQueue();
    if (bytes == 0u || !tracksWriters() || queue == ~0u || address >= window.second || address + bytes <= window.first) return;
    auto& all = pendingWriters();
    const auto begin = address & ~(PendingWriters::CapturedGrain - 1u);
    const auto end = (address + bytes + PendingWriters::CapturedGrain - 1u) & ~(PendingWriters::CapturedGrain - 1u);
    std::lock_guard lock(all.mutex);
    const auto found = all.queues.find(queue);
    if (found == all.queues.end()) return;
    auto& writes = found->second;
    pruneQueueWrites(writes);
    bool pending = false;
    for (auto page = begin / PendingWriters::CapturedGrain; !pending && page * PendingWriters::CapturedGrain < end; ++page) pending = writes.pages.contains(page);
    for (const auto& writer : writes.large) {
        if (pending) break;
        pending = writer.begin < address + bytes && address < writer.end;
    }
    if (!pending || capturedOverlaps(all, begin, end)) return;
    all.hazards.fetch_add(1, std::memory_order_relaxed);
    if (all.captured.size() < 40u) std::fprintf(stderr, "[recode-capture-hazard] queue 0x%x captures 0x%llx+0x%llx while an earlier resolved write to it is not recorded yet\n", queue, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
    for (auto& range : all.captured) {
        if (range.first <= end && begin <= range.second) {
            range = {std::min(range.first, begin), std::max(range.second, end)};
            return;
        }
    }
    if (all.captured.size() < PendingWriters::CapturedBound) all.captured.emplace_back(begin, end);
}

std::pair<std::uint64_t, std::uint64_t> ResolvedWriterWaits() {
    auto& all = pendingWriters();
    return {all.waits.load(std::memory_order_relaxed), all.timeouts.load(std::memory_order_relaxed)};
}

std::string LaneLine() {
    std::string line;
    const auto now = watchNow();
    for (const auto& watch : laneWatches()) {
        const auto queue = watch.queue.load(std::memory_order_relaxed);
        if (queue == ~0u) continue;
        char text[256];
        std::snprintf(text, sizeof(text), "%sq0x%x %s for %.1f s (submission %llu offset %u kind %u)", line.empty() ? "" : "; ", queue, watch.stage.load(std::memory_order_relaxed), static_cast<double>(now - watch.since.load(std::memory_order_relaxed)) / 1e9, static_cast<unsigned long long>(watch.submission.load(std::memory_order_relaxed)), watch.offset.load(std::memory_order_relaxed), watch.kind.load(std::memory_order_relaxed));
        line += text;
    }
    return line;
}

std::string LaneStageLine(std::uint32_t queue) {
    auto& watch = laneWatch(queue);
    std::string line;
    for (std::size_t slot = 0; slot < watch.stageNames.size(); ++slot) {
        const char* name = watch.stageNames[slot].load(std::memory_order_relaxed);
        if (name == nullptr) break;
        char text[128];
        std::snprintf(text, sizeof(text), "%s%s %.0f ms", line.empty() ? "" : ", ", name, static_cast<double>(watch.stageNanoseconds[slot].exchange(0, std::memory_order_relaxed)) / 1e6);
        line += text;
    }
    return line;
}

std::string Line() {
    return shared().Line();
}

std::string TakeRefusal() {
    return shared().TakeRefusal();
}

std::chrono::milliseconds HandoffWait() {
    return std::chrono::milliseconds(60000);
}

PacketTable<ResolvedDraw>& ResolvedDraws() {
    return shared().Table();
}

bool DispatchesActive() {
    return Active() && dispatchesRouted();
}

std::uint64_t HashGuestRange(std::uint64_t address, std::uint64_t bytes) {
    const auto* data = reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(address));
    if (bytes == 0u || !GuestMemory::Accessible(data, static_cast<std::size_t>(bytes), false)) return 0u;
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (std::uint64_t index = 0; index < bytes; ++index) {
        hash ^= static_cast<std::uint64_t>(data[index]);
        hash *= 0x100000001b3ull;
    }
    return hash == 0u ? 1u : hash;
}

bool ChecksReads(std::uint64_t codeAddress) {
    static const char* const listed = std::getenv("APS5_RECODE_CHECK_READS");
    return listed != nullptr && *listed != '\0' && Downgrades::ListedHash(listed, Downgrades::ProgramHash(codeAddress));
}

bool DispatchesRoutedOn(std::uint32_t queue) {
    return Active() && routesQueue(queue);
}

PacketTable<ResolvedDraw>& ResolvedDispatches() {
    return shared().DispatchTable();
}

const Heap::VulkanHeapDevice* HeapDevice() {
    return shared().Device();
}

std::shared_ptr<VulkanDevice> AttachedDevice() {
    return shared().AttachedDevice();
}

SurfaceAccess TrySurfaces() {
    return shared().TrySurfaces();
}

Images::SurfaceTable* Surfaces() {
    return shared().SurfaceTableOf();
}

std::shared_ptr<Images::Surface> BindDeferredRecord(const Heap::SlotRequest& request, std::uint32_t& slot) {
    return shared().BindDeferredRecord(request, slot);
}

std::shared_ptr<Images::Surface> BindRecordSlot(const Heap::SlotRequest& request, std::shared_ptr<Images::Surface> record, std::uint32_t& slot, std::uint32_t layer, std::uint32_t reserveSlots, bool* heapFull) {
    return shared().BindRecordSlot(request, std::move(record), slot, layer, reserveSlots, heapFull);
}

bool StorageHeapPressure() {
    return shared().StorageHeapPressure();
}

std::size_t SweepStorageHeap() {
    return shared().SweepStorageHeap();
}

void NoteStorageHeapFull() {
    shared().NoteStorageHeapFull();
}

bool StorageRecordShape(const Heap::SlotRequest& request) {
    return Resolver::StorageRecordShape(request);
}

bool BindViewSlot(const Heap::SlotRequest& request, std::uint64_t view, std::uint32_t layout, std::shared_ptr<const void> owner, std::uint32_t& slot, std::shared_ptr<const void> viewOwner) {
    return shared().BindViewSlot(request, view, layout, std::move(owner), slot, std::move(viewOwner));
}

bool BindImageSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner) {
    return shared().BindImageSlot(request, slot, owner);
}

bool BindSamplerSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner) {
    return shared().BindSamplerSlot(request, slot, owner);
}

}
