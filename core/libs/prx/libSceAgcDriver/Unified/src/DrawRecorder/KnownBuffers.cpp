#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

thread_local std::uint64_t tracedKnownProgram = 0;
thread_local std::uint64_t tracedKnownSerial = 0;

bool marksHangs() {
    static const bool marking = std::getenv("APS5_RECODE_HANG_MARKS") != nullptr;
    return marking;
}

void noteKnownPath(const char* path, std::uint64_t address, std::uint64_t bytes) {
    if (!marksHangs()) return;
    if (tracedKnownProgram != 0u) {
        static std::atomic<std::uint32_t> lines{0};
        if (lines.fetch_add(1, std::memory_order_relaxed) < 1500u) {
            char words[96] = "";
            if (bytes != 0u && bytes <= 16u && GuestMemory::Accessible(reinterpret_cast<const std::byte*>(address), 16u, false)) {
                std::uint32_t value[4]{};
                std::memcpy(value, reinterpret_cast<const void*>(address), 16u);
                std::snprintf(words, sizeof(words), " words %08x %08x %08x %08x", value[0], value[1], value[2], value[3]);
            }
            std::fprintf(stderr, "[recode-draw-known] serial %llu program %016llx %s 0x%llx+0x%llx%s\n", static_cast<unsigned long long>(tracedKnownSerial), static_cast<unsigned long long>(tracedKnownProgram), path, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), words);
        }
    }
    if (!marksHangs() || knownPaths.size() > 200u) return;
    char text[64];
    std::snprintf(text, sizeof(text), " %s 0x%llx+0x%llx", path, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
    knownPaths += text;
}

constexpr std::uint64_t KnownReadableBytes = 32;

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("sse4.2")))
std::pair<std::uint64_t, std::uint64_t> digestKnownBytesCrc32(const void* data, std::size_t size) {
    const auto* ptr = static_cast<const std::byte*>(data);
    std::uint64_t h0 = 0x9e3779b97f4a7c15ull ^ size;
    std::uint64_t h1 = 0xbf58476d1ce4e5b9ull ^ (size * 0x94d049bb133111ebull);
    std::uint64_t h2 = 0x165667b19e3779f9ull;
    std::uint64_t h3 = 0x27d4eb2f165667c5ull;
    std::size_t offset = 0;
    while (offset + 32u <= size) {
        std::uint64_t w0 = 0;
        std::uint64_t w1 = 0;
        std::uint64_t w2 = 0;
        std::uint64_t w3 = 0;
        std::memcpy(&w0, ptr + offset, 8u);
        std::memcpy(&w1, ptr + offset + 8u, 8u);
        std::memcpy(&w2, ptr + offset + 16u, 8u);
        std::memcpy(&w3, ptr + offset + 24u, 8u);
        h0 = __builtin_ia32_crc32di(h0, w0);
        h1 = __builtin_ia32_crc32di(h1, w1);
        h2 = __builtin_ia32_crc32di(h2, w2);
        h3 = __builtin_ia32_crc32di(h3, w3);
        offset += 32u;
    }
    while (offset + 8u <= size) {
        std::uint64_t word = 0;
        std::memcpy(&word, ptr + offset, 8u);
        h0 = __builtin_ia32_crc32di(h0, word);
        h1 = __builtin_ia32_crc32di(h1, word ^ 0x517cc1b727220a95ull);
        offset += 8u;
    }
    if (offset < size) {
        std::uint64_t tail = 0;
        std::memcpy(&tail, ptr + offset, size - offset);
        h0 = __builtin_ia32_crc32di(h0, tail);
        h1 = __builtin_ia32_crc32di(h1, tail ^ 0x517cc1b727220a95ull);
    }
    return {h0 ^ (h2 << 16u) ^ (h2 >> 48u), h1 ^ (h3 << 16u) ^ (h3 >> 48u)};
}
#endif

std::pair<std::uint64_t, std::uint64_t> digestKnownBytes(const void* data, std::size_t size) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool hasCrc32 = __builtin_cpu_supports("sse4.2");
    if (hasCrc32) return digestKnownBytesCrc32(data, size);
#endif
    const auto* ptr = static_cast<const std::byte*>(data);
    std::uint64_t h0 = 0x9e3779b97f4a7c15ull ^ size;
    std::uint64_t h1 = 0xbf58476d1ce4e5b9ull ^ (size * 0x94d049bb133111ebull);
    std::size_t offset = 0;
    while (offset + 8u <= size) {
        std::uint64_t word = 0;
        std::memcpy(&word, ptr + offset, 8u);
        h0 = (h0 ^ word) * 0x9e3779b185ebca87ull;
        h0 ^= h0 >> 29u;
        h1 = (h1 ^ (word + 0x517cc1b727220a95ull)) * 0xc2b2ae3d27d4eb4full;
        h1 ^= h1 >> 31u;
        offset += 8u;
    }
    if (offset < size) {
        std::uint64_t tail = 0;
        std::memcpy(&tail, ptr + offset, size - offset);
        h0 = (h0 ^ tail) * 0x9e3779b185ebca87ull;
        h1 = (h1 ^ (tail + 0x517cc1b727220a95ull)) * 0xc2b2ae3d27d4eb4full;
    }
    h0 ^= h0 >> 33u;
    h0 *= 0xff51afd7ed558ccdull;
    h0 ^= h0 >> 33u;
    h1 ^= h1 >> 30u;
    h1 *= 0xbf58476d1ce4e5b9ull;
    h1 ^= h1 >> 27u;
    return {h0, h1};
}

constexpr std::uint64_t LargeKnownBytes = 16ull << 20u;

