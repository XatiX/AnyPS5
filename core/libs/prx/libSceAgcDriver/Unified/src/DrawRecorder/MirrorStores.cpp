#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

void queueHostCopy(std::function<void()> landing) {
    auto& copies = hostCopies();
    {
        std::lock_guard lock(copies.mutex);
        copies.queue.push_back(HostCopyItem{std::move(landing), nullptr});
        if (!copies.started) {
            copies.started = true;
            std::thread(hostCopyLoop).detach();
        }
    }
    copies.wake.notify_one();
}

}

bool CapturesLoopEvents() {
    return frameCapture().ops != 0u;
}

void NoteCaptureEvent(std::string line) {
    auto& events = captureEvents();
    std::lock_guard lock(events.mutex);
    if (events.lines.size() < 65536u) events.lines.push_back(std::move(line));
}

void AfterLandings(std::function<void()> action) {
    if (!usesHostCopyThread()) {
        action();
        return;
    }
    batchLandings().pending.fetch_add(1, std::memory_order_acq_rel);
    queueHostCopy(std::move(action));
}

void NoteLandingsAwaited() {
    batchLandings().pending.fetch_add(1, std::memory_order_acq_rel);
    batchLandings().scheduled.fetch_add(1, std::memory_order_relaxed);
}

void NoteLandingsDone() {
    batchLandings().ran.fetch_add(1, std::memory_order_relaxed);
    batchLandings().pending.fetch_sub(1, std::memory_order_acq_rel);
}

bool OnHostCopyThread() {
    return onHostCopyThreadTls.Get() != 0u;
}

void WaitForPriorHostCopies() {
    if (!usesHostCopyThread() || onHostCopyThreadTls.Get() != 0u || batchLandings().pending.load(std::memory_order_acquire) == 0u) return;
    auto marker = std::make_shared<std::promise<void>>();
    auto reached = marker->get_future();
    AfterLandings([marker] { marker->set_value(); });
    reached.get();
}

void DrainHostCopies() {
    if (!usesHostCopyThread()) return;
    auto& copies = hostCopies();
    std::unique_lock lock(copies.mutex);
    copies.drained.wait(lock, [&] { return copies.queue.empty() && !copies.running; });
}

void LandAfterBatch(Graphics::Recorder& recorder, std::function<void()> landing) {
    auto& landings = batchLandings();
    landings.pending.fetch_add(1, std::memory_order_acq_rel);
    landings.scheduled.fetch_add(1, std::memory_order_relaxed);
    if (usesHostCopyThread()) {
        recorder.OnComplete([landing = std::move(landing)]() mutable { queueHostCopy(std::move(landing)); });
        return;
    }
    recorder.OnComplete([landing = std::move(landing)] { runLanding(landing); });
}

SampleSlots::SampleSlots(const Context& context, std::uint64_t count) : buffer(std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(SlotBytes * count), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)), device(context.device), count(count) {}

static const std::shared_ptr<SampleSlots>& freeSampleSlots(const Context& context) {
    constexpr std::uint64_t FirstSlots = 16384;
    constexpr std::uint64_t MostSlots = 262144;
    static std::shared_ptr<SampleSlots> slots;
    if (slots == nullptr || slots->device != context.device) {
        slots = std::make_shared<SampleSlots>(context, FirstSlots);
    } else if (slots->taken - slots->landed.load(std::memory_order_acquire) >= slots->count) {
        slots = std::make_shared<SampleSlots>(context, std::min(2u * slots->count, MostSlots));
    }
    return slots;
}

