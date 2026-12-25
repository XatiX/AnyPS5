#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LANEPLANS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LANEPLANS_HPP

#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/Heap.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace AgcDriver::DriverDetail {
struct ShaderSnapshot;
}

namespace AgcDriver::Unified::Resolve::Plans {

enum class Miss : std::uint8_t {
    None,
    NoPlan,
    KeyChanged,
    ImageMoved,
    GpuOwned,
    Unreadable,
    Unsafe,
    ShortUserData,
    Allocations,
    Check,
    GpuWritten,
    Poisoned,
    Sync,
    VerifyFrame,
    Unplanned,
    TargetOverlap,
    Count,
};

enum class Check : std::uint8_t {
    Patch,
    Program,
    UserData,
    Vertex,
    PartialThreads,
    Images,
    Owners,
    Slots,
    Threw,
    TargetBits,
    TargetMemory,
    Count,
};

enum class Count : std::uint8_t {
    Learned,
    Refused,
    Evicted,
    Poisoned,
    VerifyCompared,
    VerifyMismatches,
    TargetsMoved,
    IndirectLearned,
    IndirectReplayed,
    IndirectMissed,
    Count,
};

inline constexpr std::size_t Ways = 32;
inline constexpr std::uint64_t IdleFrames = 120;
inline constexpr std::uint64_t PoisonFrames = 30;
inline constexpr std::uint64_t RefusalFrames = 60;
inline constexpr std::size_t PlanCap = 32768;
inline constexpr std::size_t ByteCap = std::size_t{256} << 20u;
inline constexpr std::uint32_t NoWord = ~0u;
inline constexpr std::size_t TargetBases = 37;
inline constexpr std::uint32_t AddressKeyBits = 0xffu;

[[nodiscard]] bool Enabled();
[[nodiscard]] bool IndirectEnabled();
[[nodiscard]] bool IsIndirectDraw(const Operation& operation);
[[nodiscard]] std::uint32_t VerifyEvery();
[[nodiscard]] bool VerifyFrame(std::uint64_t frame);
[[nodiscard]] std::uint64_t Frame();
void NoteFlip();

struct AtomicStamps {
    std::atomic<std::uint64_t> shared{0};
    std::atomic<std::uint64_t> images{0};
    AtomicStamps() = default;
    AtomicStamps(Heap::Stamps value) : shared(value.shared), images(value.images) {}
    AtomicStamps(const AtomicStamps& other) : shared(other.shared.load(std::memory_order_relaxed)), images(other.images.load(std::memory_order_relaxed)) {}
    AtomicStamps& operator=(const AtomicStamps& other) {
        shared.store(other.shared.load(std::memory_order_relaxed), std::memory_order_relaxed);
        images.store(other.images.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }
    AtomicStamps& operator=(Heap::Stamps value) {
        shared.store(value.shared, std::memory_order_relaxed);
        images.store(value.images, std::memory_order_relaxed);
        return *this;
    }
    [[nodiscard]] Heap::Stamps Load() const noexcept {
        return {shared.load(std::memory_order_acquire), images.load(std::memory_order_acquire)};
    }
    void Store(Heap::Stamps value) noexcept {
        shared.store(value.shared, std::memory_order_release);
        images.store(value.images, std::memory_order_release);
    }
};

struct StageLearn {
    bool plannable = false;
    const char* refusal = nullptr;
    mutable AtomicStamps stamps{};
    std::uint64_t storageWrittenVersion = 0;
    std::vector<std::weak_ptr<const void>> owners;
    std::vector<Heap::ImageUse> imageUses;
    std::vector<Heap::ImageUse> tableUses;
    std::vector<Heap::Span> imageSpans;
    std::vector<std::pair<std::uint32_t, const char*>> samplerDowngrades;
};

struct StageSource {
    std::shared_ptr<const DriverDetail::ShaderSnapshot> snapshot;
    std::uint64_t address = 0;
    std::uint8_t type = 0;
    std::uint32_t resourceRegister = 0;
    std::uint32_t userDataBase = 0;
    std::uint32_t hiddenUserWords = 0;
    bool compute = false;
    bool nullPixel = false;
    bool decodesVertex = false;
};

struct PlanStage {
    StageSource source;
    StageProgram program;
    std::vector<std::uint32_t> slots;
    std::vector<Heap::DeferredImage> deferredImages;
    StageLearn learn;
    std::shared_ptr<const Tables::Mirror> tableMap;
    bool cpuTableMap = false;
    bool allDirectImagesDeferred = false;
    std::vector<std::uint16_t> deferredImageIndex;
    std::vector<std::uint16_t> deferredUseIndex;
};

struct AddressWord {
    std::uint32_t position = 0;
    std::uint32_t keyMask = 0;
    PatchWord learned;
};

struct TargetBase {
    std::uint32_t low = NoWord;
    std::uint32_t high = NoWord;
    std::uint64_t learned = 0;
};

struct Plan {
    std::uint64_t key = 0;
    bool dispatch = false;
    const char* refusal = nullptr;
    std::uint64_t until = 0;
    std::vector<PlanStage> stages;
    std::vector<std::pair<std::uint32_t, PatchWord>> compared;
    std::vector<AddressWord> addresses;
    std::array<TargetBase, TargetBases> bases{};
    std::vector<std::uint32_t> overlaps;
    std::uint32_t patchCount = 0;
    std::vector<GuestUse> targetUses;
    Bindings::Layout layout;
    std::shared_ptr<const Graphics::State> state;
    std::optional<ShaderRecompiler::ShaderComputeStageInfo> compute;
    std::array<std::uint32_t, 3> partialThreads{};
    std::size_t bytes = 0;
    mutable std::atomic<std::uint64_t> used{0};
    mutable std::atomic<std::uint64_t> lastAccess{0};
};

struct Found {
    std::array<std::shared_ptr<const Plan>, Ways> plans;
    std::size_t count = 0;
    bool poisoned = false;
};

[[nodiscard]] Found Lookup(std::uint64_t key, std::uint64_t frame);
void Touch(const Plan& plan, std::uint64_t frame);
void Store(std::shared_ptr<const Plan> plan, std::uint64_t frame);
void Poison(std::uint64_t key, std::uint64_t frame);
void EndFrame(std::uint64_t frame);
void Clear();
[[nodiscard]] std::size_t PlanCount();
[[nodiscard]] std::size_t PlanBytes();
[[nodiscard]] std::size_t EstimateBytes(const Plan& plan);
[[nodiscard]] bool SameLists(const Plan& left, const Plan& right);

using ProgramLookup = std::shared_ptr<const DriverDetail::ShaderSnapshot> (*)(const void* registry, std::uint64_t address, std::uint8_t type);
using BufferUseFunction = void (*)(const std::shared_ptr<const ShaderRecompiler::CompiledVariant>& variant, const std::shared_ptr<const ShaderRecompiler::IrResourcePlan>& plan, const ShaderRecompiler::ResourceSnapshot& snapshot, std::vector<GuestUse>& uses, std::vector<KnownBufferMemo>* knownMemo);

struct Live {
    const Operation* operation = nullptr;
    std::span<const PatchWord> patch;
    const Registers* shader = nullptr;
    const void* registry = nullptr;
    ProgramLookup lookup = nullptr;
    BufferUseFunction bufferUses = nullptr;
    ReadLists::Reader reader;
    ReadLists::GuestPageCache* cache = nullptr;
    std::uint64_t allocationsGeneration = 0;
    std::uint64_t storageWrittenVersion = 0;
    Heap::Stamps now{};
};

[[nodiscard]] bool IsTargetAddress(std::uint32_t contextOffset);
void LearnPatch(Plan& plan, std::span<const PatchWord> patch);
void OverlapPattern(const ResolvedDraw& draw, std::vector<std::uint32_t>& pattern);
[[nodiscard]] Miss Gate(const Operation& operation, std::size_t patchWords, bool indirectPlans = IndirectEnabled());
[[nodiscard]] Miss Replay(const Plan& plan, const Live& live, ResolvedDraw& out, Check& check, bool* targetsMoved = nullptr);
[[nodiscard]] Miss MissOf(ReadLists::Outcome outcome);
[[nodiscard]] bool CoversReads(std::span<const std::pair<std::uint64_t, std::uint64_t>> held, std::span<const std::pair<std::uint64_t, std::uint64_t>> wanted);
[[nodiscard]] std::string Difference(const ResolvedDraw& replayed, const ResolvedDraw& full);

void Note(Miss miss);
void NoteCheck(Check check);
void Note(Count count, std::uint64_t amount = 1);
void NoteRefusal(const char* reason);
[[nodiscard]] std::uint64_t Counted(Miss miss);
[[nodiscard]] std::uint64_t Counted(Count count);
[[nodiscard]] std::string CensusText();

template <typename LockMutex, typename Enqueue, typename Push>
bool PushInOrder(LockMutex& commit, bool (*pending)(void*), void* context, const Enqueue& enqueue, const Push& push) {
    std::unique_lock lock(commit, std::try_to_lock);
    if (!lock.owns_lock() || pending(context)) {
        if (lock.owns_lock()) lock.unlock();
        enqueue();
        return false;
    }
    push();
    return true;
}

}

#endif
