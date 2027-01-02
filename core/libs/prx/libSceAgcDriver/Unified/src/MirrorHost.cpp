#include "prx/libSceAgcDriver/Unified/include/MirrorHost.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/ShaderStages.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include <algorithm>
#include <array>
#include <numeric>
#include <unordered_set>
#include <vector>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <thread>

namespace AgcDriver::Unified::Mirror {

namespace {

constexpr auto RecordWait = std::chrono::milliseconds(200);
constexpr auto LoopSubmitPatience = std::chrono::milliseconds(2);

constexpr auto OwnedWaitLimit = std::chrono::milliseconds(15000);

void noteLongWait(std::uint64_t serial, std::chrono::steady_clock::time_point started, bool reached) {
    static std::atomic<std::uint32_t> lines{0};
    const auto spent = std::chrono::steady_clock::now() - started;
    if (spent < std::chrono::milliseconds(100) || lines.fetch_add(1, std::memory_order_relaxed) >= 64u) return;
    WriteFaultMessage("[recode-owned-wait] a read fault waited %.0f ms for batch %llu (%s)\n", std::chrono::duration<double, std::milli>(spent).count(), static_cast<unsigned long long>(serial), reached ? "reached" : "gave up");
}

constexpr int ViewSpins = 64;
constexpr auto ViewWaitLimit = std::chrono::milliseconds(25);
constexpr std::uint64_t UnviewedRegionBytes = 64u * 1024u;
constexpr std::uint64_t PieceHolePages = 64;

std::atomic<std::uint64_t> skippedUploadBytes{0};
std::atomic<std::uint64_t> viewWaited{0};
std::atomic<std::uint64_t> viewFound{0};
std::atomic<std::uint64_t> viewWaitMicroseconds{0};

struct UnviewedRegions {
    std::mutex mutex;
    std::uint64_t generation = 0;
    std::uint64_t mapGeneration = 0;
    std::unordered_set<std::uint64_t> regions;
};

UnviewedRegions& unviewedRegions() {
    static auto& shared = *new UnviewedRegions();
    return shared;
}

void syncUnviewedGeneration(UnviewedRegions& known) {
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto mapGeneration = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
    if (known.generation != generation || known.mapGeneration != mapGeneration) {
        known.regions.clear();
        known.generation = generation;
        known.mapGeneration = mapGeneration;
    }
}

bool knownUnviewed(std::uint64_t address) {
    auto& known = unviewedRegions();
    std::lock_guard lock(known.mutex);
    syncUnviewedGeneration(known);
    return known.regions.contains(address / UnviewedRegionBytes);
}

void noteUnviewed(std::uint64_t address) {
    auto& known = unviewedRegions();
    std::lock_guard lock(known.mutex);
    syncUnviewedGeneration(known);
    known.regions.insert(address / UnviewedRegionBytes);
}

std::byte* lookUpView(std::uint64_t address, std::size_t bytes) {
    auto* view = GuestMemory::OwnStoreTarget(address, bytes);
    return view == reinterpret_cast<void*>(address) ? nullptr : static_cast<std::byte*>(view);
}

std::size_t firstPageBytes(std::uint64_t address, std::uint64_t bytes) {
    return static_cast<std::size_t>(std::min<std::uint64_t>(bytes, PageBytes - (address & (PageBytes - 1))));
}

class Host final : public MemoryHost {
public:
    void Attach(const std::shared_ptr<VulkanDevice>& next) {
        std::lock_guard lock(mutex);
        device = next;
    }

    std::uint64_t Completed() override {
        const auto held = Device();
        return held != nullptr ? held->CompletedEpoch() : 0u;
    }