std::optional<SampleLanding> RecordSampleDump(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes, std::uint32_t blocks, bool deferEventNote) {
    struct SampleMirrorCache {
        std::uint64_t page = 0;
        std::uint64_t mirror = 0;
        std::uint64_t removals = ~std::uint64_t{0};
    };
    static FastTls<std::array<SampleMirrorCache, 16>> cacheTls;
    auto& residency = ResidencyService::Get();
    std::uint64_t mirror = 0;
    const auto page = address & ~std::uint64_t{4095u};
    const bool singlePage = bytes != 0u && ((address + bytes - 1u) & ~std::uint64_t{4095u}) == page;
    const auto removals = residency.Removals();
    if (singlePage) {
        auto& entry = cacheTls.Get()[static_cast<std::size_t>(((page >> 12u) * 0x9e3779b97f4a7c15ull) >> 60u)];
        if (entry.page == page && entry.removals == removals && entry.mirror != 0u) {
            mirror = entry.mirror + (address - page);
        } else {
            const auto pageMirror = residency.TranslateMapped(page, 4096u);
            if (pageMirror != 0u && residency.Removals() == removals) {
                entry = {page, pageMirror, removals};
                mirror = pageMirror + (address - page);
            }
        }
    }
    if (mirror == 0u) {
        mirror = residency.TranslateMapped(address, bytes);
    }
    if (mirror == 0u) {
        const auto span = residency.MirrorSpan(address, bytes);
        mirror = span ? span->address : 0u;
    }
    if (mirror == 0u || bytes > SampleSlots::SlotBytes || !context.bufferDeviceAddress) {
        static std::atomic<std::uint32_t> missing{0};
        if (missing.fetch_add(1, std::memory_order_relaxed) < 8u) std::fprintf(stderr, "[recode-fatal] occlusion dump at 0x%llx+0x%llx dropped: no mirror span or landing slot\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
        return std::nullopt;
    }
    const auto& slots = freeSampleSlots(context);
    const auto offset = (slots->taken % slots->count) * SampleSlots::SlotBytes;
    if (!recorder.DumpSamplesPair(mirror, slots->buffer->DeviceAddress() + offset, address, blocks)) return std::nullopt;
    ++slots->taken;
    if (const auto serial = recorder.OpenBatchSerial(); std::exchange(slots->kept, serial) != serial) recorder.Keep(slots->buffer);
    const std::array written{std::pair{address, address + bytes}};
    if (deferEventNote) RouteMemory::NoteGpuWrites(written);
    else Events::NoteRanges(written, 0, "sample dumps");
    sampleDumpsLanded.fetch_add(1, std::memory_order_relaxed);
    return SampleLanding{slots, offset};
}

bool DumpSamplesToMirror(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes, std::uint32_t blocks) {
    const auto landing = RecordSampleDump(context, recorder, address, bytes, blocks);
    if (!landing) return false;
    LandAfterBatch(recorder, [landing = *landing, address, blocks] {
        landing.slots->buffer->Invalidate();
        const auto dump = std::span<const std::byte>(landing.slots->buffer->Bytes()).subspan(static_cast<std::size_t>(landing.offset));
        for (auto left = blocks; left != 0u; left &= left - 1u) {
            const auto at = static_cast<std::size_t>(std::countr_zero(left)) * Pm4::SampleDumpStride;
            MemoryCore::Get().LandGpuWrite(address + at, dump.subspan(at, Pm4::SampleDumpBlockBytes));
        }
        landing.slots->landed.fetch_add(1u, std::memory_order_acq_rel);
    });
    return true;
}

int StoreToMirror(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue) {
    if (recorder.Idle()) {
        storesAtOnce.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    const auto span = ResidencyService::Get().MirrorSpan(address, bytes.size());
    const auto imported = LabelImports::For(context, address, bytes.size());
    if (imported) {
        if (span && span->handle != 0u) {
            shared().ClobberPendingGhosts(address, bytes.size());
            recorder.RecordStore(reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span->handle)), static_cast<VkDeviceSize>(span->offset), bytes, address);
            std::vector<std::byte> before(bytes.size());
            const bool readable = Protector::Readable(address) && Protector::Readable(address + bytes.size() - 1u);
            if (readable) std::memcpy(before.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), bytes.size());
            const auto sequence = readable ? MemoryCore::Get().NoteStoredBytes(address, before, recorder.OpenBatchSerial()) : MemoryCore::Get().NoteWrittenBytes(address, bytes.size(), recorder.OpenBatchSerial());
            LandAfterBatch(recorder, [address, sequence, stored = std::vector<std::byte>(bytes.begin(), bytes.end())] {
                MemoryCore::Get().ReleaseStoredBytes(address, stored.size(), sequence);
                if (!GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), stored.size(), false)) return;
                if (std::memcmp(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), stored.data(), stored.size()) == 0) return;
                const std::array changed{DirtyRange{address, stored.size()}};
                ResidencyService::Get().NoteDirty(changed);
                storesRewrittenByCpu.fetch_add(1, std::memory_order_relaxed);
            });
        }
        recorder.RecordStore(imported->buffer, imported->offset, bytes, address);
        recorder.NoteLabel(address, bytes, stamp, queue);
        storesThroughImports.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (!span || span->handle == 0u) {
        storesBesideMirror.fetch_add(1, std::memory_order_relaxed);
        recorder.NoteLabel(address, bytes, stamp, queue);
        LandAfterBatch(recorder, [address, stored = std::vector<std::byte>(bytes.begin(), bytes.end())] { MemoryCore::Get().LandGpuWrite(address, stored); });
        return 0;
    }
    shared().ClobberPendingGhosts(address, bytes.size());
    recorder.RecordStore(reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span->handle)), static_cast<VkDeviceSize>(span->offset), bytes, address);
    const std::array written{std::pair{address, address + bytes.size()}};
    std::uint64_t sequence = 0;
    {
        RouteMemory::NoteGpuWrites(written);
        const auto mark = MemoryCore::Get().NoteGpuWrite(address, bytes.size(), recorder.OpenBatchSerial(), true);
        if (!mark.upload.empty()) ResidencyService::Get().NoteDirty(mark.upload);
        sequence = mark.sequence;
    }
    Events::NoteRanges(written, 0, "packet stores");
    recorder.NoteLabel(address, bytes, stamp, queue);
    const auto batchSerial = recorder.OpenBatchSerial();
    LandAfterBatch(recorder, [address, sequence, batchSerial, recorded = TickClock::now(), stored = std::vector<std::byte>(bytes.begin(), bytes.end())] {
        auto& core = MemoryCore::Get();
        core.LandGpuWrite(address, stored, nullptr, batchSerial);
        core.ReleaseLandedWrite(address, stored.size(), sequence);
        const auto waited = elapsed(recorded);
        storeLandingNanoseconds.fetch_add(waited, std::memory_order_relaxed);
        storeLandings.fetch_add(1, std::memory_order_relaxed);
        auto seen = storeLandingMaxNanoseconds.load(std::memory_order_relaxed);
        while (waited > seen && !storeLandingMaxNanoseconds.compare_exchange_weak(seen, waited, std::memory_order_relaxed)) {
        }
    });
    storesToMirror.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

