#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Runner.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

constexpr std::size_t GpuStoreLimit = 65536;
constexpr std::size_t GpuCopyLimit = std::size_t{16} << 20u;

void notePendingLabel(std::uint64_t address, std::uint64_t bytes) {
    pendingLabels().Note(address, bytes);
}

inline void Runner::storeBytes(const Graphics::Context& context, std::uint64_t address, std::span<const std::byte> bytes, bool inStream, std::unique_lock<RecordMutexType>* heldLock) {
    const bool wide = bytes.size() > sizeof(std::uint64_t);
    static const bool census = ReadbackAhead::CensusOn();
    if (!inStream && !wide && !census && openList != nullptr) {
        auto& recorder = *context.recorder;
        const auto tail = recorder.OpenCompletionTail();
        if (openListRecorder == recorder.Id() && openListTail == tail && tail.first != 0u && openList->UpdateOpenLabel(address, bytes, storeOpcode)) {
            static_cast<void>(Labels::Table().Note(address, bytes, MemoryCore::Get().BusyCheckFloor()));
            if (inRow) owesWake = true;
            else noteLabelChange(true);
            if (bytes.size() >= 4u) {
                std::uint64_t value = 0;
                std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
                recent[recentNext++ % recent.size()] = {address, std::min<std::size_t>(bytes.size(), 8u), value};
                if (FrameTimeline::Tracing()) FrameTimeline::Trace(FrameTimeline::Event::LabelRecorded, address, value);
            }
            if (inRow) ++rowLabels;
            else totals().labels.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    notePendingLabel(address, bytes.size());
    const auto stamp = Labels::Table().Note(address, bytes, MemoryCore::Get().BusyCheckFloor());
    if (inRow) owesWake = true;
    else noteLabelChange(true);
    if (bytes.size() >= 4u) {
        std::uint64_t value = 0;
        std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
        recent[recentNext++ % recent.size()] = {address, std::min<std::size_t>(bytes.size(), 8u), value};
        if (FrameTimeline::Tracing()) FrameTimeline::Trace(FrameTimeline::Event::LabelRecorded, address, value);
    }
    if (inRow) ++rowLabels;
    else totals().labels.fetch_add(1, std::memory_order_relaxed);
    if (inStream && bytes.size() <= GpuStoreLimit && address % 4u == 0u && bytes.size() % 4u == 0u && !bytes.empty()) {
        if (Record::StoreToMirror(context, *context.recorder, address, bytes, stamp, queue) == 0) {
            dropPendingLabel(address, bytes.size(), !inRow);
            return;
        }
        if (heldLock != nullptr && heldLock->owns_lock()) heldLock->unlock();
        GuestMemory::Write(address, bytes, 4);
        dropPendingLabel(address, bytes.size(), !inRow);
        totals().labelsAtOnce.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto add = [&](LandingList& list) {
        if (wide) list.AddBytes(address, bytes, storeOpcode);
        else list.AddLabel(address, bytes, storeOpcode);
    };
    if (auto* const list = landingList(context, Joining::Label, wide ? bytes.size() : 0u); list != nullptr) {
        add(*list);
        return;
    }
    const auto alone = LandingList::Make();
    add(*alone);
    Record::AfterLandings([alone] { alone->Land(TickClock::now()); });
    totals().labelsAtOnce.fetch_add(1, std::memory_order_relaxed);
}

inline std::optional<Pm4::MemoryCopy> Runner::memoryCopyOf(std::span<const std::uint32_t> words) {
    if (auto copy = Pm4::DecodeMemoryCopy(words)) return copy;
    if (words.size() != 6u || ((words[0] >> 8u) & 0xffu) != 0x40u || Pm4::CopyDataToRegister(words)) return std::nullopt;
    const auto source = Pm4::CopyDataSource(words);
    if (source == 0u || source == Pm4::CopyDataSelectGds || source == Pm4::CopyDataGpuClockSource || Pm4::CopyDataImmediate(source)) return std::nullopt;
    const auto from = static_cast<std::uint64_t>(words[2]) | (static_cast<std::uint64_t>(words[3]) << 32u);
    const auto to = static_cast<std::uint64_t>(words[4]) | (static_cast<std::uint64_t>(words[5]) << 32u);
    const auto bytes = Pm4::CopyDataBytes(words);
    if (from == 0u || to == 0u || (from < to + bytes && to < from + bytes)) return std::nullopt;
    return Pm4::MemoryCopy{from, to, bytes};
}

inline void Runner::submitSoon(Graphics::Recorder& recorder, bool urgent) {
    if (inRow) {
        owesSubmit = true;
        return;
    }
    const auto now = TickClock::now();
    const auto recentSubmit = loadSharedSubmit();
    const auto interval = (!urgent && recorder.RenderPassOpen() && !Graphics::Recorder::PendingUrgentSince().has_value())
        ? std::max(WaitSubmitInterval, PassLabelDeadline * 2)
        : WaitSubmitInterval;
    if (recentSubmit.time_since_epoch().count() != 0 && now - recentSubmit < interval) {
        totals().submitsDeferred.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    lastSubmit = now;
    noteSharedSubmit(now);
    submitRecorder(recorder, SubmitCause::Store);
}

inline void Runner::sendCounters() {
    const auto serial = std::exchange(countersSerial, 0u);
    const auto device = serial != 0u ? Resolve::AttachedDevice() : nullptr;
    if (device == nullptr) return;
    std::lock_guard lock(RecordMutex());
    auto* const recorder = device->graphicsContextRef().recorder;
    if (recorder == nullptr || recorder->OpenBatchSerial() != serial) return;
    submitRecorder(*recorder, SubmitCause::Counters);
    totals().countersSent.fetch_add(1, std::memory_order_relaxed);
    lastSubmit = TickClock::now();
    noteSharedSubmit(lastSubmit);
}

inline void Runner::writeCopy(std::uint64_t destination, std::span<const std::byte> bytes) {
    if (GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(destination)), bytes.size(), true)) {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(destination)), bytes.data(), bytes.size());
        RouteMemory::NoteDriverStore(destination, bytes.size());
        return;
    }
    GuestMemory::Write(destination, bytes, 1);
}

