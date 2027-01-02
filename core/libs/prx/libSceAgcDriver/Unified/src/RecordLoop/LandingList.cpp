#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Runner.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

void reportLanding(const char* what, std::uint64_t address, const char* why) {
    static std::atomic<std::uint32_t> reported{0};
    if (reported.fetch_add(1, std::memory_order_relaxed) < 32u) std::fprintf(stderr, "[recode-landings] %s at 0x%llx failed: %s\n", what, static_cast<unsigned long long>(address), why);
}

inline std::shared_ptr<LandingList> LandingList::Make() {
    std::unique_ptr<LandingList> taken;
    {
        auto& held = spare();
        std::lock_guard lock(held.mutex);
        if (!held.lists.empty()) {
            taken = std::move(held.lists.back());
            held.lists.pop_back();
        }
    }
    if (taken == nullptr) taken = std::make_unique<LandingList>();
    return {taken.release(), &giveBack};
}

inline void LandingList::giveBack(LandingList* list) {
    std::unique_ptr<LandingList> returned(list);
    returned->Clear();
    if (returned->entries.capacity() > Spare::KeptEntries) return;
    auto& held = spare();
    std::lock_guard lock(held.mutex);
    if (held.lists.size() < Spare::Most) held.lists.push_back(std::move(returned));
}

inline void LandingList::Clear() {
    for (auto& stamp : stamps) finishStamp(stamp, std::nullopt);
    entries.clear();
    payload.clear();
    stamps.clear();
    raised.clear();
    results = nullptr;
    labels = false;
    invalidateOpenLabels();
    dropSamples();
}

inline void LandingList::invalidateOpenLabels() {
    if (++openLabelGeneration == 0u) {
        openLabels.fill({});
        openLabelGeneration = 1u;
    }
}

inline void LandingList::trackOpenLabel(std::uint64_t address, std::size_t size, std::size_t entryIndex) {
    if (entryIndex > std::numeric_limits<std::uint32_t>::max()) {
        invalidateOpenLabels();
        return;
    }
    if (size == 4u && (address & 3u) == 0u) {
        const auto slot = static_cast<std::size_t>((address >> 2u) & (OpenLabelSlots - 1u));
        openLabels[slot] = {address, static_cast<std::uint32_t>(entryIndex), openLabelGeneration};
        return;
    }
    if (size == 8u && (address & 7u) == 0u) {
        const auto key = address | 1u;
        const auto first = static_cast<std::size_t>((address >> 2u) & (OpenLabelSlots - 1u));
        const auto second = (first + 1u) & (OpenLabelSlots - 1u);
        const OpenLabelSlot tracked{key, static_cast<std::uint32_t>(entryIndex), openLabelGeneration};
        openLabels[first] = tracked;
        openLabels[second] = tracked;
        return;
    }
    invalidateOpenLabels();
}

inline void LandingList::dropSamples() {
    if (samples == nullptr) return;
    samples->landed.fetch_add(std::exchange(dumps, 0u), std::memory_order_acq_rel);
    samples.reset();
    Record::NoteLandingsDone();
}

inline void LandingList::AddLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode) {
    std::uint64_t value = 0;
    if (!bytes.empty()) std::memcpy(&value, bytes.data(), bytes.size());
    const auto index = entries.size();
    entries.push_back({address, value, static_cast<std::uint32_t>(bytes.size()), 0u, static_cast<std::uint8_t>(opcode), Kind::Label});
    trackOpenLabel(address, bytes.size(), index);
}