template<typename TPut>
inline void DrawRecorder::serveKnownBuffers(const Context& context, const Resolve::ResolvedStage& stage, std::uint64_t serial, std::uint64_t completed, TPut&& put, std::uint64_t skipMask) {
    if (stage.program.variant == nullptr) return;
    const auto& layout = stage.program.variant->info.bindings;
    if (layout.knownBufferCount == 0u) return;
    const bool splitTimers = splitTimersEnabled();
    const auto serveStart = splitTimers ? TickClock::now() : TickClock::time_point{};
    struct ServeTimer {
        std::uint64_t& out;
        TickClock::time_point start;
        bool active;
        ~ServeTimer() {
            if (active) out += elapsed(start);
        }
    } serveTimer{totals.knownSplit[1], serveStart, splitTimers};
    static const std::vector<ShaderRecompiler::DescriptorValue> none;
    const auto& known = stage.program.capture != nullptr ? stage.program.capture->snapshot.knownBuffers : none;
    const auto& infos = stage.program.variant->info.info.knownBuffers;
    const bool preferOwnedReads = RouteMemory::ServesOwned() && shaderHasBdaPagetable(stage.program.result);
    if (!knownWrites.empty() && knownWrites.front().serial <= completed) landKnownWrites(completed);
    const auto currentFrame = ResidencyService::Get().Frame();
    auto currentRemovals = ResidencyService::Get().Removals();
    const bool hasMemo = stage.knownBuffers.size() == layout.knownBufferCount;
    for (std::uint32_t index = 0; index < layout.knownBufferCount; ++index) {
        if (index < 64u && ((skipMask >> index) & 1u) != 0u) continue;
        const auto dword = layout.KnownBufferDword() + index * ShaderRecompiler::KnownBufferDwords;
        const auto write = [&](std::uint64_t device, std::uint64_t bytes, RecordPlans::KnownPath path) {
            if (planned.listing) planned.knownPaths.emplace_back(tapStage(stage) | index, path);
            put(dword, static_cast<std::uint32_t>(device));
            put(dword + 1u, static_cast<std::uint32_t>(device >> 32u));
            put(dword + 2u, static_cast<std::uint32_t>(std::min<std::uint64_t>(bytes, 0xffffffffu)));
        };
        const auto [address, bytes] = hasMemo ? std::pair<std::uint64_t, std::uint64_t>{stage.knownBuffers[index].address, stage.knownBuffers[index].bytes} : (index < known.size() ? Resolve::KnownBufferSpan(index < infos.size() ? infos[index] : ShaderRecompiler::KnownBuffer{}, known[index]) : std::pair<std::uint64_t, std::uint64_t>{0u, 0u});
        const bool isPointer = hasMemo ? stage.knownBuffers[index].pointer : (index < infos.size() && infos[index].Pointer());
        const bool isWritten = hasMemo ? stage.knownBuffers[index].written : (index < infos.size() && infos[index].written);
        if (isPointer) totals.knownPointers++;
        const auto zero = ringAddress != 0u ? ringAddress + RingBytes : 0u;
        if (address == 0u || bytes == 0u) {
            totals.knownSkipped++;
            if (Downgrades::Active()) {
                auto& noted = knownNullNotedCache[static_cast<std::size_t>(((stage.program.codeAddress * 11400714819323198485ull) ^ (static_cast<std::uint64_t>(index) * 14029467366897019727ull)) >> 55u) & (knownNullNotedCache.size() - 1u)];
                if (stage.program.codeAddress != 0u && noted.first == stage.program.codeAddress && noted.second == index) {
                    Downgrades::Note(stage.program.codeAddress, Downgrades::Kind::KnownNull, index, {});
                } else {
                    char detail[160] = "not captured";
                    if (index < known.size()) {
                        const auto& value = known[index];
                        std::snprintf(detail, sizeof(detail), "%s %u words, available mask %02x, words %08x %08x %08x %08x", isPointer ? "pointer" : "descriptor", value.dwordCount, static_cast<unsigned>(value.availableDwordMask), value.dwords[0], value.dwords[1], value.dwords[2], value.dwords[3]);
                    }
                    Downgrades::Note(stage.program.codeAddress, Downgrades::Kind::KnownNull, index, detail);
                    noted = {stage.program.codeAddress, index};
                }
            }
            write(isWritten ? 0u : zero, 0u, RecordPlans::KnownPath::Zero);
            continue;
        }
        if (isWritten && mirrorPart("writes")) {
            auto served = bytes;
            const auto [noteAddress, noteBytes] = index < known.size() && index < infos.size() ? Resolve::KnownWriteSpan(infos[index], known[index], address, bytes) : std::pair<std::uint64_t, std::uint64_t>{address, bytes};
            auto mapped = mirrorKnownWrite(address, bytes, serial, noteAddress, noteBytes);
            if (mapped == 0u) {
                const auto committed = GuestMemory::CommittedRanges(address, static_cast<std::size_t>(bytes));
                if (committed.size() == 1u && committed.front().first == address && committed.front().second > address && committed.front().second - address < bytes) {
                    served = committed.front().second - address;
                    mapped = mirrorKnownWrite(address, served, serial, noteAddress, noteBytes);
                }
            }
            noteKnownPath(mapped != 0u ? "write-mirror" : "write-refused", address, served);
            if (mapped != 0u) {
                totals.knownWritten++;
                if (served < bytes) noteKnown(stage, Downgrades::Kind::KnownPrefix, index, address, bytes, served);
            } else {
                totals.knownWriteLookups++;
                noteKnown(stage, Downgrades::Kind::KnownWriteRefused, index, address, bytes, 0u);
            }
            write(mapped, mapped != 0u ? served : 0u, mapped != 0u ? RecordPlans::KnownPath::WriteMirror : RecordPlans::KnownPath::Refused);
            continue;
        }
        if (isWritten) {
            noteKnownPath("write-refused", address, bytes);
            totals.knownWriteLookups++;
            noteKnown(stage, Downgrades::Kind::KnownWriteRefused, index, address, bytes, 0u);
            write(0u, 0u, RecordPlans::KnownPath::Refused);
            continue;
        }
        const auto fixedBytes = KnownReads::FixedBytes(infos, index);
        if (KnownReads::EndsInsideFixedReads(bytes, fixedBytes)) {
            totals.knownPadded++;
            if (const auto padded = paddedKnownBuffer(context, address, bytes, fixedBytes, serial, completed); padded != 0u) {
                noteKnownPath("padded", address, bytes);
                write(padded, bytes, RecordPlans::KnownPath::Copied);
                continue;
            }
            totals.knownTails++;
            const auto whole = ResidencyService::Get().TranslateMapped(address, fixedBytes);
            noteKnownPath(whole != 0u ? "tail" : "tail-refused", address, bytes);
            noteKnown(stage, Downgrades::Kind::KnownTail, index, address, bytes, whole != 0u ? bytes : 0u);
            write(whole != 0u ? whole : zero, whole != 0u ? bytes : 0u, whole != 0u ? RecordPlans::KnownPath::Mapped : RecordPlans::KnownPath::Refused);
            continue;
        }
        const bool preferOwned = preferOwnedReads && !isPointer;
        auto& pageState = MemoryCore::Get().Pages();
        const bool checkQuiet = preferOwned && bytes <= DrawInputs::KnownCopyLimitBytes;
        const bool quiet = checkQuiet ? pageState.QuietIn(address, bytes) : false;
        bool alreadyChecked = false;
        if (checkQuiet && !quiet) {
            auto& core = MemoryCore::Get();
            const auto busyFloor = core.BusyCheckFloor();
            const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> checkSpan{{{address, bytes}}};
            if (busyFloor != 0u && pageState.AlreadyCheckedIn(checkSpan, busyFloor, 262144u, true, false) && core.BusyCheckFloor() == busyFloor) {
                alreadyChecked = true;
            }
        }
        const bool cpuDirty = checkQuiet && !quiet && !alreadyChecked;
        if (cpuDirty) totals.knownDirtyCopies++;
        const int quietHint = checkQuiet ? (quiet ? 1 : 0) : -1;
        const int pendingHint = -1;
        bool copiedSawGpuWritten = false;
        const auto copyReadOnly = [&] {
            const auto copied = copyKnownBuffer(context, address, bytes, serial, completed, quietHint, &copiedSawGpuWritten, pendingHint);
            if (copied == 0u) return false;
            totals.knownCopied++;
            noteKnownPath("copied", address, bytes);
            write(copied, bytes, RecordPlans::KnownPath::Copied);
            return true;
        };
        if ((!preferOwned || cpuDirty) && copyReadOnly()) continue;
        if (!copiedSawGpuWritten && pageState.SleepingIn(address, bytes)) {
            RouteMemory::WakeFor(address, bytes);
            if (context.recorder != nullptr && !context.recorder->RenderPassOpen()) {
                std::vector<std::shared_ptr<void>> kept;
                static_cast<void>(RouteMemory::RecordUploads(context.recorder->Commands(), kept));
                for (auto& object : kept) context.recorder->Keep(std::move(object));
            }
        }
        if (bytes > DrawInputs::KnownCopyLimitBytes) {
            const auto& mappedEntry = mappedKnownCache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 51u) & (mappedKnownCache.size() - 1u)];
            if (mappedEntry.mapped != 0u && mappedEntry.gpuWritten && mappedEntry.address == address && mappedEntry.bytes == bytes && mappedEntry.removals == currentRemovals) {
                totals.knownMapped++;
                noteKnownPath("mapped", address, bytes);
                write(mappedEntry.mapped, bytes, RecordPlans::KnownPath::Mapped);
                continue;
            }
        }
        const bool large = bytes >= LargeKnownBytes;
        const auto removals = currentRemovals;
        if (large) {
            if (hasMemo && stage.knownBuffers[index].mapped != 0u && stage.knownBuffers[index].removals == removals) {
                totals.knownMapped++;
                noteKnownPath("mapped", address, bytes);
                write(stage.knownBuffers[index].mapped, bytes, RecordPlans::KnownPath::Mapped);
                continue;
            }
            if (const auto found = largeKnown.find(address); found != largeKnown.end() && found->second.bytes == bytes && found->second.removals == removals) {
                totals.knownMapped++;
                noteKnownPath("mapped", address, bytes);
                write(found->second.mapped, bytes, RecordPlans::KnownPath::Mapped);
                continue;
            }
        }
        const auto reach = std::max(bytes, KnownReadableBytes);
        const auto currentGpuWrittenEpoch = pageState.GpuWrittenEpoch();
        bool gpuWritten = copiedSawGpuWritten;
        const bool pendingOwned = !gpuWritten && bytes <= DrawInputs::KnownBufferLimitBytes &&
            (gpuPending(address, bytes) || (context.recorder != nullptr && context.recorder->PendingWriteOverlaps(address, static_cast<std::size_t>(bytes))));
        OwnedKnownEntry* ownedSlot = nullptr;
        if (!gpuWritten && !pendingOwned && bytes <= DrawInputs::KnownBufferLimitBytes) {
            ownedSlot = &ownedKnownCache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 51u) & (ownedKnownCache.size() - 1u)];
            if (ownedSlot->mapped != 0u && ownedSlot->address == address && ownedSlot->bytes == bytes && ownedSlot->removals == currentRemovals && ownedSlot->frame == currentFrame) {
                if (ownedSlot->gpuWrittenEpoch == currentGpuWrittenEpoch) {
                    totals.knownServed++;
                    noteKnownPath("owned", address, bytes);
                    write(ownedSlot->mapped, bytes, RecordPlans::KnownPath::Owned);
                    continue;
                }
                gpuWritten = pageState.GpuWrittenIn(address, reach);
                if (!gpuWritten) {
                    ownedSlot->gpuWrittenEpoch = currentGpuWrittenEpoch;
                    totals.knownServed++;
                    noteKnownPath("owned", address, bytes);
                    write(ownedSlot->mapped, bytes, RecordPlans::KnownPath::Owned);
                    continue;
                }
            } else {
                gpuWritten = pageState.GpuWrittenIn(address, reach);
            }
        }
        if (bytes <= DrawInputs::KnownBufferLimitBytes && !gpuWritten && !pendingOwned) {
            auto& ownedEntry = *ownedSlot;
            RouteMemory::OwnedSpan span;
            if (((reach != bytes && RouteMemory::ServeOwned(context, address, reach, &span)) || RouteMemory::ServeOwned(context, address, bytes, &span)) && span.address != 0u) {
                ownedEntry = {address, bytes, currentRemovals, currentFrame, span.address, currentGpuWrittenEpoch};
                totals.knownServed++;
                noteKnownPath("owned", address, bytes);
                write(span.address, bytes, RecordPlans::KnownPath::Owned);
                continue;
            }
        }
        if (preferOwned && copyReadOnly()) continue;
        std::uint64_t mapped = 0u;
        if (hasMemo && stage.knownBuffers[index].mapped != 0u && stage.knownBuffers[index].removals == currentRemovals) {
            mapped = stage.knownBuffers[index].mapped;
        } else {
            auto& mappedEntry = mappedKnownCache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 51u) & (mappedKnownCache.size() - 1u)];
            if (mappedEntry.mapped != 0u && mappedEntry.address == address && mappedEntry.bytes == bytes && mappedEntry.removals == currentRemovals) {
                mapped = mappedEntry.mapped;
            } else {
                mapped = ResidencyService::Get().TranslateMapped(address, reach);
                if (mapped == 0u && reach != bytes) mapped = ResidencyService::Get().TranslateMapped(address, bytes);
                if (mapped == 0u && bytes <= DrawInputs::KnownBufferLimitBytes) {
                    if (const auto pages = ResidencyService::Get().UnmappedPages(address, bytes); !pages.empty()) {
                        RouteMemory::ServeFaultPages(pages);
                        currentRemovals = ResidencyService::Get().Removals();
                        mapped = ResidencyService::Get().TranslateMapped(address, bytes);
                        if (mapped != 0u) totals.knownPaged++;
                    }
                }
                if (mapped != 0u) mappedEntry = {address, bytes, currentRemovals, mapped, gpuWritten};
            }
        }
        if (mapped != 0u) {
            const bool needsMirrorMerge = cpuDirty || (gpuWritten && !quiet && !alreadyChecked && (checkQuiet || !pageState.QuietIn(address, bytes)));
            if (needsMirrorMerge && pageState.NoGpuOwnedIn(address, bytes) && !gpuPending(address, bytes) && (context.recorder == nullptr || !context.recorder->PendingWriteOverlaps(address, static_cast<std::size_t>(bytes)))) {
                const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> dirtySpan{{{address, bytes}}};
                if (!pageState.NoDirtyIn(dirtySpan, KnownMergePageLimit) && RouteMemory::ConsumeIn(dirtySpan, nullptr, MemoryCore::Get().BusyCheckFloor()) != 0u && context.recorder != nullptr && !context.recorder->RenderPassOpen()) {
                    std::vector<std::shared_ptr<void>> kept;
                    static_cast<void>(RouteMemory::RecordUploads(context.recorder->Commands(), kept));
                    for (auto& object : kept) context.recorder->Keep(std::move(object));
                }
            }
            totals.knownMapped++;
            noteKnownPath("mapped", address, bytes);
            if (large) largeKnown[address] = {bytes, mapped, removals};
            write(mapped, bytes, RecordPlans::KnownPath::Mapped);
            continue;
        }
        if (const auto [device, length] = ResidencyService::Get().MappedPrefix(address, bytes); device != 0u && length >= fixedBytes) {
            totals.knownPrefixes++;
            noteKnown(stage, Downgrades::Kind::KnownPrefix, index, address, bytes, length);
            write(device, length, RecordPlans::KnownPath::Mapped);
            continue;
        }
        totals.knownRefused++;
        noteKnown(stage, Downgrades::Kind::KnownRefused, index, address, bytes, 0u);
        write(zero, 0u, RecordPlans::KnownPath::Refused);
    }
}