inline bool Runner::imagesBeside(VulkanDevice& device, const Pm4::MemoryCopy& copy) {
    std::lock_guard lock(RecordMutex());
    if (!Record::ImagesBesideCopy(device.graphicsContextRef(), copy)) return false;
    totals().copiesBesideImages.fetch_add(1, std::memory_order_relaxed);
    return true;
}

inline std::shared_ptr<Graphics::Buffer> Runner::readForCopy(VulkanDevice& device, const Pm4::MemoryCopy& copy) {
    std::lock_guard lock(RecordMutex());
    const auto& context = device.graphicsContextRef();
    return context.recorder == nullptr ? nullptr : Record::ReadForCopy(context, *context.recorder, copy);
}

inline bool Runner::copyOnGpu(VulkanDevice& device, const Pm4::MemoryCopy& copy, bool besideImages) {
    static const bool ordersCopies = std::getenv("APS5_RECODE_NO_COPIES_IN_MIRROR") == nullptr;
    if (!ordersCopies) return false;
    if (copy.bytes > GpuCopyLimit) {
        totals().copiesTooLarge.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    std::lock_guard lock(RecordMutex());
    const auto& context = device.graphicsContextRef();
    if (context.recorder == nullptr || (!besideImages && context.recorder->Idle())) return false;
    if (LabelsPending(copy.source, copy.bytes) || LabelsPending(copy.destination, copy.bytes) || MemoryCore::Get().HoldsStoredBeside(copy.source, copy.bytes)) {
        totals().copiesBesideLabels.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!Record::CopyInMirror(context, *context.recorder, copy)) {
        totals().copiesUnplaced.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    totals().copiesOnGpu.fetch_add(1, std::memory_order_relaxed);
    return true;
}

inline void Runner::landNow(VulkanDevice& device, std::span<const std::uint32_t> words) {
    if (Gds::Touches(words)) settle(device, "settling for a GDS packet");
    auto copy = memoryCopyOf(words);
    const bool plainCopy = copy.has_value();
    if (!copy && words.size() == 7u && ((words[0] >> 8u) & 0xffu) == 0x50u) {
        const auto end = [&](std::uint32_t select, std::uint32_t low, std::uint32_t high) -> std::optional<std::uint64_t> {
            if (select == 0u || select == 3u) return static_cast<std::uint64_t>(low) | (static_cast<std::uint64_t>(high) << 32u);
            if (select == Pm4::DmaSelectGds) return Pm4::GdsAddress() + low;
            return std::nullopt;
        };
        const auto from = end(Pm4::DmaSource(words), words[2], words[3]);
        const auto to = end(Pm4::DmaDestination(words), words[4], words[5]);
        const auto bytes = Pm4::DmaBytes(words);
        if (from && to && bytes != 0u && (*from + bytes <= *to || *to + bytes <= *from)) copy = Pm4::MemoryCopy{*from, *to, bytes};
    }
    bool overGds = false;
    if (copy) {
        const auto gds = Pm4::GdsAddress();
        const auto overlapsGds = [&](std::uint64_t address) { return address < gds + Pm4::GdsBytes && gds < address + copy->bytes; };
        overGds = overlapsGds(copy->source) || overlapsGds(copy->destination);
        if (overGds) settle(device, "settling for a GDS copy");
    }
    const bool sourcePending = copy && MemoryCore::Get().GpuWritesPending(copy->source, copy->bytes);
    const bool besideImages = copy && !overGds && imagesBeside(device, *copy);
    if ((sourcePending || besideImages) && !overGds && copyOnGpu(device, *copy, besideImages)) return;
    std::shared_ptr<Graphics::Buffer> landing;
    if (besideImages) {
        if (LabelsPending(copy->source, copy->bytes)) settle(device, "settling for a label in a copy source");
        landing = readForCopy(device, *copy);
    } else if (sourcePending && copy->bytes <= GpuStoreLimit && !LabelsPending(copy->source, copy->bytes)) {
        const std::array source{DirtyRange{copy->source, copy->bytes}};
        if (MemoryCore::Get().WithoutGpuWritten(source).empty()) {
            std::lock_guard lock(RecordMutex());
            auto* recorder = device.graphicsContextRef().recorder;
            if (recorder != nullptr) landing = Record::ReadMirrorAfterBatch(device.graphicsContextRef(), *recorder, copy->source, copy->bytes);
        }
    }
    if (besideImages || landing != nullptr) settle(device, "settling for a copy read from the mirror");
    if (landing != nullptr) {
        stage("writing a copy destination");
        landing->Invalidate();
        writeCopy(copy->destination, std::span<const std::byte>(landing->Bytes().data(), static_cast<std::size_t>(copy->bytes)));
        totals().copiesFromMirror.fetch_add(1, std::memory_order_relaxed);
        if (plainCopy) totals().copiesOnCpu.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (plainCopy) totals().copiesOnCpu.fetch_add(1, std::memory_order_relaxed);
    if (copy) {
        const bool sourceReadable = GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(copy->source)), static_cast<std::size_t>(copy->bytes));
        if (MemoryCore::Get().GpuWritesPending(copy->source, copy->bytes) || LabelsPending(copy->source, copy->bytes) || !sourceReadable) settle(device, "settling for a copy source");
        else awaitLandings(device, copy->source, copy->bytes);
        stage("landing a copy source");
        MemoryCore::Get().FlushGpuWrites(copy->source, copy->bytes);
        stage("reading a copy source");
        totals().copiedBytes.fetch_add(copy->bytes, std::memory_order_relaxed);
        std::vector<std::byte> bytes(copy->bytes);
        if (GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(copy->source)), bytes.size())) std::memcpy(bytes.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(copy->source)), bytes.size());
        else GuestMemory::Read(copy->source, bytes, 1);
        stage("writing a copy destination");
        writeCopy(copy->destination, bytes);
        return;
    }
    const auto storeOpcode = (words[0] >> 8u) & 0xffu;
    const auto clock = storeOpcode == 0x40u && words.size() >= 2u && Pm4::CopyDataSource(words) == Pm4::CopyDataGpuClockSource;
    stage(storeOpcode == 0x50u ? "run-time DMA on the CPU" : clock ? "GPU clock store on the CPU" : storeOpcode == 0x40u ? "run-time COPY_DATA on the CPU" : "run-time store on the CPU");
    static const QueueState unwritten{};
    if (const auto resolved = Pm4::ResolveStore(words, unwritten, std::numeric_limits<std::size_t>::max())) {
        const auto bytes = resolved->Bytes();
        if (!bytes.empty()) GuestMemory::Write(resolved->address, bytes, 1);
        return;
    }
    totals().runTimeRefused.fetch_add(1, std::memory_order_relaxed);
    Record::RefuseUnrecorded("loop store", 0, "a store computed at run time has no CPU form (opcode 0x" + std::to_string((words[0] >> 8u) & 0xffu) + ")");
}

