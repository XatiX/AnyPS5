#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESOLVE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESOLVE_HPP

#include "prx/libSceAgcDriver/Unified/include/Decoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawBindings.hpp"
#include "prx/libSceAgcDriver/Unified/include/Operation.hpp"
#include "prx/libSceAgcDriver/Unified/include/PacketTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/Programs.hpp"
#include "prx/libSceAgcDriver/Unified/include/Ranges.hpp"
#include "prx/libSceAgcDriver/Unified/include/Refill.hpp"
#include "prx/libSceAgcDriver/Execution/include/Mutex.hpp"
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
};

struct DrawOffsets {
    std::uint32_t firstUserSgpr = 0;
    std::uint32_t userDataBase = 0;
    std::uint32_t hiddenUserWords = 0;
    std::uint32_t userWords = 0;
    std::uint32_t vertexWord = 0;
    std::uint32_t instanceWord = 0;
};

struct ResolvedDraw {
    Operation operation;
    std::vector<ResolvedStage> stages;
    std::vector<GuestUse> uses;
    bool complete = true;
    std::size_t targetBegin = 0;
    std::size_t targetEnd = 0;
    std::size_t imageBegin = 0;
    Bindings::Layout layout;
    std::shared_ptr<const Graphics::State> state;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> decodeReads;
    mutable std::vector<std::uint64_t> readHashes;
    std::shared_ptr<const void> lanePlan;
    DrawOffsets offsets;
};

[[nodiscard]] DrawOffsets OffsetsOf(const ShaderRecompiler::RecompileResult& result, std::span<const std::uint32_t> userData, std::uint32_t firstUserSgpr, std::uint32_t userDataBase, std::uint32_t hiddenUserWords);
[[nodiscard]] const char* ApplyDrawOffsets(const ResolvedDraw& draw, Pm4::DrawParameters& parameters);
[[nodiscard]] bool NeedsIndirectFirstInstance(const Pm4::DrawParameters& parameters);

[[nodiscard]] std::uint64_t HashGuestRange(std::uint64_t address, std::uint64_t bytes);
[[nodiscard]] bool ChecksReads(std::uint64_t codeAddress);

[[nodiscard]] bool Active();
[[nodiscard]] bool DispatchesActive();
[[nodiscard]] bool DispatchesRoutedOn(std::uint32_t queue);
void Attach(const std::shared_ptr<VulkanDevice>& device);
void Consume(const Operation& operation, const DecodeState& state);
void NoteCaptureHazard(std::uint64_t address, std::uint64_t bytes);
[[nodiscard]] std::pair<std::uint64_t, std::uint64_t> ResolvedWriterWaits();
[[nodiscard]] std::string Line();
[[nodiscard]] std::string LaneLine();
[[nodiscard]] std::string LaneStageLine(std::uint32_t queue);
[[nodiscard]] std::string TakeRefusal();
[[nodiscard]] std::chrono::milliseconds HandoffWait();
[[nodiscard]] PacketTable<ResolvedDraw>& ResolvedDraws();
[[nodiscard]] PacketTable<ResolvedDraw>& ResolvedDispatches();
[[nodiscard]] const Heap::VulkanHeapDevice* HeapDevice();
[[nodiscard]] std::shared_ptr<VulkanDevice> AttachedDevice();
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
std::size_t SweepStorageHeap();
void NoteStorageHeapFull();
[[nodiscard]] bool StorageRecordShape(const Heap::SlotRequest& request);
[[nodiscard]] bool SampledRecordsAll();
[[nodiscard]] bool SampledRecordFor(std::uint64_t address, std::uint64_t bytes);
[[nodiscard]] bool BindViewSlot(const Heap::SlotRequest& request, std::uint64_t view, std::uint32_t layout, std::shared_ptr<const void> owner, std::uint32_t& slot, std::shared_ptr<const void> viewOwner = {});
[[nodiscard]] bool BindImageSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner);
[[nodiscard]] bool BindSamplerSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner);

}

#endif