std::shared_ptr<Graphics::Buffer> ReadMirrorAfterBatch(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes) {
    shared().FlushPendingGhosts(context, recorder, address, bytes);
    const auto from = ResidencyService::Get().MirrorSpan(address, bytes);
    if (!from || from->handle == 0u) return nullptr;
    auto landing = std::make_shared<Graphics::Buffer>(context, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy region{from->offset, 0, bytes};
    context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(from->handle)), landing->Handle(), 1, &region);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    recorder.Keep(landing);
    return landing;
}

static void bringCopySource(const Context& context, Graphics::Recorder& recorder, const Pm4::MemoryCopy& copy) {
    if (recorder.HasQueuedKeyStores()) recorder.FlushKeyStores();
    if (recorder.HasQueuedStores()) recorder.FlushStores();
    const std::array read{std::pair{copy.source, static_cast<std::uint64_t>(copy.bytes)}};
    static_cast<void>(RouteMemory::ConsumeIn(read, nullptr, MemoryCore::Get().BusyCheckFloor()));
    shared().YieldToCopy(context, copy);
}

static void recordCopyUploads(Graphics::Recorder& recorder, RouteMemory::GuestRanges ranges) {
    if (!RouteMemory::UploadsPendingBeside(ranges)) return;
    std::vector<std::shared_ptr<void>> kept;
    static_cast<void>(RouteMemory::RecordPendingUploads(recorder.Commands(), kept));
    for (auto& object : kept) recorder.Keep(std::move(object));
}