inline void Runner::timestamp(VulkanDevice& device, const Pm4::TimestampWrite& write) {
    const auto& context = device.graphicsContextRef();
    auto& recorder = *context.recorder;
    const auto stage = write.stage == Pm4::TimestampStage::ComputeShaders ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT :
                       write.stage == Pm4::TimestampStage::PixelShaders ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    LandingList::Stamp stamp;
    stamp.clock = device.GuestClock(write.systemCounter);
    const auto place = recorder.Stamp(stage, false);
    stamp.pool = place.pool;
    stamp.query = place.index;
    auto* const list = landingList(context, Joining::Label);
    if (list == nullptr) throw std::logic_error("a GPU timestamp was recorded into no batch");
    stamp.serial = Labels::Table().ReserveTimestamp(write.address, write.bytes, MemoryCore::Get().BusyCheckFloor());
    notePendingLabel(write.address, write.bytes);
    list->AddStamp(context, write.address, write.bytes, storeOpcode, stamp);
    if (inRow) ++rowLabels;
    else totals().labels.fetch_add(1, std::memory_order_relaxed);
    totals().timestamps.fetch_add(1, std::memory_order_relaxed);
    submitSoon(recorder);
}

inline void Runner::raise(const Graphics::Context& context, std::uint32_t interrupt) {
    auto* const list = landingList(context, Joining::Urgent);
    if (list == nullptr) {
        Record::AfterLandings([target = queue, interrupt] {
            deliverInterrupt(target, interrupt);
            ReadbackAhead::Released({ReadbackAhead::FenceKind::Interrupt, interrupt, target, 0});
        });
        return;
    }
    if (list->AddInterrupt(queue, interrupt)) totals().interruptsJoined.fetch_add(1, std::memory_order_relaxed);
}