inline bool DrawRecorder::rangeReadableCached(std::uint64_t address, std::uint64_t bytes) {
    const auto allocGen = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto forget = GuestMemory::ForgetSerial();
    const std::size_t slot = static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 52u) & (readableRangeCache.size() - 1u);
    auto& entry = readableRangeCache[slot];
    if (entry.address == address && entry.bytes == bytes && entry.allocGen == allocGen && entry.forgetSerial == forget) return true;
    if (!GuestArena::GuestArenaContains_nid_postfix(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes))) return false;
    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes), false)) return false;
    entry = {address, bytes, allocGen, forget};
    return true;
}

inline std::optional<std::uint64_t> DrawRecorder::ringCopy(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed, bool skipPendingCheck, bool skipOwnedCheck, bool skipReadableCheck) {
    if (!skipReadableCheck && !rangeReadableCached(address, bytes)) return std::nullopt;
    if ((!skipOwnedCheck && !MemoryCore::Get().Pages().NoGpuOwnedIn(address, bytes)) || (!skipPendingCheck && gpuPending(address, bytes))) return std::nullopt;
    return ringWrite(std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(bytes)), serial, completed);
}

inline bool DrawRecorder::knownWriteNoted(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t allocations) const {
    const auto& entry = notedWriteCache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 51u) & (notedWriteCache.size() - 1u)];
    if (entry.address != address || entry.bytes != bytes) return false;
    return entry.gpuOnly ? entry.allocGen == allocations : entry.serial == serial && MemoryCore::Get().Pages().GpuOwnedQuiet(address, bytes);
}