inline bool LandingList::UpdateOpenLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode) {
    if (entries.empty()) return false;
    std::size_t entryIndex = 0;
    bool matched = false;
    if (bytes.size() == 4u && (address & 3u) == 0u) {
        const auto slot = static_cast<std::size_t>((address >> 2u) & (OpenLabelSlots - 1u));
        const auto& held = openLabels[slot];
        if (held.generation == openLabelGeneration && held.key == address) {
            entryIndex = held.entry;
            matched = true;
        }
    } else if (bytes.size() == 8u && (address & 7u) == 0u) {
        const auto key = address | 1u;
        const auto first = static_cast<std::size_t>((address >> 2u) & (OpenLabelSlots - 1u));
        const auto second = (first + 1u) & (OpenLabelSlots - 1u);
        const auto& heldFirst = openLabels[first];
        const auto& heldSecond = openLabels[second];
        if (heldFirst.generation == openLabelGeneration && heldSecond.generation == openLabelGeneration && heldFirst.key == key && heldSecond.key == key && heldFirst.entry == heldSecond.entry) {
            entryIndex = heldFirst.entry;
            matched = true;
        }
    } else {
        const auto& back = entries.back();
        if (back.kind == Kind::Label && back.address == address && back.length == bytes.size()) {
            entryIndex = entries.size() - 1u;
            matched = true;
        }
    }
    if (!matched) return false;
    auto& previous = entries[entryIndex];
    if (previous.kind != Kind::Label || previous.address != address || previous.length != bytes.size()) return false;
    std::uint64_t value = 0;
    if (!bytes.empty()) std::memcpy(&value, bytes.data(), bytes.size());
    if (entryIndex + 1u == entries.size()) {
        previous.value = value;
        previous.opcode = static_cast<std::uint8_t>(opcode);
        return true;
    }
    previous.kind = Kind::Gone;
    const auto replacement = entries.size();
    entries.push_back({address, value, static_cast<std::uint32_t>(bytes.size()), 0u, static_cast<std::uint8_t>(opcode), Kind::Label});
    trackOpenLabel(address, bytes.size(), replacement);
    return true;
}

inline void LandingList::AddBytes(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode) {
    invalidateOpenLabels();
    entries.push_back({address, payload.size(), static_cast<std::uint32_t>(bytes.size()), 0u, static_cast<std::uint8_t>(opcode), Kind::Bytes});
    payload.insert(payload.end(), bytes.begin(), bytes.end());
}

inline void LandingList::AddSamples(std::uint64_t address, const Record::SampleLanding& landing, std::uint32_t blocks) {
    invalidateOpenLabels();
    if (samples == nullptr) {
        samples = landing.slots;
        Record::NoteLandingsAwaited();
    }
    ++dumps;
    entries.push_back({address, landing.offset, static_cast<std::uint32_t>(Pm4::SampleDumpBytes), static_cast<std::uint16_t>(blocks), 0u, Kind::Samples});
}

inline void LandingList::AddStamp(const Graphics::Context& context, std::uint64_t address, std::uint32_t bytes, std::uint32_t opcode, Stamp stamp) {
    invalidateOpenLabels();
    if (results == nullptr) {
        device = context.device;
        results = context.Function<PFN_vkGetQueryPoolResults>("vkGetQueryPoolResults");
    }
    stamp.entry = entries.size();
    entries.push_back({address, 0u, bytes, 0u, static_cast<std::uint8_t>(opcode), Kind::Stamp});
    stamps.push_back(stamp);
}

inline bool LandingList::AddInterrupt(std::uint32_t queue, std::uint32_t interrupt) {
    invalidateOpenLabels();
    const Raised now{interrupt, entries.size(), TickClock::now()};
    entries.push_back({queue, interrupt, 0u, 0u, 0u, Kind::Interrupt});
    const auto same = std::ranges::find(raised, interrupt, &Raised::interrupt);
    if (same == raised.end()) {
        raised.push_back(now);
        return false;
    }
    entries[same->entry].kind = Kind::Gone;
    *same = now;
    return true;
}

