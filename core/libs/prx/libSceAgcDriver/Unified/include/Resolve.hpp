#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESOLVE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESOLVE_HPP

#include "prx/libSceAgcDriver/Unified/include/Decoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawBindings.hpp"
#include "prx/libSceAgcDriver/Unified/include/Operation.hpp"
#include "prx/libSceAgcDriver/Unified/include/PacketTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/Programs.hpp"
#include "prx/libSceAgcDriver/Unified/include/Ranges.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/Refill.hpp"
#include "prx/libSceAgcDriver/Unified/include/Touches.hpp"
#include "prx/libSceAgcDriver/Execution/include/Mutex.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace AgcDriver {
class VulkanDevice;
}

namespace AgcDriver::Graphics {
class StorageTexture;
}

namespace AgcDriver::Unified::Heap {
class VulkanHeapDevice;
}

namespace AgcDriver::Unified::Tables {
struct Mirror;
}

namespace AgcDriver::Unified::Images {
class SurfaceTable;
struct Surface;
}

namespace AgcDriver::Unified::Loop {
struct Item;
}

namespace AgcDriver::Unified::Resolve {

struct KnownBufferMemo {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::uint64_t mapped = 0;
    std::uint64_t removals = 0;
    bool written = false;
    bool pointer = false;
    bool empty = false;
};

struct ResolvedStage {
    StageProgram program;
    std::vector<std::uint32_t> slots;
    std::shared_ptr<const Tables::Mirror> tableMap;
    std::vector<std::shared_ptr<const void>> owners;
    std::vector<Heap::DeferredImage> deferredImages;
    std::vector<KnownBufferMemo> knownBuffers;
    std::shared_ptr<ShaderRecompiler::ResourceCapture> captureRoom;
};

class KeptAnswer {
public:
    KeptAnswer() = default;
    KeptAnswer(const KeptAnswer&) noexcept {}
    KeptAnswer& operator=(const KeptAnswer&) noexcept {
        held.store(0u, std::memory_order_relaxed);
        return *this;
    }

    template <typename Ask>
    [[nodiscard]] bool Get(Ask&& ask) const {
        const auto known = held.load(std::memory_order_relaxed);
        if (known != 0u) return known == 2u;
        const bool answer = ask();
        held.store(answer ? 2u : 1u, std::memory_order_relaxed);
        return answer;
    }

private:
    mutable std::atomic<std::uint8_t> held{0u};
};

class AwakeAnswer {
public:
    using Reads = std::span<const std::pair<std::uint64_t, std::uint64_t>>;
    static constexpr std::size_t MostLeft = 4;

    AwakeAnswer() = default;
    AwakeAnswer(const AwakeAnswer&) noexcept {}
    AwakeAnswer& operator=(const AwakeAnswer&) noexcept {
        changes.store(0u, std::memory_order_relaxed);
        return *this;
    }

    void Keep(std::uint64_t at, Reads reads) const noexcept {
        count = std::min(reads.size(), MostLeft);
        std::copy_n(reads.begin(), count, left.begin());
        changes.store(at, std::memory_order_release);
    }
    [[nodiscard]] bool HoldsAt(std::uint64_t now) const noexcept { return changes.load(std::memory_order_acquire) == now; }
    [[nodiscard]] Reads Left() const noexcept { return {left.data(), count}; }

private:
    mutable std::atomic<std::uint64_t> changes{0u};
    mutable std::array<std::pair<std::uint64_t, std::uint64_t>, MostLeft> left{};
    mutable std::size_t count = 0;
};

struct DrawOffsets {
    std::uint32_t firstUserSgpr = 0;
    std::uint32_t userDataBase = 0;
    std::uint32_t hiddenUserWords = 0;
    std::uint32_t userWords = 0;
    std::uint32_t vertexWord = 0;
    std::uint32_t instanceWord = 0;
};

struct ReadPages {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> decode;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> others;
    bool writes = false;
    bool prepared = false;
};

struct ResolvedDraw {
    Operation operation;
    std::vector<ResolvedStage> stages;
    std::vector<GuestUse> uses;
    bool complete = true;
    bool writtenMoved = false;
    std::size_t targetBegin = 0;
    std::size_t targetEnd = 0;
    std::size_t imageBegin = 0;
    Bindings::Layout layout;
    std::shared_ptr<const Graphics::State> state;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> decodeReads;
    std::shared_ptr<const void> lanePlan;
    DrawOffsets offsets;
    RecordAhead::PipelineSlot aheadPipeline;
    KeptAnswer nonTargetWrite;
    AwakeAnswer awake;
    std::atomic<bool>* sleepersAsked = nullptr;
    ReadPages readPages;
    Touches::List touches;
    ShaderRecompiler::ImageOverwriteDispatch overwriteDispatch{};
    bool hasOverwriteDispatch = false;

    void Renew(const Operation& next, std::size_t stageCount);
    void LetGo();
};

[[nodiscard]] std::shared_ptr<ResolvedDraw> TakeRecord();

[[nodiscard]] DrawOffsets OffsetsOf(const ShaderRecompiler::RecompileResult& result, std::span<const std::uint32_t> userData, std::uint32_t firstUserSgpr, std::uint32_t userDataBase, std::uint32_t hiddenUserWords);
[[nodiscard]] const char* ApplyDrawOffsets(const ResolvedDraw& draw, Pm4::DrawParameters& parameters);
[[nodiscard]] bool NeedsIndirectFirstInstance(const Pm4::DrawParameters& parameters);

[[nodiscard]] bool EarlyHolds(const Loop::Item& item);
[[nodiscard]] bool TakeRenewed(Loop::Item& item);

[[nodiscard]] bool Active();
void Attach(const std::shared_ptr<VulkanDevice>& device);
void Consume(const Operation& operation, const DecodeState& state);
void NoteMemoryCollected(std::uint64_t ticket);
[[nodiscard]] std::string Line();
[[nodiscard]] std::string LaneLine();
[[nodiscard]] std::string TakeRefusal();
[[nodiscard]] const Heap::VulkanHeapDevice* HeapDevice();
[[nodiscard]] std::shared_ptr<VulkanDevice> AttachedDevice();
[[nodiscard]] std::size_t PickedTableCount();
struct SurfaceAccess {
    std::unique_lock<Mutex> hold;
    Images::SurfaceTable* table = nullptr;
    std::shared_ptr<VulkanDevice> device;
};

[[nodiscard]] SurfaceAccess TrySurfaces();
[[nodiscard]] Images::SurfaceTable* Surfaces();
[[nodiscard]] std::shared_ptr<Images::Surface> BindDeferredRecord(const Heap::SlotRequest& request, std::uint32_t& slot);
[[nodiscard]] std::shared_ptr<Images::Surface> BindRecordSlot(const Heap::SlotRequest& request, std::shared_ptr<Images::Surface> record, std::uint32_t& slot, std::uint32_t layer = 0, std::uint32_t reserveSlots = 0u, bool* heapFull = nullptr);
[[nodiscard]] bool StorageHeapPressure();
[[nodiscard]] bool SampledHeapPressure();
std::size_t SweepStorageHeap();
void NoteStorageHeapFull();
[[nodiscard]] bool StorageRecordShape(const Heap::SlotRequest& request);
[[nodiscard]] bool BindViewSlot(const Heap::SlotRequest& request, std::uint64_t view, std::uint32_t layout, std::shared_ptr<const void> owner, std::uint32_t& slot, std::shared_ptr<const void> viewOwner = {});
[[nodiscard]] bool BindImageSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner);
[[nodiscard]] bool BindSamplerSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner);

}

#endif