inline std::uint64_t DrawRecorder::mirroredWrite(std::uint64_t address, std::uint64_t bytes, std::uint64_t removals) const {
    if (address == 0u || bytes == 0u || bytes > DrawInputs::KnownBufferLimitBytes || !mirrorPart("writes")) return 0u;
    const auto& spanEntry = mirrorSpanCache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 52u) & (mirrorSpanCache.size() - 1u)];
    if (spanEntry.mapped == 0u || spanEntry.address != address || spanEntry.bytes != bytes || spanEntry.removals != removals) return 0u;
    return spanEntry.mapped;
}

inline void DrawRecorder::countSkippedWrite(std::uint64_t bytes) {
    totals.knownWriteNotesSkipped++;
    totals.mirrorWriteBytes += bytes;
    totals.knownWritten++;
}

template <typename TPut>
inline DrawRecorder::KnownEmit DrawRecorder::replayKnownBuffers(const Context& context, const Resolve::ResolvedStage& stage, std::uint64_t serial, std::uint64_t completed, TPut&& put, std::uint64_t& replayedMask) {
    replayedMask = 0u;
    if (stage.program.variant == nullptr) return KnownEmit::Replayed;
    const auto& layout = stage.program.variant->info.bindings;
    if (planned.plan == nullptr || stage.knownBuffers.size() != layout.knownBufferCount) return KnownEmit::Failed;
    const auto& infos = stage.program.variant->info.info.knownBuffers;
    const auto base = tapStage(stage);
    std::array<RecordPlans::KnownPath, 32> learnedPaths{};
    bool anyDerived = false;
    for (std::uint32_t index = 0; index < layout.knownBufferCount; ++index) {
        const auto path = RecordPlans::LearnedKnownPath(*planned.plan, base | index);
        if (!path.has_value()) return KnownEmit::Failed;
        if (index < learnedPaths.size()) learnedPaths[index] = *path;
    }
    if (!knownWrites.empty() && knownWrites.front().serial <= completed) landKnownWrites(completed);
    auto& core = MemoryCore::Get();
    auto& pages = core.Pages();
    const auto zero = ringAddress != 0u ? ringAddress + RingBytes : 0u;
    const auto currentRemovals = ResidencyService::Get().Removals();
    const auto currentFrame = ResidencyService::Get().Frame();
    const auto currentGpuWrittenEpoch = pages.GpuWrittenEpoch();
    const auto currentAllocGen = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto markReplayed = [&](std::uint32_t index) {
        if (index < 64u) replayedMask |= std::uint64_t{1} << index;
    };
    for (std::uint32_t index = 0; index < layout.knownBufferCount; ++index) {
        const auto path = index < learnedPaths.size() ? learnedPaths[index] : *RecordPlans::LearnedKnownPath(*planned.plan, base | index);
        if (path != RecordPlans::KnownPath::Zero && path != RecordPlans::KnownPath::Copied && path != RecordPlans::KnownPath::Mapped && path != RecordPlans::KnownPath::Owned && path != RecordPlans::KnownPath::WriteMirror) return KnownEmit::Derive;
        const auto& span = stage.knownBuffers[index];
        const auto dword = layout.KnownBufferDword() + index * ShaderRecompiler::KnownBufferDwords;
        if (KnownReads::EndsInsideFixedReads(span.bytes, KnownReads::FixedBytes(infos, index))) return KnownEmit::Derive;
        if (path == RecordPlans::KnownPath::WriteMirror) {
            const auto mapped = span.written ? mirroredWrite(span.address, span.bytes, currentRemovals) : 0u;
            if (mapped == 0u || !knownWriteNoted(span.address, span.bytes, serial, currentAllocGen)) return KnownEmit::Derive;
            countSkippedWrite(span.bytes);
            put(dword, static_cast<std::uint32_t>(mapped));
            put(dword + 1u, static_cast<std::uint32_t>(mapped >> 32u));
            put(dword + 2u, static_cast<std::uint32_t>(std::min<std::uint64_t>(span.bytes, 0xffffffffu)));
            markReplayed(index);
            continue;
        }
        if (path == RecordPlans::KnownPath::Mapped) {
            if (span.address == 0u || span.bytes <= DrawInputs::KnownCopyLimitBytes || span.written) return KnownEmit::Derive;
            if (pages.NoGpuOwnedIn(span.address, span.bytes) && !pages.QuietIn(span.address, span.bytes)) return KnownEmit::Derive;
            std::uint64_t mapped = 0u;
            if (span.mapped != 0u && span.removals == currentRemovals) {
                mapped = span.mapped;
            } else {
                const auto& mappedEntry = mappedKnownCache[static_cast<std::size_t>(((span.address * 11400714819323198485ull) ^ (span.bytes * 14029467366897019727ull)) >> 51u) & (mappedKnownCache.size() - 1u)];
                if (mappedEntry.mapped != 0u && mappedEntry.address == span.address && mappedEntry.bytes == span.bytes && mappedEntry.removals == currentRemovals) {
                    mapped = mappedEntry.mapped;
                }
            }
            if (mapped == 0u) return KnownEmit::Derive;
            put(dword, static_cast<std::uint32_t>(mapped));
            put(dword + 1u, static_cast<std::uint32_t>(mapped >> 32u));
            put(dword + 2u, static_cast<std::uint32_t>(std::min<std::uint64_t>(span.bytes, 0xffffffffu)));
            markReplayed(index);
            continue;
        }
        if (path == RecordPlans::KnownPath::Owned) {
            if (span.address == 0u || span.bytes == 0u || span.written || span.pointer || span.bytes > DrawInputs::KnownBufferLimitBytes) return KnownEmit::Derive;
            if (gpuPending(span.address, span.bytes) || (context.recorder != nullptr && context.recorder->PendingWriteOverlaps(span.address, static_cast<std::size_t>(span.bytes)))) return KnownEmit::Derive;
            auto& ownedEntry = ownedKnownCache[static_cast<std::size_t>(((span.address * 11400714819323198485ull) ^ (span.bytes * 14029467366897019727ull)) >> 51u) & (ownedKnownCache.size() - 1u)];
            if (ownedEntry.mapped == 0u || ownedEntry.address != span.address || ownedEntry.bytes != span.bytes || ownedEntry.removals != currentRemovals || ownedEntry.frame != currentFrame) return KnownEmit::Derive;
            if (span.bytes <= DrawInputs::KnownCopyLimitBytes && !pages.QuietIn(span.address, span.bytes)) {
                auto& core = MemoryCore::Get();
                const auto busyFloor = core.BusyCheckFloor();
                const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> checkSpan{{{span.address, span.bytes}}};
                if (busyFloor == 0u || !pages.AlreadyCheckedIn(checkSpan, busyFloor, 262144u, true, false) || core.BusyCheckFloor() != busyFloor) return KnownEmit::Derive;
            }
            if (ownedEntry.gpuWrittenEpoch != currentGpuWrittenEpoch) {
                if (pages.GpuWrittenIn(span.address, std::max(span.bytes, KnownReadableBytes))) return KnownEmit::Derive;
                ownedEntry.gpuWrittenEpoch = currentGpuWrittenEpoch;
            }
            put(dword, static_cast<std::uint32_t>(ownedEntry.mapped));
            put(dword + 1u, static_cast<std::uint32_t>(ownedEntry.mapped >> 32u));
            put(dword + 2u, static_cast<std::uint32_t>(std::min<std::uint64_t>(span.bytes, 0xffffffffu)));
            markReplayed(index);
            continue;
        }
        RecordPlans::KnownNow now;
        now.address = span.address;
        now.bytes = span.bytes;
        now.written = span.written;
        now.copyLimit = DrawInputs::KnownCopyLimitBytes;
        if (span.address != 0u && span.bytes != 0u && !span.written) {
            now.noGpuOwned = pages.NoGpuOwnedIn(span.address, span.bytes);
            now.gpuPending = gpuPending(span.address, span.bytes) || (context.recorder != nullptr && context.recorder->PendingWriteOverlaps(span.address, static_cast<std::size_t>(span.bytes)));
        }
        const auto replay = RecordPlans::ReplayKnown(path, now);
        std::uint64_t device = 0;
        std::uint64_t bytes = 0;
        if (replay == RecordPlans::KnownReplay::Zero) {
            device = span.written ? 0u : zero;
        } else if (replay == RecordPlans::KnownReplay::Copy) {
            device = copyKnownBuffer(context, span.address, span.bytes, serial, completed, -1, nullptr, now.gpuPending ? 1 : 0, now.noGpuOwned);
            if (device == 0u) return KnownEmit::Failed;
            bytes = span.bytes;
        } else {
            return KnownEmit::Failed;
        }
        put(dword, static_cast<std::uint32_t>(device));
        put(dword + 1u, static_cast<std::uint32_t>(device >> 32u));
        put(dword + 2u, static_cast<std::uint32_t>(std::min<std::uint64_t>(bytes, 0xffffffffu)));
        markReplayed(index);
    }
    static_cast<void>(anyDerived);
    return KnownEmit::Replayed;
}