inline void LandingList::ReadStamps() {
    if (stamps.empty()) return;
    try {
        std::vector<std::uint64_t> ticks;
        for (std::size_t at = 0; at < stamps.size();) {
            const auto first = stamps[at];
            auto end = at + 1u;
            while (end < stamps.size() && stamps[end].pool == first.pool && stamps[end].query == first.query + (end - at)) ++end;
            ticks.resize(end - at);
            Graphics::Check(results(device, first.pool, first.query, static_cast<std::uint32_t>(ticks.size()), ticks.size() * sizeof(std::uint64_t), ticks.data(), sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT), "vkGetQueryPoolResults timestamps");
            for (; at < end; ++at) {
                entries[stamps[at].entry].value = Graphics::GpuClock::ToGuest(stamps[at].clock, ticks[stamps[at].query - first.query]);
                stamps[at].read = true;
            }
        }
    } catch (const std::exception& error) {
        reportLanding("reading the GPU clock stamps of a batch", entries[stamps.front().entry].address, error.what());
    }
}

inline std::span<const std::byte> LandingList::bytesOf(const Entry& entry) const {
    if (entry.kind == Kind::Bytes) return std::span<const std::byte>(payload).subspan(static_cast<std::size_t>(entry.value), entry.length);
    return std::as_bytes(std::span(&entry.value, 1u)).first(entry.length);
}

inline void LandingList::put(const Entry& entry) {
    if (entry.kind == Kind::Bytes) {
        joined.Put(entry.address, bytesOf(entry));
        return;
    }
    const auto dump = std::span<const std::byte>(samples->buffer->Bytes()).subspan(static_cast<std::size_t>(entry.value), entry.length);
    for (std::uint32_t blocks = entry.blocks; blocks != 0u; blocks &= blocks - 1u) {
        const auto at = static_cast<std::size_t>(std::countr_zero(blocks)) * Pm4::SampleDumpStride;
        joined.Put(entry.address + at, dump.subspan(at, Pm4::SampleDumpBlockBytes));
    }
}

inline void LandingList::addPiece(std::uint64_t address, std::span<const std::byte> bytes, bool asStore) {
    pieces.push_back({address, gathered.size(), bytes.size(), asStore});
    gathered.insert(gathered.end(), bytes.begin(), bytes.end());
}

inline std::size_t LandingList::joinData(std::size_t from) {
    joined.Begin(entries[from].address);
    auto end = from;
    bool stored = false;
    for (; end < entries.size() && entries[end].IsData() && joined.Takes(entries[end].address, entries[end].length); ++end) {
        put(entries[end]);
        stored = stored || entries[end].kind == Kind::Bytes;
    }
    if (end == from) {
        addPiece(entries[from].address, bytesOf(entries[from]), true);
        return from + 1u;
    }
    joined.ForEachRun([&](std::uint64_t address, std::span<const std::byte> bytes) { addPiece(address, bytes, stored); });
    return end;
}

inline std::byte* LandingList::viewOf(std::uint64_t page) {
    const auto holds = [&](const auto& lease) { return lease != nullptr && page >= lease->address && page + WindowPage <= lease->address + lease->bytes; };
    if (leases.empty() || !holds(leases.back())) {
        auto lease = GuestAllocations::GuestAllocationsLookup_nid_postfix(static_cast<std::uintptr_t>(page), false);
        if (!holds(lease)) return nullptr;
        leases.push_back(std::move(lease));
    }
    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(page)), WindowPage, true)) return nullptr;
    auto* const view = GuestMemory::OwnStoreTarget(page, WindowPage);
    return view == reinterpret_cast<void*>(page) ? nullptr : static_cast<std::byte*>(view);
}

inline bool LandingList::addParts(const Piece& piece) {
    const auto before = parts.size();
    for (std::size_t done = 0; done < piece.bytes;) {
        const auto address = piece.address + done;
        const auto page = address & ~(WindowPage - 1u);
        if (place.page != page) place = {page, viewOf(page)};
        if (place.view == nullptr) {
            parts.resize(before);
            return false;
        }
        const auto bytes = static_cast<std::size_t>(std::min<std::uint64_t>(piece.bytes - done, page + WindowPage - address));
        parts.push_back({address, place.view + (address - page), bytesOf(piece).subspan(done, bytes)});
        done += bytes;
    }
    return true;
}