inline void Runner::flushRowLabels() {
    if (!rowPendingBatch.empty()) {
        pendingLabels().NoteBatch(rowPendingBatch);
        rowPendingBatch.clear();
    }
    if (!rowLabelBatch.empty()) {
        Labels::Table().NoteSmallBatch(rowLabelBatch, MemoryCore::Get().BusyCheckFloor());
        rowLabelBatch.clear();
    }
}

inline void Runner::passRowLabels(VulkanDevice& device, const RecordQueue& waiting, std::size_t place, std::size_t end) {
    for (std::size_t at = place; at < end && !rowBrokeDispatch; ++at) {
        const auto& item = waiting.At(at);
        if (!item.operation.plainRelease && (item.words.empty() || !Pm4::PlainRelease(item.words))) {
            rowBrokeDispatch = true;
            Record::BreakDispatchChain();
        }
    }
    try {
        const auto& context = device.graphicsContextRef();
        static const bool census = ReadbackAhead::CensusOn();
        const bool captureEvents = Record::CapturesLoopEvents();
        const bool tracing = FrameTimeline::Tracing();
        auto* list = landingList(context, Joining::Label, 0u);
        std::shared_ptr<LandingList> alone;
        if (list == nullptr) {
            alone = LandingList::Make();
            list = alone.get();
        }
        for (std::size_t at = place; at < end; ++at) {
            const auto& item = waiting.At(at);
            const auto& operation = item.operation;
            storeOpcode = operation.opcode;
            if (captureEvents) captureLoopEvent("label store", operation, operation.address, operation.value, 's');
            const auto size = std::min<std::size_t>(static_cast<std::size_t>(operation.size), sizeof(operation.value));
            const auto bytes = std::as_bytes(std::span(&operation.value, 1u)).first(size);
            if (census || !list->UpdateOpenLabel(operation.address, bytes, operation.opcode)) {
                rowPendingBatch.emplace_back(operation.address, size);
                list->AddLabel(operation.address, bytes, operation.opcode);
            }
            rowLabelBatch.push_back({operation.address, operation.value, static_cast<std::uint32_t>(size)});
            if (size >= 4u) {
                recent[recentNext++ % recent.size()] = {operation.address, size, operation.value};
                if (tracing) FrameTimeline::Trace(FrameTimeline::Event::LabelRecorded, operation.address, operation.value);
            }
        }
        owesWake = true;
        owesSubmit = true;
        rowLabels += static_cast<std::uint32_t>(end - place);
        if (alone != nullptr) {
            flushRowLabels();
            Record::AfterLandings([alone = std::move(alone)] { alone->Land(TickClock::now()); });
            totals().labelsAtOnce.fetch_add(end - place, std::memory_order_relaxed);
        }
    } catch (const std::exception& error) {
        Record::RefuseUnrecorded("loop operation", 0, std::string("record loop threw: ") + error.what());
        totals().refused.fetch_add(1, std::memory_order_relaxed);
    }
}