template <typename TPut>
inline void DrawRecorder::serveOrReplayKnown(const Context& context, const Resolve::ResolvedStage& stage, std::uint64_t serial, std::uint64_t completed, TPut&& put) {
    std::uint64_t replayedMask = 0u;
    if (planned.emitting) {
        const auto replayed = replayKnownBuffers(context, stage, serial, completed, put, replayedMask);
        if (replayed == KnownEmit::Replayed) return;
        if (replayed == KnownEmit::Derive) emitDerived(RecordPlans::Piece::Known);
        else emitFallback(RecordPlans::EmitMiss::KnownPath);
    }
    serveKnownBuffers(context, stage, serial, completed, put, (planned.listing || planned.tapping) ? 0u : replayedMask);
}

inline std::uint64_t DrawRecorder::paddedKnownBuffer(const Context& context, std::uint64_t address, std::uint64_t bytes, std::uint64_t fixedBytes, std::uint64_t serial, std::uint64_t completed) {
    if (runNotes.Pending() && runNotes.Touches(address, bytes)) flushRunNotes(RecordPlans::Flush::Reader);
    auto& pages = MemoryCore::Get().Pages();
    if (ringAddress == 0u || gpuPending(address, bytes) || (context.recorder != nullptr && context.recorder->PendingWriteOverlaps(address, static_cast<std::size_t>(bytes)))) return 0u;
    if (!rangeReadableCached(address, bytes) || !pages.NoGpuOwnedIn(address, bytes) || pages.GpuWrittenIn(address, bytes)) return 0u;
    KnownReads::Block block;
    const auto padded = KnownReads::ZeroPadded(std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(bytes)), fixedBytes, block);
    const auto offset = ringWrite(padded, serial, completed);
    if (!offset.has_value()) return 0u;
    return ringAddress + *offset;
}