inline std::size_t LandingList::landInParts(std::size_t from) {
    while (from < pieces.size()) {
        parts.clear();
        partsUpTo.clear();
        leases.clear();
        place = {};
        for (auto at = from; at < pieces.size() && parts.size() < PartsTogether && addParts(pieces[at]); ++at) partsUpTo.push_back(parts.size());
        if (parts.empty()) return from;
        const auto stored = MemoryCore::Get().StoreParts(parts);
        const auto whole = static_cast<std::size_t>(std::ranges::upper_bound(partsUpTo, stored) - partsUpTo.begin());
        from += whole;
        if (whole < partsUpTo.size()) return from;
    }
    return from;
}

inline std::size_t LandingList::landWindow(std::size_t from) {
    auto first = pieces[from].address;
    auto last = first + pieces[from].bytes;
    bool asStores = pieces[from].stores;
    auto to = from + 1u;
    const auto pageOf = [](std::uint64_t address) { return address / WindowPage; };
    for (; to < pieces.size(); ++to) {
        const auto& piece = pieces[to];
        const auto end = std::max(piece.address + piece.bytes, piece.address + 1u);
        if (pageOf(end - 1u) + 1u < pageOf(first) || pageOf(piece.address) > pageOf(last - 1u) + 1u || std::max(end, last) - std::min(piece.address, first) > WindowBytes) break;
        first = std::min(first, piece.address);
        last = std::max(last, end);
        asStores = asStores || piece.stores;
    }
    const auto window = std::span(pieces).subspan(from, to - from);
    try {
        if (asStores) {
            stores.clear();
            for (const auto& piece : window) stores.push_back({piece.address, bytesOf(piece)});
            GuestMemory::WriteTogether(stores);
        } else {
            for (const auto& piece : window) MemoryCore::Get().LandGpuWrite(piece.address, bytesOf(piece));
        }
    } catch (const std::exception&) {
        for (const auto& piece : window) landAlone(piece.address, bytesOf(piece));
    }
    return to;
}

inline void LandingList::landPieces(std::size_t end) {
    const bool inParts = direct && std::ranges::any_of(pieces, &Piece::stores);
    if (inParts) GuestMemory::BreakProofs(GuestMemory::StoreSite::OwnStore);
    for (std::size_t at = 0; at < pieces.size();) {
        const auto from = at;
        if (inParts) at = landInParts(from);
        totals().landedInParts.fetch_add(at - from, std::memory_order_relaxed);
        if (at < pieces.size()) at = landWindow(at);
    }
    if (inParts) {
        stores.clear();
        for (const auto& piece : pieces) stores.push_back({piece.address, bytesOf(piece)});
        GuestMemory::NoteUntrackedStores(stores);
    }
    totals().landedPieces.fetch_add(pieces.size(), std::memory_order_relaxed);
    leases.clear();
    finishStores(end);
    pieces.clear();
    gathered.clear();
}

inline void LandingList::landAlone(std::uint64_t address, std::span<const std::byte> bytes) {
    try {
        GuestMemory::Write(address, bytes, 1);
    } catch (const std::exception& error) {
        reportLanding("a store", address, error.what());
    }
}

inline void LandingList::finishStores(std::size_t end) {
    static const bool census = ReadbackAhead::CensusOn();
    dropped.clear();
    for (; landed < end; ++landed) {
        const auto& entry = entries[landed];
        if (entry.kind == Kind::Stamp) {
            auto& stamp = stamps[nextStamp++];
            finishStamp(stamp, stamp.read ? std::optional(entry.value) : std::nullopt);
            if (!stamp.read) continue;
        } else if (entry.kind == Kind::Label || entry.kind == Kind::Bytes) {
            dropped.emplace_back(entry.address, entry.length);
        } else {
            continue;
        }
        if (entry.kind != Kind::Bytes) noteLabelLanded(entry.address);
        if (census) ReadbackAhead::Released(labelFence(entry.address, bytesOf(entry), entry.opcode));
    }
    pendingLabels().Drop(dropped);
}