std::shared_ptr<Graphics::Buffer> ReadForCopy(const Context& context, Graphics::Recorder& recorder, const Pm4::MemoryCopy& copy) {
    RouteMemory::OwnedSpan served;
    const bool tracked = RouteMemory::ServeOwned(context, copy.source, copy.bytes, &served);
    bringCopySource(context, recorder, copy);
    if (!tracked) return nullptr;
    recordCopyUploads(recorder, std::array{std::pair{copy.source, copy.source + copy.bytes}});
    return ReadMirrorAfterBatch(context, recorder, copy.source, copy.bytes);
}

bool CopyInMirror(const Context& context, Graphics::Recorder& recorder, const Pm4::MemoryCopy& copy) {
    if (copy.source < copy.destination + copy.bytes && copy.destination < copy.source + copy.bytes) return false;
    auto& residency = ResidencyService::Get();
    RouteMemory::OwnedSpan served;
    const bool tracked = RouteMemory::ServeOwned(context, copy.source, copy.bytes, &served) && RouteMemory::ServeOwned(context, copy.destination, copy.bytes, &served);
    const auto from = tracked ? residency.MirrorSpan(copy.source, copy.bytes) : std::nullopt;
    const auto to = tracked ? residency.MirrorSpan(copy.destination, copy.bytes) : std::nullopt;
    if (!from || !to || from->handle == 0u || to->handle == 0u) {
        copiesBesideMirror.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    bringCopySource(context, recorder, copy);
    shared().FlushPendingGhosts(context, recorder, copy.source, copy.bytes);
    shared().ClobberPendingGhosts(copy.destination, copy.bytes);
    const std::array written{std::pair{copy.destination, copy.destination + copy.bytes}};
    GpuWriteMark mark;
    RouteMemory::NoteGpuWrites(written);
    mark = MemoryCore::Get().NoteGpuWrite(copy.destination, copy.bytes, recorder.OpenBatchSerial());
    if (!mark.upload.empty()) ResidencyService::Get().NoteDirty(mark.upload);
    recordCopyUploads(recorder, std::array{std::pair{copy.source, copy.source + copy.bytes}, written.front()});
    auto landing = std::make_shared<Graphics::Buffer>(context, copy.bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    const auto record = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    const auto source = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(from->handle));
    const auto destination = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(to->handle));
    const VkBufferCopy inMirror{from->offset, to->offset, copy.bytes};
    record(commands, source, destination, 1, &inMirror);
    const VkBufferCopy toLanding{from->offset, 0, copy.bytes};
    record(commands, source, landing->Handle(), 1, &toLanding);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT);
    recorder.Keep(landing);
    static_cast<void>(Events::Shared().NoteCpu(copy.destination, copy.bytes, "packet copies"));
    const auto copySerial = recorder.OpenBatchSerial();
    LandAfterBatch(recorder, [landing, sequence = mark.sequence, copySerial, address = copy.destination, bytes = copy.bytes] {
        landing->Invalidate();
        auto& core = MemoryCore::Get();
        core.LandGpuWrite(address, std::span<const std::byte>(landing->Bytes().data(), bytes), nullptr, copySerial);
        core.ReleaseLandedWrite(address, bytes, sequence);
    });
    copiesInMirror.fetch_add(1, std::memory_order_relaxed);
    return true;
}

}