inline std::uint64_t DrawRecorder::copyKnownBuffer(const Context& context, std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed, int quietHint, bool* outGpuWritten, int pendingHint, bool knownNotOwned) {
    if (runNotes.Pending() && runNotes.Touches(address, bytes)) flushRunNotes(RecordPlans::Flush::Reader);
    if (ringAddress == 0u || bytes > DrawInputs::KnownCopyLimitBytes) return 0u;
    const auto copyStart = TickClock::time_point{};
    struct CopyTimer {
        std::uint64_t& out;
        TickClock::time_point start;
        bool active;
        ~CopyTimer() { if (active) out += elapsed(start); }
    } copyTimer{totals.knownSplit[2], copyStart, false};
    auto& pages = MemoryCore::Get().Pages();
    const bool pending = (pendingHint >= 0 ? (pendingHint != 0) : gpuPending(address, bytes)) ||
        (context.recorder != nullptr && context.recorder->PendingWriteOverlaps(address, static_cast<std::size_t>(bytes)));
    const auto currentGpuWrittenEpoch = pages.GpuWrittenEpoch();
    const std::size_t cacheSlot = static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 51u) & (copiedKnownCache.size() - 1u);
    const auto& events = Events::Shared();
    const auto latestShared = events.Serial();
    const auto currentShared = events.SettledSerial();
    const bool isQuiet = !pending && (quietHint >= 0 ? (quietHint != 0) : pages.QuietIn(address, bytes));
    const auto cacheGpuClean = [&](CopiedKnownEntry& cached) -> bool {
        if (cached.gpuWrittenEpoch == currentGpuWrittenEpoch) return true;
        if (pages.GpuWrittenIn(address, bytes)) {
            if (outGpuWritten != nullptr) *outGpuWritten = true;
            totals.knownGpuWritten++;
            return false;
        }
        cached.gpuWrittenEpoch = currentGpuWrittenEpoch;
        return true;
    };
    if (!pending && isQuiet) {
        auto& cached = copiedKnownCache[cacheSlot];
        if (cached.serial == serial && cached.address == address && cached.bytes == bytes && cached.deviceAddress != 0u &&
            (cached.sharedStamp == latestShared || (cached.sharedStamp != 0u && !events.ChangedSince(address, bytes, cached.sharedStamp)))) {
            if (!cacheGpuClean(cached)) return 0u;
            cached.sharedStamp = currentShared;
            return cached.deviceAddress;
        }
    }
    std::pair<std::uint64_t, std::uint64_t> dirtyDigest{};
    bool hasDirtyDigest = false;
    bool checkedReadable = false;
    bool checkedNotOwned = knownNotOwned;
    if (!pending && !isQuiet && bytes <= 4096u) {
        auto& cached = copiedKnownCache[cacheSlot];
        if (cached.serial == serial && cached.address == address && cached.bytes == bytes && cached.deviceAddress != 0u && cached.hasDigest &&
            rangeReadableCached(address, bytes) && (checkedReadable = true) && (checkedNotOwned || (pages.NoGpuOwnedIn(address, bytes) && (checkedNotOwned = true)))) {
            if (!cacheGpuClean(cached)) return 0u;
            dirtyDigest = digestKnownBytes(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes));
            hasDirtyDigest = true;
            if (dirtyDigest.first == cached.digestLo && dirtyDigest.second == cached.digestHi) {
                return cached.deviceAddress;
            }
        }
    }
    const bool gpuWrittenPage = pages.GpuWrittenIn(address, bytes);
    if (gpuWrittenPage) {
        if (outGpuWritten != nullptr) *outGpuWritten = true;
        totals.knownGpuWritten++;
        return 0u;
    }
    if (pending) {
        totals.knownGpuWritten++;
        return 0u;
    }
    const auto offset = pending ? ringCopyOverPending(address, bytes, serial, completed) : ringCopy(address, bytes, serial, completed, true, isQuiet || checkedNotOwned, checkedReadable);
    if (!offset.has_value()) {
        return 0u;
    }
    if (pending) {
        if (!overlayPendingWrites(context, address, bytes, *offset)) {
            totals.knownGpuWritten++;
            return 0u;
        }
        totals.knownPendingOverlays++;
    } else if (isQuiet) {
        copiedKnownCache[cacheSlot] = {serial, currentShared, address, bytes, ringAddress + *offset, 0u, 0u, currentGpuWrittenEpoch, false};
    } else if (bytes <= 4096u) {
        if (!hasDirtyDigest) dirtyDigest = digestKnownBytes(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes));
        hasDirtyDigest = true;
        copiedKnownCache[cacheSlot] = {serial, 0u, address, bytes, ringAddress + *offset, dirtyDigest.first, dirtyDigest.second, currentGpuWrittenEpoch, true};
    }
    return ringAddress + *offset;
}