inline void LandingList::finishStamp(Stamp& stamp, std::optional<std::uint64_t> value) const {
    if (stamp.serial == 0u) return;
    const auto& entry = entries[stamp.entry];
    Labels::Table().FinishTimestamp(entry.address, entry.length, std::exchange(stamp.serial, 0u), value);
    pendingLabels().Drop(entry.address, entry.length);
}

inline void LandingList::landInterrupt(std::size_t at, TickClock::time_point done) const {
    const auto queue = static_cast<std::uint32_t>(entries[at].address);
    const auto interrupt = static_cast<std::uint32_t>(entries[at].value);
    const auto delivered = TickClock::now();
    if (const auto found = std::ranges::find(raised, at, &Raised::entry); found != raised.end()) {
        totals().interruptToDoneNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(done - found->stored).count()), std::memory_order_relaxed);
        totals().interruptDoneToDeliveredNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(delivered - done).count()), std::memory_order_relaxed);
        totals().interruptsTimed.fetch_add(1, std::memory_order_relaxed);
    }
    try {
        deliverInterrupt(queue, interrupt);
    } catch (const std::exception& error) {
        reportLanding("an interrupt", interrupt, error.what());
    }
    ReadbackAhead::Released({ReadbackAhead::FenceKind::Interrupt, interrupt, queue, 0});
}

inline void LandingList::Land(TickClock::time_point done) {
    if (samples != nullptr) samples->buffer->Invalidate();
    direct = GuestMemory::StoresUntracked();
    landed = 0;
    nextStamp = 0;
    std::size_t stamp = 0;
    for (std::size_t at = 0; at < entries.size();) {
        const auto& entry = entries[at];
        if (entry.kind == Kind::Interrupt) {
            landPieces(at);
            landInterrupt(at, done);
            ++at;
            continue;
        }
        if (gathered.size() >= GatheredBytes) landPieces(at);
        if (entry.IsData()) {
            at = joinData(at);
            continue;
        }
        if (entry.kind == Kind::Label || (entry.kind == Kind::Stamp && stamps[stamp++].read)) addPiece(entry.address, bytesOf(entry), true);
        ++at;
    }
    landPieces(entries.size());
    dropSamples();
    KernelWakeSleepers_nid_no_patch();
    noteLabelChange();
}

inline LandingList* Runner::landingList(const Graphics::Context& context, Joining joining, std::size_t payload) {
    auto& recorder = *context.recorder;
    const auto tail = recorder.OpenCompletionTail();
    if (openList != nullptr && openListRecorder == recorder.Id() && openListTail == tail && tail.first != 0u && openList->Takes(payload)) {
        if (joining != Joining::Samples && openList->TakesFirstLabel()) recorder.NoteJoinedLabel();
        if (joining == Joining::Urgent) recorder.NoteUrgent();
        return openList.get();
    }
    openList.reset();
    auto held = LandingList::Make();
    auto land = [held] {
        held->ReadStamps();
        Record::AfterLandings([held, done = TickClock::now()] { held->Land(done); });
    };
    if (joining == Joining::Samples) recorder.OnComplete(std::move(land));
    else if (!recorder.AfterRecordedWork(std::move(land), joining == Joining::Urgent)) return nullptr;
    else static_cast<void>(held->TakesFirstLabel());
    totals().landings.fetch_add(1, std::memory_order_relaxed);
    openList = std::move(held);
    openListRecorder = recorder.Id();
    openListTail = recorder.OpenCompletionTail();
    return openList.get();
}

}

}