inline void Runner::store(VulkanDevice& device, const Item& item) {
    if (item.operation.kind == OpKind::LabelStore && item.operation.rowLabel) {
        storeOpcode = item.operation.opcode;
        std::unique_lock<RecordMutexType> lock(RecordMutex(), std::defer_lock);
        if (!inRow) lock.lock();
        const auto& context = device.graphicsContextRef();
        if (Record::CapturesLoopEvents()) {
            captureLoopEvent("label store", item.operation, item.operation.address, item.operation.value, 's');
        }
        storeBytes(context, item.operation.address, std::as_bytes(std::span(&item.operation.value, 1u)).first(static_cast<std::size_t>(item.operation.size)));
        submitSoon(*context.recorder);
        return;
    }
    if (item.operation.kind == OpKind::SampleDump) {
        storeOpcode = item.operation.opcode;
        std::unique_lock<RecordMutexType> lock(RecordMutex(), std::defer_lock);
        if (!inRow) lock.lock();
        const auto& context = device.graphicsContextRef();
        if (inRow) ++rowSampleDumps;
        else totals().sampleDumps.fetch_add(1, std::memory_order_relaxed);
        const auto address = item.operation.address;
        if (const auto landing = Record::RecordSampleDump(context, *context.recorder, address, Pm4::SampleDumpBytes, item.sampleDumpBlocks, inRow)) {
            if (inRow) {
                const auto end = address + Pm4::SampleDumpBytes;
                if (!rowSampleRanges.empty() && address <= rowSampleRanges.back().second && rowSampleRanges.back().first <= end) {
                    if (address < rowSampleRanges.back().first) rowSampleRanges.back().first = address;
                    if (end > rowSampleRanges.back().second) rowSampleRanges.back().second = end;
                } else {
                    rowSampleRanges.emplace_back(address, end);
                }
            }
            auto* list = landingList(context, Joining::Samples);
            if (!list->TakesSamples(*landing)) {
                openList.reset();
                list = landingList(context, Joining::Samples);
            }
            list->AddSamples(address, *landing, item.sampleDumpBlocks);
            countersSerial = context.recorder->OpenBatchSerial();
            return;
        }
        totals().refused.fetch_add(1, std::memory_order_relaxed);
        Record::RefuseUnrecorded("loop sample dump", 0, "the occlusion counter dump was not recorded");
        return;
    }
    if (item.words.empty()) return;
    const auto opcode = (item.words[0] >> 8u) & 0xffu;
    storeOpcode = opcode;
    std::unique_lock<RecordMutexType> lock(RecordMutex(), std::defer_lock);
    if (!inRow) lock.lock();
    const auto& context = device.graphicsContextRef();
    const bool decodedLabel = (opcode == 0x37u || opcode == 0x49u) && item.operation.kind == OpKind::LabelStore;
    const auto stamp = (opcode == 0x37u || decodedLabel) ? std::nullopt : Pm4::DecodeTimestampWrite(item.words);
    if (stamp) {
        timestamp(device, *stamp);
        if (opcode == 0x40u) return;
    }
    if (opcode == 0x37u || opcode == 0x49u) {
        if (decodedLabel && item.operation.size <= sizeof(item.operation.value)) {
            if (item.operation.size != 0u) {
                if (Record::CapturesLoopEvents()) {
                    captureLoopEvent("label store", item.operation, item.operation.address, item.operation.value, 's');
                }
                storeBytes(context, item.operation.address, std::as_bytes(std::span(&item.operation.value, 1u)).first(static_cast<std::size_t>(item.operation.size)));
                submitSoon(*context.recorder);
            }
        } else if (const auto label = stamp ? std::nullopt : Pm4::DecodeLabelWrite(item.words)) {
            if (Record::CapturesLoopEvents()) {
                std::uint64_t value = 0;
                const auto bytes = label->Bytes();
                std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
                captureLoopEvent("label store", item.operation, label->address, value, 's');
            }
            storeBytes(context, label->address, label->Bytes());
            submitSoon(*context.recorder);
        }
        if (opcode == 0x49u && item.words.size() >= 8u && item.operation.function == 0u) {
            const auto select = (item.words[2] >> 24u) & 7u;
            if (select != 0u && select != 3u) {
                raise(context, item.words[7] & 0x0fffffffu);
                submitSoon(*context.recorder, true);
            }
        }
        return;
    }
    if (opcode == 0x83u) {
        const auto dump = Pm4::DecodeConstantRamDump(item.words);
        if (dump.words == 0u) return;
        totals().constantRamDumps.fetch_add(1, std::memory_order_relaxed);
        if (item.payload.size() != static_cast<std::size_t>(dump.words) * 4u) {
            totals().refused.fetch_add(1, std::memory_order_relaxed);
            Record::RefuseUnrecorded("loop constant RAM dump", 0, "the dump's constant RAM words were not resolved at decode");
            return;
        }
        storeBytes(context, dump.destination, item.payload, true, &lock);
        return;
    }
    if (opcode == 0x46u) {
        if (!Pm4::SampleDump(item.words)) return;
        if (inRow) ++rowSampleDumps;
        else totals().sampleDumps.fetch_add(1, std::memory_order_relaxed);
        const auto address = Pm4::SampleDumpAddress(item.words);
        if (const auto landing = Record::RecordSampleDump(context, *context.recorder, address, Pm4::SampleDumpBytes, item.sampleDumpBlocks, inRow)) {
            if (inRow) {
                const auto end = address + Pm4::SampleDumpBytes;
                if (!rowSampleRanges.empty() && address <= rowSampleRanges.back().second && rowSampleRanges.back().first <= end) {
                    if (address < rowSampleRanges.back().first) rowSampleRanges.back().first = address;
                    if (end > rowSampleRanges.back().second) rowSampleRanges.back().second = end;
                } else {
                    rowSampleRanges.emplace_back(address, end);
                }
            }
            auto* list = landingList(context, Joining::Samples);
            if (!list->TakesSamples(*landing)) {
                openList.reset();
                list = landingList(context, Joining::Samples);
            }
            list->AddSamples(address, *landing, item.sampleDumpBlocks);
            countersSerial = context.recorder->OpenBatchSerial();
            return;
        }
        totals().refused.fetch_add(1, std::memory_order_relaxed);
        Record::RefuseUnrecorded("loop sample dump", 0, "the occlusion counter dump was not recorded");
        return;
    }
    if (opcode == 0x50u && item.words.size() == 7u && (Pm4::DmaSource(item.words) == Pm4::DmaSelectGds || Pm4::DmaDestination(item.words) == Pm4::DmaSelectGds)) {
        static constexpr Record::GdsTransferHooks hooks{LabelsPending, notePendingLabel, dropPendingLabel};
        if (Record::TransferGds(context, *context.recorder, item.words, hooks)) {
            totals().runTimeStores.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    const bool gdsOnHost = Gds::Touches(item.words);
    if (gdsOnHost) Gds::ForHost(context, *context.recorder);
    const auto pieces = Pm4::DecodeStores(item.words);
    bool onCpu = pieces.empty() && opcode == 0x50u && item.words.size() == 7u && Pm4::DmaDestination(item.words) == Pm4::DmaSelectGds;
    if (onCpu) totals().runTimeStores.fetch_add(1, std::memory_order_relaxed);
    for (const auto& piece : pieces) {
        if (piece.value == Pm4::PacketStore::Value::Bytes) {
            storeBytes(context, piece.address, piece.data);
            continue;
        }
        if (piece.value == Pm4::PacketStore::Value::Pattern) {
            std::vector<std::byte> filled(static_cast<std::size_t>(piece.bytes));
            for (std::size_t at = 0; at < filled.size() && !piece.data.empty(); at += piece.data.size()) std::memcpy(filled.data() + at, piece.data.data(), std::min(piece.data.size(), filled.size() - at));
            storeBytes(context, piece.address, filled);
            continue;
        }
        const auto copy = memoryCopyOf(item.words);
        if (copy) {
            RouteMemory::WakeFor(copy->source, copy->bytes);
            RouteMemory::WakeFor(copy->destination, copy->bytes);
            totals().copies.fetch_add(1, std::memory_order_relaxed);
        } else {
            totals().runTimeStores.fetch_add(1, std::memory_order_relaxed);
            static const QueueState unwritten{};
            if (!gdsOnHost && pieces.size() == 1u) {
                if (const auto resolved = Pm4::ResolveStore(item.words, unwritten, std::numeric_limits<std::size_t>::max())) {
                    const auto bytes = resolved->Bytes();
                    if (!bytes.empty()) {
                        storeBytes(context, resolved->address, bytes);
                        totals().runTimeStoresInOrder.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                }
            }
        }
        onCpu = true;
    }
    lock.unlock();
    if (onCpu) landNow(device, item.words);
}

}

}