inline std::optional<std::uint64_t> DrawRecorder::ringCopyOverPending(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed) {
    if (!GuestArena::GuestArenaContains_nid_postfix(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes))) return std::nullopt;
    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes), false)) return std::nullopt;
    if (!MemoryCore::Get().Pages().GpuOwnedIn(address, bytes).empty()) return std::nullopt;
    return ringWrite(std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(bytes)), serial, completed);
}

inline bool DrawRecorder::overlayPendingWrites(const Context& context, std::uint64_t address, std::uint64_t bytes, std::uint64_t ringOffset) {
    const auto pieces = MemoryCore::Get().Written().In(address, bytes);
    if (pieces.empty()) return true;
    std::vector<std::pair<VkBuffer, VkBufferCopy>> copies;
    copies.reserve(pieces.size());
    for (const auto& piece : pieces) {
        const auto source = mirrorInput(piece.begin, piece.end - piece.begin);
        if (!source) return false;
        copies.emplace_back(source->buffer, VkBufferCopy{source->offset, ringOffset + (piece.begin - address), piece.end - piece.begin});
    }
    const auto commands = context.recorder->Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    const auto copyFn = cmdCopyBufferFn != nullptr ? cmdCopyBufferFn : context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    for (const auto& [buffer, region] : copies) copyFn(commands, buffer, ring->Handle(), 1, &region);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT);
    totals.knownPendingPieces += copies.size();
    return true;
}