    bool WaitFor(std::uint64_t serial) override {
        const auto held = Device();
        if (held == nullptr) return false;
        if (held->CompletedEpoch() >= serial) return true;
        const auto started = std::chrono::steady_clock::now();
        const auto deadline = started + OwnedWaitLimit;
        const auto waitNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(OwnedWaitLimit).count());
        const auto finish = [&](bool reached) {
            noteLongWait(serial, started, reached);
            return reached;
        };
        auto& gpu = GuestMemory::GpuMutex();
        if (!Loop::RecordMutex().HeldByThisThread() && !gpu.HeldByThisThread()) {
            Loop::RequestSubmit(serial);
            std::uint32_t spins = 0;
            while (held->SubmittedEpoch() < serial && std::chrono::steady_clock::now() < deadline) {
                if (spins < 64u) {
                    ++spins;
                    std::this_thread::yield();
                } else if (std::chrono::steady_clock::now() - started < LoopSubmitPatience || !submitForLoop(*held, serial)) {
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }
            }
            if (held->SubmittedEpoch() < serial) return finish(false);
            return finish(held->WaitRecordedFor(serial, waitNanoseconds));
        }
        while (held->SubmittedEpoch() < serial && std::chrono::steady_clock::now() < deadline) {
            const bool locked = Loop::RecordMutex().try_lock();
            if (locked) {
                if (held->SubmittedEpoch() < serial) held->SubmitRecorded(false);
                Loop::RecordMutex().unlock();
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        if (held->SubmittedEpoch() < serial) return finish(false);
        return finish(held->WaitRecordedFor(serial, waitNanoseconds));
    }

    static bool submitForLoop(VulkanDevice& held, std::uint64_t serial) {
        if (ResidencyService::Get().BindFailure() != VK_SUCCESS || !Loop::RecordMutex().try_lock()) return false;
        const std::lock_guard lock(Loop::RecordMutex(), std::adopt_lock);
        if (held.SubmittedEpoch() < serial) held.SubmitRecorded(false);
        return true;
    }

    Mapping CurrentMapping() override {
        return {GuestAllocations::GuestAllocationsMapGeneration_nid_postfix(), ResidencyService::Get().Removals()};
    }

    bool ReadFaultMirror(std::uint64_t address, std::span<std::byte> out) override {
        return readMirror(address, out, RecordWait / MemoryCore::ResolveAttempts);
    }

    bool ReadMirror(std::uint64_t address, std::span<std::byte> out) override {
        return readMirror(address, out, RecordWait);
    }

    bool readMirror(std::uint64_t address, std::span<std::byte> out, std::chrono::milliseconds limit) {
        std::unique_lock<Loop::RecordMutexType> recordLock(Loop::RecordMutex(), std::defer_lock);
        if (!ResidencyService::Get().ReadsOffGpuMutex() && !Bypass() && !recordLock.try_lock_for(limit)) {
            if (!lockTimeoutSeen.exchange(true)) WriteFaultMessage("[recode-gpu-owned] mirror read timed out waiting for the record mutex at 0x%llx\n", static_cast<unsigned long long>(address));
            return false;
        }
        const std::array ranges{std::pair{address, static_cast<std::uint64_t>(out.size())}};
        const auto pieces = ResidencyService::Get().ReadBack(ranges);
        std::uint64_t covered = 0;
        for (const auto& piece : pieces) {
            if (piece.guest != address + covered || piece.bytes.size() > out.size() - covered) return false;
            std::memcpy(out.data() + covered, piece.bytes.data(), piece.bytes.size());
            covered += piece.bytes.size();
        }
        return covered == out.size();
    }

    bool ReadMirrorRanges(std::span<const DirtyRange> ranges, std::span<std::byte> out) override {
        if (!ResidencyService::Get().ReadsOffGpuMutex()) return MemoryHost::ReadMirrorRanges(ranges, out);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> wanted;
        std::vector<std::size_t> offsets;
        wanted.reserve(ranges.size());
        offsets.reserve(ranges.size());
        std::size_t total = 0;
        for (const auto& range : ranges) {
            wanted.emplace_back(range.address, range.size);
            offsets.push_back(total);
            total += static_cast<std::size_t>(range.size);
        }
        if (total > out.size()) return false;
        const auto pieces = ResidencyService::Get().ReadBack(wanted);
        std::size_t covered = 0;
        for (const auto& piece : pieces) {
            for (std::size_t index = 0; index < ranges.size(); ++index) {
                const auto begin = std::max(piece.guest, ranges[index].address);
                const auto end = std::min(piece.guest + piece.bytes.size(), ranges[index].address + ranges[index].size);
                if (begin >= end) continue;
                std::memcpy(out.data() + offsets[index] + (begin - ranges[index].address), piece.bytes.data() + (begin - piece.guest), static_cast<std::size_t>(end - begin));
                covered += static_cast<std::size_t>(end - begin);
            }
        }
        return covered == total;
    }

    std::byte* View(std::uint64_t address, std::size_t bytes) override {
        return lookUpView(address, bytes);
    }

    std::byte* PatientView(std::uint64_t address, std::size_t bytes) override {
        return Mirror::PatientView(address, bytes);
    }

#ifdef __linux__
    std::byte* FaultView(std::uint64_t address, std::size_t bytes) override {
        auto* view = View(address, bytes);
        if (view != nullptr || Bypass()) return view;
        const auto deadline = std::chrono::steady_clock::now() + ViewWaitLimit;
        while (view == nullptr && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            view = View(address, bytes);
        }
        return view;
    }
#endif

    std::vector<DirtyRange> ViewedPieces(std::uint64_t address, std::uint64_t size) override {
        return Mirror::ViewedPieces(address, size);
    }

    bool FullyViewed(std::uint64_t address, std::uint64_t size) override {
        return Mirror::FullyViewed(address, size);
    }

    void Upload(std::uint64_t address, std::uint64_t size) override {
        auto& core = MemoryCore::Get();
        const auto writtenSeq = core.Written().Capture(0u).sequence;
        const std::array ranges{DirtyRange{address, size}};
        const auto kept = core.WithoutGpuWritten(ranges);
        if (kept.size() != 1u || kept.front().size != size) skippedUploadBytes.fetch_add(size - std::accumulate(kept.begin(), kept.end(), std::uint64_t{0}, [](std::uint64_t sum, const DirtyRange& range) { return sum + range.size; }), std::memory_order_relaxed);
        if (!kept.empty()) ResidencyService::Get().NoteDirtyUnlessWrittenAfter(kept, writtenSeq);
    }

    bool Bypass() override {
        return GuestMemory::GpuMutex().HeldByThisThread() || Loop::RecordMutex().HeldByThisThread();
    }

    bool ImagePage(std::uint64_t page) override {
        const auto* table = Resolve::Surfaces();
        return table != nullptr && !table->StaleOverlapping(page, PageBytes).empty();
    }

private:
    std::shared_ptr<VulkanDevice> Device() {
        std::lock_guard lock(mutex);
        return device.lock();
    }

    std::mutex mutex;
    std::weak_ptr<VulkanDevice> device;
    std::atomic<bool> lockTimeoutSeen{false};
};

Host& host() {
    static auto& shared = *new Host();
    return shared;
}

bool sameMapping(const Images::Surface& record) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> changes;
    std::uint64_t now = 0;
    if (!GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(record.targetGeneration, changes, now)) return false;
    for (const auto& [first, last] : changes) {
        if (first < record.key.address + record.key.bytes && record.key.address < last) return false;
    }
    return true;
}

bool packedColour(const Images::VulkanSurface& image, const Images::SurfaceKey& key) {
    const auto& resource = image.Resource();
    const auto& geometry = image.Geometry();
    if (!image.Initialized() || image.PendingClear() || image.Compressed() || image.CurrentLayout() == VK_IMAGE_LAYOUT_UNDEFINED ||
        resource.tileMode != Graphics::TextureTileMode::kLinear || resource.dccAddress != 0u || resource.samples != 1u || resource.baseAddress != key.address ||
        geometry.mips.size() != 1u || geometry.imageLayers != 1u || geometry.imageDepth != 1u || geometry.guestBytes != key.bytes ||
        Graphics::IsConvertedTextureFormat(resource.format) || Graphics::IsRepackedTextureFormat(resource.format) ||
        Graphics::ResolveTextureFormat(resource.format) != image.Format()) return false;
    const auto& mip = geometry.mips.front();
    return mip.width == key.width && mip.height == key.height && mip.tiledOffset == 0u &&
           std::uint64_t{mip.width} * Graphics::BytesPerElement(resource.format) == mip.pitchBytes &&
           std::uint64_t{mip.pitchBytes} * mip.height == key.bytes;
}

void flushLinearTarget(std::uint64_t address, std::size_t bytes) {
    if (!Images::LinearTargetsDrawn()) return;
    if (!bytes || address + bytes < address || Graphics::Recorder::InCompletion() || Record::OnHostCopyThread() ||
        GuestMemory::GpuMutex().HeldByThisThread() || Loop::RecordMutex().HeldByThisThread()) return;
    {
        std::unique_lock recording(Loop::RecordMutex(), std::try_to_lock);
        if (!recording) return;
        const auto access = Resolve::TrySurfaces();
        const auto* table = access.table;
        if (!table || !table->Occupied(address, bytes) || table->StaleOverlapping(address, bytes).empty()) return;
    }
    std::unique_lock gpu(GuestMemory::GpuMutex(), std::try_to_lock);
    if (!gpu) return;
    const auto access = Resolve::TrySurfaces();
    auto* table = access.table;
    if (!table || !access.device || !table->Occupied(address, bytes)) return;
    const auto& context = access.device->graphicsContextRef();
    if (!context.recorder || context.recorder != Graphics::Recorder::Active() || !context.recorder->Idle() || Record::LandingsPending()) return;
    const auto records = table->Overlapping(address, bytes);
    if (records.size() != 1u) return;
    auto& record = *records.front();
    const auto& key = record.key;
    if (!record.targetGeneration || key.address + key.bytes < key.address || record.retired || record.refreshing ||
        record.state != Images::State::Ready || !record.gpuNewer || !record.mirrorStale) return;
    const auto first = std::max(address, key.address);
    const auto last = std::min(address + bytes, key.address + key.bytes);
    if (last <= first) return;
    for (const auto& [begin, end] : record.published) {
        if (begin <= first && last <= end) return;
    }
    auto* image = dynamic_cast<Images::VulkanSurface*>(record.device.get());
    if (!image || image->DeviceContext().device != context.device || !packedColour(*image, key)) return;
    const auto heldImage = record.device;
    auto& core = MemoryCore::Get();
    const auto generation = record.generation;
    const auto stamp = record.stamp;
    const auto imageStamp = record.imageStamp;
    const auto current = [&] {
        return Images::Current(record, generation) && record.device == heldImage && record.stamp == stamp && record.imageStamp == imageStamp &&
               record.gpuNewer && record.mirrorStale && sameMapping(record) &&
               (!table->ChangedSinceWrite(record) || (record.guestAtFlush.size() == key.bytes && table->ChangedOnlyByCpuSinceWrite(record))) &&
               !core.Written().Any(first, last - first) && core.Pages().NoGpuOwnedIn(first, last - first);
    };
    if (!current()) return;
    auto* target = GuestMemory::OwnStoreTarget(first, last - first);
    if (!target || !GuestMemory::Accessible(target, last - first, true)) return;
    Graphics::Buffer buffer(context, key.bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    Graphics::CommandBatch batch(context);
    const auto layout = image->CurrentLayout();
    image->EnsureLayout(batch.Handle(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {key.width, key.height, 1}};
    context.Function<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(batch.Handle(), image->Image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer.Handle(), 1, &region);
    image->EnsureLayout(batch.Handle(), layout);
    Graphics::RecordMemoryBarrier(context, batch.Handle(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    batch.SubmitAndWait();
    buffer.Invalidate();
    const auto pin = GuestAllocations::GuestAllocationsLookup_nid_postfix(first, true);
    if (pin && pin->address < last && (pin->address > first || !pin->writable || last - pin->address > pin->bytes)) return;
    std::vector<std::byte> guest;
    if (last - first < key.bytes && record.guestAtFlush.empty() && !core.Written().Any(key.address, key.bytes) && core.Pages().NoGpuOwnedIn(key.address, key.bytes)) {
        if (const auto* whole = static_cast<const std::byte*>(GuestMemory::OwnStoreTarget(key.address, key.bytes)); whole != nullptr && GuestMemory::Accessible(whole, key.bytes)) guest.assign(whole, whole + key.bytes);
    }
    if (!current() || target != GuestMemory::OwnStoreTarget(first, last - first) || !GuestMemory::Accessible(target, last - first, true)) return;
    if (!guest.empty()) record.guestAtFlush = std::move(guest);
    const Events::StoreOwner owner(Images::OwnerOf(record));
    const auto* memory = static_cast<const std::byte*>(target);
    const auto publish = [&](std::uint64_t begin, std::uint64_t end) {
        if (begin >= end) return;
        auto& before = record.guestAtFlush;
        const auto unchanged = [&](std::uint64_t at) { return before.empty() || memory[at - first] == before[at - key.address]; };
        while (begin < end) {
            while (begin < end && !unchanged(begin)) ++begin;
            auto stop = before.empty() ? end : begin;
            while (stop < end && unchanged(stop)) ++stop;
            if (begin == stop) return;
            const auto landed = buffer.Bytes().subspan(begin - key.address, stop - begin);
            GuestMemory::StoreOwnBytes(begin, landed);
            if (!before.empty()) std::ranges::copy(landed, before.begin() + static_cast<std::ptrdiff_t>(begin - key.address));
            begin = stop;
        }
    };
    auto cursor = first;
    auto begin = first;
    auto end = last;
    auto it = record.published.begin();
    while (it != record.published.end() && it->second < first) ++it;
    while (it != record.published.end() && it->first <= last) {
        publish(cursor, it->first);
        cursor = std::max(cursor, it->second);
        begin = std::min(begin, it->first);
        end = std::max(end, it->second);
        it = record.published.erase(it);
    }
    publish(cursor, last);
    record.published.emplace(it, begin, end);
    if (begin <= key.address && end >= key.address + key.bytes) record.guestAtFlush = {};
}

struct WriteBackStagingState {
    VkDevice device = VK_NULL_HANDLE;
    std::shared_ptr<Graphics::Buffer> buffer;
};

WriteBackStagingState& writeBackStaging() {
    static auto& staging = *new WriteBackStagingState();
    return staging;
}

void writeBackBatch(Graphics::Recorder& recorder, const Graphics::Context& context, VkCommandBuffer commands, std::uint64_t serial) {
    if (&recorder != Graphics::Recorder::Active()) return;
    auto& core = MemoryCore::Get();
    auto& state = writeBackStaging();
    if (state.buffer != nullptr && state.device != context.device) {
        state.buffer.reset();
        state.device = VK_NULL_HANDLE;
        core.SetWriteBackStaging(nullptr, {});
    }
    auto& staging = state.buffer;
    if (staging == nullptr) {
        const auto bytes = static_cast<std::size_t>(MemoryCore::WriteBackSlots) * PageBytes;
        try {
            staging = std::make_shared<Graphics::Buffer>(context, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            core.SetWriteBackStaging(staging->Bytes().data(), {});
        } catch (const std::exception&) {
            staging = std::make_shared<Graphics::Buffer>(context, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            core.SetWriteBackStaging(staging->Bytes().data(), [held = staging] { held->Invalidate(); });
        }
        state.device = context.device;
    }
    auto copies = core.TakeWriteBacks(serial);
    if (copies.empty()) return;
    std::vector<std::pair<std::uint64_t, VkBufferCopy>> regions;
    std::vector<std::uint64_t> copiedPages;
    regions.reserve(copies.size());
    copiedPages.reserve(copies.size());
    for (const auto& copy : copies) {
        const auto span = ResidencyService::Get().MirrorSpan(copy.page, PageBytes);
        if (!span || span->handle == 0u || span->bytes < PageBytes) {
            core.DropWriteBack(copy.page, serial);
            continue;
        }
        regions.push_back({span->handle, VkBufferCopy{span->offset, static_cast<VkDeviceSize>(copy.slot) * PageBytes, PageBytes}});
        copiedPages.push_back(copy.page);
    }
    if (regions.empty()) return;
    std::ranges::sort(regions, {}, &std::pair<std::uint64_t, VkBufferCopy>::first);
    Graphics::RecordMemoryBarrier(context, commands, GuestShaderStages(context) | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    const auto copyBuffer = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    std::vector<VkBufferCopy> group;
    for (std::size_t first = 0; first < regions.size();) {
        auto last = first;
        group.clear();
        while (last < regions.size() && regions[last].first == regions[first].first) group.push_back(regions[last++].second);
        copyBuffer(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(regions[first].first)), staging->Handle(), static_cast<std::uint32_t>(group.size()), group.data());
        first = last;
    }
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    static auto lastReport = std::chrono::steady_clock::now();
    if (const auto now = std::chrono::steady_clock::now(); now - lastReport >= std::chrono::seconds(10)) {
        lastReport = now;
        const auto tally = core.WriteBackCounts();
        std::fprintf(stderr, "[recode-write-back] %llu pages copied at batch ends, %llu landed from them; missed: %llu not kept, %llu not copied, %llu not complete, %llu written since; %llu of %u slots in use\n", static_cast<unsigned long long>(tally.copied), static_cast<unsigned long long>(tally.landed), static_cast<unsigned long long>(tally.missed[0]), static_cast<unsigned long long>(tally.missed[1]), static_cast<unsigned long long>(tally.missed[2]), static_cast<unsigned long long>(tally.missed[3]), static_cast<unsigned long long>(tally.slotsUsed), MemoryCore::WriteBackSlots);
        if (const auto holds = MemoryCoreHold::Report(); !holds.empty()) std::fprintf(stderr, "[recode-core-holds] 10 s%s\n[recode-consume-stages] 10 s: %s\n", holds.c_str(), MemoryCore::ConsumeReport().c_str());
    }
}

}

std::uint64_t SkippedUploadBytes() {
    return skippedUploadBytes.load(std::memory_order_relaxed);
}

std::byte* PatientView(std::uint64_t address, std::size_t bytes) {
    if (bytes == 0) return nullptr;
    if (auto* view = lookUpView(address, bytes); view != nullptr) return view;
    const auto first = firstPageBytes(address, bytes);
    if (first < bytes && lookUpView(address, first) != nullptr) return nullptr;
    if (!Protector::SectionBacked(address) || knownUnviewed(address)) return nullptr;
    viewWaited.fetch_add(1, std::memory_order_relaxed);
    const auto began = std::chrono::steady_clock::now();
    bool found = false;
    for (int tries = 0; !found; ++tries) {
        if (tries < ViewSpins) std::this_thread::yield();
        else if (std::chrono::steady_clock::now() - began >= ViewWaitLimit) break;
        else std::this_thread::sleep_for(std::chrono::microseconds(100));
        found = lookUpView(address, first) != nullptr;
    }
    viewWaitMicroseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - began).count()), std::memory_order_relaxed);
    if (!found) {
        noteUnviewed(address);
        return nullptr;
    }
    viewFound.fetch_add(1, std::memory_order_relaxed);
    return lookUpView(address, bytes);
}

namespace {

struct ViewedPiecesEntry {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    std::uint64_t generation = 0;
    std::uint64_t mapGeneration = 0;
    std::vector<DirtyRange> pieces;
    bool fullyViewed = false;
    bool valid = false;
};

struct ViewedPiecesCache {
    SrwMutex mutex;
    std::array<ViewedPiecesEntry, 1024> entries{};
};

ViewedPiecesCache& viewedPiecesCache() {
    static auto& shared = *new ViewedPiecesCache();
    return shared;
}

std::size_t viewedPiecesSlot(std::uint64_t address, std::uint64_t size, std::size_t mask) {
    return static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (size * 14029467366897019727ull)) >> 54u) & mask;
}

std::vector<DirtyRange> computeViewedPieces(std::uint64_t address, std::uint64_t size, bool& fullyViewed) {
    std::vector<DirtyRange> pieces;
    const auto end = address + size;
    std::uint64_t holes = 0;
    std::uint64_t covered = 0;
    for (auto cursor = address; cursor < end && holes < PieceHolePages;) {
        const auto pageEnd = cursor + firstPageBytes(cursor, end - cursor);
        if (PatientView(cursor, static_cast<std::size_t>(pageEnd - cursor)) == nullptr) {
            ++holes;
            cursor = pageEnd;
            continue;
        }
        auto viewed = pageEnd;
        if (lookUpView(cursor, static_cast<std::size_t>(end - cursor)) != nullptr) {
            viewed = end;
        } else {
            auto unviewed = end;
            while (unviewed - viewed > PageBytes) {
                const auto middle = viewed + std::max<std::uint64_t>(((unviewed - viewed) / 2) & ~(PageBytes - 1), PageBytes);
                if (lookUpView(cursor, static_cast<std::size_t>(middle - cursor)) != nullptr) viewed = middle;
                else unviewed = middle;
            }
        }
        pieces.push_back({cursor, viewed - cursor});
        covered += viewed - cursor;
        cursor = viewed;
    }
    fullyViewed = covered == size && !pieces.empty();
    return pieces;
}

}

std::vector<DirtyRange> ViewedPieces(std::uint64_t address, std::uint64_t size) {
    auto& shared = viewedPiecesCache();
    const auto cacheSlot = viewedPiecesSlot(address, size, shared.entries.size() - 1u);
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto mapGeneration = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
    if (size != 0) {
        std::shared_lock lock(shared.mutex);
        const auto& entry = shared.entries[cacheSlot];
        if (entry.valid && entry.address == address && entry.size == size && entry.generation == generation && entry.mapGeneration == mapGeneration) return entry.pieces;
    }
    bool fullyViewed = false;
    auto pieces = computeViewedPieces(address, size, fullyViewed);
    if (size != 0 && GuestAllocations::GuestAllocationsGeneration_nid_postfix() == generation && GuestAllocations::GuestAllocationsMapGeneration_nid_postfix() == mapGeneration) {
        std::unique_lock lock(shared.mutex);
        shared.entries[cacheSlot] = {address, size, generation, mapGeneration, pieces, fullyViewed, true};
    }
    return pieces;
}

bool FullyViewed(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return false;
    struct TlsEntry {
        std::uint64_t address = 0;
        std::uint64_t size = 0;
        std::uint64_t generation = 0;
        std::uint64_t mapGeneration = 0;
        bool fullyViewed = false;
        bool valid = false;
    };
    static FastTls<std::array<TlsEntry, 256>> tlsCache;
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto mapGeneration = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
    auto& tlsEntries = tlsCache.Get();
    auto& tlsSlot = tlsEntries[viewedPiecesSlot(address, size, tlsEntries.size() - 1u)];
    if (tlsSlot.valid && tlsSlot.address == address && tlsSlot.size == size && tlsSlot.generation == generation && tlsSlot.mapGeneration == mapGeneration) {
        return tlsSlot.fullyViewed;
    }
    auto& shared = viewedPiecesCache();
    const auto cacheSlot = viewedPiecesSlot(address, size, shared.entries.size() - 1u);
    {
        std::shared_lock lock(shared.mutex);
        const auto& entry = shared.entries[cacheSlot];
        if (entry.valid && entry.address == address && entry.size == size && entry.generation == generation && entry.mapGeneration == mapGeneration) {
            tlsSlot = {address, size, generation, mapGeneration, entry.fullyViewed, true};
            return entry.fullyViewed;
        }
    }
    bool fullyViewed = false;
    auto pieces = computeViewedPieces(address, size, fullyViewed);
    if (GuestAllocations::GuestAllocationsGeneration_nid_postfix() == generation && GuestAllocations::GuestAllocationsMapGeneration_nid_postfix() == mapGeneration) {
        {
            std::unique_lock lock(shared.mutex);
            shared.entries[cacheSlot] = {address, size, generation, mapGeneration, std::move(pieces), fullyViewed, true};
        }
        tlsSlot = {address, size, generation, mapGeneration, fullyViewed, true};
    }
    return fullyViewed;
}

ViewWaitCounts ViewWaits() {
    return {viewWaited.load(std::memory_order_relaxed), viewFound.load(std::memory_order_relaxed), viewWaitMicroseconds.load(std::memory_order_relaxed)};
}

bool WritesEnabled() {
    static const bool enabled = ResidencyService::MirrorAddressing();
    return enabled;
}

void ResetForDevice() {
    auto& state = writeBackStaging();
    state.buffer.reset();
    state.device = VK_NULL_HANDLE;
    MemoryCore::Get().SetWriteBackStaging(nullptr, {});
}

void Attach(const std::shared_ptr<VulkanDevice>& device) {
    if (!WritesEnabled()) return;
    static std::atomic<VulkanDevice*> attached{nullptr};
    if (attached.exchange(device.get(), std::memory_order_acq_rel) == device.get()) return;
    host().Attach(device);
    MemoryCore::Get().SetHost(&host());
    ResidencyService::Get().SetBatchedBinds(true);
    ResidencyService::Get().SetKeep([](std::uint64_t address, std::uint64_t size) { return MemoryCore::Get().Written().Any(address, size); });
    GuestMemory::SetMirrorFlushHook([](std::uint64_t address, std::size_t bytes) {
        flushLinearTarget(address, bytes);
        MemoryCore::Get().FlushGpuWrites(address, bytes);
    });
    GuestMemory::SetMirrorReadHook([](std::uint64_t address, std::size_t bytes, bool resolve) {
        auto& core = MemoryCore::Get();
        return resolve ? core.PrepareHostRead(address, bytes) : core.Pages().NoGpuOwnedIn(address, bytes);
    });
    GuestMemory::SetMirrorUnwrittenReadHook([](void* destination, std::uint64_t address, std::size_t bytes) {
        return MemoryCore::Get().TryReadUnwrittenOwned(address, destination, bytes);
    });
    Graphics::Recorder::SetBatchEndHook(&writeBackBatch);
}

}