inline std::optional<DrawInput> DrawRecorder::copiedInput(std::vector<CopiedSpan>& done, std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed) {
    for (const auto& copy : done) {
        if (copy.address <= address && address + bytes <= copy.address + copy.bytes) return DrawInput{ring->Handle(), copy.offset + (address - copy.address)};
    }
    const auto offset = ringCopy(address, bytes, serial, completed);
    if (!offset.has_value()) return std::nullopt;
    done.push_back({address, bytes, *offset});
    return DrawInput{ring->Handle(), *offset};
}

inline void DrawRecorder::servePushKnownBuffers(const Context& context, const Resolve::ResolvedStage& stage, std::span<std::byte> block, std::uint64_t serial, std::uint64_t completed) {
    if (stage.program.variant == nullptr || !stage.program.variant->info.bindings.UsesPushData()) return;
    serveOrReplayKnown(context, stage, serial, completed, [&](std::uint32_t dword, std::uint32_t value) {
        const auto offset = static_cast<std::size_t>(dword) * sizeof(std::uint32_t);
        if (offset + sizeof(value) <= block.size()) std::memcpy(block.data() + offset, &value, sizeof(value));
    });
}

inline std::optional<std::uint32_t> DrawRecorder::placeWords(std::span<const std::byte> bytes, std::uint64_t serial, std::uint64_t completed) {
    WordsRingCacheEntry* ringSlot = nullptr;
    std::uint64_t ringHash = 0;
    if (bytes.size() <= 512u) {
        ringHash = static_cast<std::uint64_t>(bytes.size()) * 11400714819323198485ull;
        std::size_t idx = 0;
        while (idx + 8u <= bytes.size()) {
            std::uint64_t word = 0;
            std::memcpy(&word, bytes.data() + idx, sizeof(word));
            ringHash = (ringHash ^ word) * 14029467366897019727ull;
            idx += 8u;
        }
        while (idx < bytes.size()) {
            ringHash = (ringHash ^ static_cast<std::uint64_t>(bytes[idx])) * 1099511628211ull;
            ++idx;
        }
        ringSlot = &wordsRingCache[(ringHash ^ (ringHash >> 16u)) & (wordsRingCache.size() - 1u)];
        if (ringSlot->serial == serial && ringSlot->hash == ringHash && ringSlot->size == bytes.size() && std::memcmp(ringSlot->data.data(), bytes.data(), bytes.size()) == 0) {
            return ringSlot->offset;
        }
    }
    const auto offset = ringWrite(bytes, serial, completed);
    if (!offset.has_value()) return std::nullopt;
    const auto placed = static_cast<std::uint32_t>(*offset);
    if (ringSlot != nullptr) {
        ringSlot->serial = serial;
        ringSlot->hash = ringHash;
        ringSlot->offset = placed;
        ringSlot->size = static_cast<std::uint32_t>(bytes.size());
        std::memcpy(ringSlot->data.data(), bytes.data(), bytes.size());
    }
    return placed;
}

inline bool DrawRecorder::writeWordsToRing(const Context& context, std::span<const Resolve::ResolvedStage> stages, const Bindings::Binding& binding, std::uint64_t serial, std::uint64_t completed, std::uint32_t& outOffset, std::string& reason) {
    const auto& stage = stages[binding.stage];
    const auto words = DrawInputs::WordsOf(stageWords(binding.stage, stage), stage.program, binding.index);
    const bool shaderData = DrawInputs::ShaderDataBinding(stage, binding.index) && stage.program.variant != nullptr;
    const auto dataBytes = shaderData ? static_cast<std::size_t>(stage.program.variant->info.bindings.ShaderDataDwords()) * sizeof(std::uint32_t) : 0u;
    auto& bytes = writeSetBytes;
    const auto totalBytes = std::max<std::size_t>({words.size_bytes(), dataBytes, 16u});
    bytes.resize(totalBytes);
    if (!words.empty()) std::memcpy(bytes.data(), words.data(), words.size_bytes());
    if (totalBytes > words.size_bytes()) std::memset(bytes.data() + words.size_bytes(), 0, totalBytes - words.size_bytes());
    if (shaderData) {
        serveOrReplayKnown(context, stage, serial, completed, [&](std::uint32_t dword, std::uint32_t value) {
            const auto offset = static_cast<std::size_t>(dword) * sizeof(std::uint32_t);
            if (offset + sizeof(value) <= bytes.size()) std::memcpy(bytes.data() + offset, &value, sizeof(value));
        });
    }
    const auto placed = placeWords(bytes, serial, completed);
    if (!placed.has_value()) {
        reason = "ring full";
        return false;
    }
    outOffset = *placed;
    return true;
}

}

}
