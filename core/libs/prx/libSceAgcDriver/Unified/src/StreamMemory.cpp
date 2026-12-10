#include "prx/libSceAgcDriver/Unified/include/StreamMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordDraw.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/StageCosts.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace AgcDriver::Unified::StreamMemory {

namespace {

struct Tally {
    std::atomic<std::uint64_t> copies{0};
    std::atomic<std::uint64_t> bytes{0};
    std::atomic<std::uint64_t> nanoseconds{0};
    std::atomic<std::uint64_t> gatePassed{0};
};

Tally& tally() {
    static auto& shared = *new Tally();
    return shared;
}

struct CensusTotals {
    std::mutex mutex;
    std::uint64_t frames = 0;
    std::uint64_t writeFaults = 0;
    std::uint64_t consumedPages = 0;
    std::uint64_t promoted = 0;
    std::uint64_t demoted = 0;
    std::uint64_t blocked = 0;
    StreamCensusCounts streamCounts;
};

CensusTotals& census() {
    static auto& shared = *new CensusTotals();
    return shared;
}

struct Regions {
    std::mutex mutex;
    std::uint64_t generation = ~std::uint64_t{0};
    std::vector<DirtyRange> spans;
};

Regions& regions() {
    static auto& shared = *new Regions();
    return shared;
}

void pointedAt(const PageTable& pages, std::uint64_t value, std::vector<std::uint64_t>& found) {
    if (!pages.StreamOrCandidateAt(value)) return;
    const auto base = value & ~(StreamRegionBytes - 1u);
    if (std::find(found.begin(), found.end(), base) == found.end()) found.push_back(base);
}

}

bool Enabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_STREAM_MEMORY");
        return (value == nullptr || *value == '\0' || (std::strcmp(value, "0") != 0 && std::strcmp(value, "census") != 0)) && Record::DrawActive();
    }();
    return on;
}

bool Census() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_STREAM_MEMORY");
        return value != nullptr && std::strcmp(value, "census") == 0;
    }();
    return on;
}

bool Classifying() {
    return Enabled() || Census();
}

bool FinalRefusalEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_STREAM_FINAL_REFUSAL");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

bool IdleDemoteEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_STREAM_IDLE_DEMOTE");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

void NoteGatePassed() {
    tally().gatePassed.fetch_add(1, std::memory_order_relaxed);
}

std::string_view ReasonName(StreamReason reason) {
    switch (reason) {
        case StreamReason::Promoted: return "promoted";
        case StreamReason::GpuWrite: return "GPU write";
        case StreamReason::GpuOwned: return "GPU-owned";
        case StreamReason::DriverStore: return "driver store";
        case StreamReason::Unmapped: return "unmapped";
        case StreamReason::MirrorRead: return "mirror read";
        case StreamReason::ComputedAddress: return "computed address";
        case StreamReason::BufferRead: return "buffer read";
        case StreamReason::CopyRefused: return "copy refused";
        case StreamReason::TableRead: return "table or image read";
        case StreamReason::MirrorArguments: return "arguments from the mirror";
        case StreamReason::MirrorCopy: return "copy in the mirror";
        case StreamReason::LargeCopy: return "range past the copy limit";
        case StreamReason::Idle: return "idle";
        default: return "unknown";
    }
}

Serve ServeRead(const PageTable& pages, std::uint64_t address, std::uint64_t bytes, std::uint64_t copyLimit) {
    if (!pages.StreamIn(address, bytes)) return Serve::Tracked;
    return bytes <= copyLimit ? Serve::Copy : Serve::Demote;
}

bool Covered(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::uint64_t address, std::uint64_t bytes) {
    return std::ranges::any_of(spans, [&](const auto& span) { return span.first <= address && address + bytes <= span.first + span.second; });
}

void PointedRegions(const PageTable& pages, std::span<const std::uint32_t> words, std::vector<std::uint64_t>& found) {
    if (!pages.AnyStreamOrCandidate()) return;
    const auto [low, high] = pages.StreamWindow();
    if (low >= high) return;
    const auto loHi = static_cast<std::uint32_t>(low >> 32u);
    const auto hiHi = static_cast<std::uint32_t>((high - 1u) >> 32u);
    for (std::size_t index = 0; index + 1u < words.size(); ++index) {
        const auto highWord = words[index + 1u];
        if (hiHi <= 0xffffu) {
            const auto masked = highWord & 0xffffu;
            if (masked < loHi || masked > hiHi) continue;
        }
        const auto lowWord = static_cast<std::uint64_t>(words[index]);
        const auto highWide = static_cast<std::uint64_t>(highWord);
        const auto pointer = lowWord | (highWide << 32u);
        const auto base = lowWord | ((highWide & 0xffffu) << 32u);
        if (pointer >= low && pointer < high) pointedAt(pages, pointer, found);
        if (base != pointer && base >= low && base < high) pointedAt(pages, base, found);
    }
}

void PointedRegions(const PageTable& pages, std::span<const std::byte> bytes, std::vector<std::uint64_t>& found) {
    if (!pages.AnyStreamOrCandidate() || bytes.size() < 8u) return;
    std::array<std::uint32_t, 256> words{};
    for (std::size_t offset = 0; offset + 8u <= bytes.size();) {
        const auto count = std::min<std::size_t>(words.size(), (bytes.size() - offset) / 4u);
        std::memcpy(words.data(), bytes.data() + offset, count * 4u);
        PointedRegions(pages, std::span<const std::uint32_t>(words.data(), count), found);
        if (count < words.size()) break;
        offset += (count - 1u) * 4u;
    }
}

void ConsumeDemoted() {
    if (!Enabled()) return;
    auto& core = MemoryCore::Get();
    if (!core.Pages().StreamDemotedPending()) return;
    const auto spans = core.Pages().TakeStreamDemoted();
    if (spans.empty()) return;
    core.BumpConsumeEpoch();
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    ranges.reserve(spans.size());
    for (const auto& span : spans) {
        Events::Shared().NoteCpu(span.address, span.size, "stream memory demoted");
        ranges.emplace_back(span.address, span.size);
    }
    static_cast<void>(RouteMemory::ConsumeIn(ranges, true));
}

void Demote(std::uint64_t address, std::uint64_t bytes, StreamReason reason) {
    if (!Classifying()) return;
    auto& pages = MemoryCore::Get().Pages();
    if (!pages.StreamOrCandidateIn(address, bytes)) return;
    pages.DemoteStream(address, bytes, reason);
    ConsumeDemoted();
}

void NoteSubmission() {
    if (!Enabled()) return;
    auto& pages = MemoryCore::Get().Pages();
    if (!pages.AnyStream()) return;
    auto& held = regions();
    std::lock_guard lock(held.mutex);
    if (const auto generation = pages.StreamGeneration(); generation != held.generation) {
        held.spans = pages.StreamRegions();
        held.generation = generation;
    }
    for (const auto& span : held.spans) Events::Shared().NoteCpu(span.address, span.size, "stream memory");
}

void NoteCopy(std::uint64_t address, std::uint64_t bytes, std::uint64_t nanoseconds) {
    MemoryCore::Get().Pages().NoteStreamCopy(address, bytes);
    auto& counts = tally();
    counts.copies.fetch_add(1, std::memory_order_relaxed);
    counts.bytes.fetch_add(bytes, std::memory_order_relaxed);
    counts.nanoseconds.fetch_add(nanoseconds, std::memory_order_relaxed);
    StageCosts::Note(StageCosts::Stage::StreamCopy, nanoseconds);
}

std::string CensusLine() {
    if (!Classifying()) return {};
    auto& core = MemoryCore::Get();
    auto& pages = core.Pages();
    const auto table = pages.Counts();
    const auto frameCount = RouteMemory::Counts().frames.load(std::memory_order_relaxed);
    const auto writeFaults = core.Counts().writesOpened;
    const auto consumedPages = table.consumedPages + table.rangedPages;
    auto events = pages.TakeStreamEvents();
    const auto copied = pages.TakeStreamCopied();
    const auto streams = pages.StreamRegions();
    auto& counts = tally();
    const auto copies = counts.copies.exchange(0, std::memory_order_relaxed);
    const auto bytes = counts.bytes.exchange(0, std::memory_order_relaxed);
    const auto nanoseconds = counts.nanoseconds.exchange(0, std::memory_order_relaxed);
    const auto gatePassed = counts.gatePassed.exchange(0, std::memory_order_relaxed);
    const auto streamCounts = pages.StreamCounts();
    auto& held = census();
    std::lock_guard lock(held.mutex);
    const auto frames = frameCount > held.frames ? frameCount - held.frames : 0u;
    const auto each = [&](double value) { return frames == 0u ? 0.0 : value / static_cast<double>(frames); };
    std::uint64_t promoted = 0;
    std::uint64_t demoted = 0;
    std::vector<std::uint64_t> eligible;
    for (const auto& event : events) {
        if (event.reason == StreamReason::Promoted && !event.stream) {
            if (std::ranges::find(eligible, event.region) == eligible.end()) eligible.push_back(event.region);
        } else if (event.reason == StreamReason::Promoted) {
            ++promoted;
        } else if (event.stream) {
            ++demoted;
        }
    }
    std::ranges::sort(eligible);
    held.promoted += promoted;
    held.demoted += demoted;
    const auto blocked = pages.StreamBlockedCandidates();
    const auto created = streamCounts.candidatesCreated - held.streamCounts.candidatesCreated;
    const auto recreated = streamCounts.candidatesRecreated - held.streamCounts.candidatesRecreated;
    const auto stale = streamCounts.droppedStale - held.streamCounts.droppedStale;
    const auto shortHistory = streamCounts.droppedShort - held.streamCounts.droppedShort;
    const auto countPromoted = streamCounts.promoted - held.streamCounts.promoted;
    char text[512];
    std::snprintf(text, sizeof(text), "[recode-stream-census] %s, %llu frames; %zu stream regions, %zu eligible (%llu promoted, %llu demoted in this interval; %llu and %llu in all), candidates refused %llu (%llu in this interval); per frame: copies %.1f, %.1f KiB in %.1f us, write faults %.1f, consumed pages %.1f (tracked memory only); candidates %.1f (recreated %.1f), gate %.1f, window %.1f MiB, outcomes promoted %llu stale %llu short %llu",
        Enabled() ? "on" : "census only", static_cast<unsigned long long>(frames), streams.size(), eligible.size(), static_cast<unsigned long long>(promoted), static_cast<unsigned long long>(demoted), static_cast<unsigned long long>(held.promoted), static_cast<unsigned long long>(held.demoted), static_cast<unsigned long long>(blocked), static_cast<unsigned long long>(blocked - held.blocked),
        each(static_cast<double>(copies)), each(static_cast<double>(bytes)) / 1024.0, each(static_cast<double>(nanoseconds)) / 1000.0, each(static_cast<double>(writeFaults - held.writeFaults)), each(static_cast<double>(consumedPages - held.consumedPages)),
        each(static_cast<double>(created)), each(static_cast<double>(recreated)), each(static_cast<double>(gatePassed)), static_cast<double>(streamCounts.windowBytes) / (1024.0 * 1024.0),
        static_cast<unsigned long long>(countPromoted), static_cast<unsigned long long>(stale), static_cast<unsigned long long>(shortHistory));
    std::string line = text;
    for (std::size_t reason = 0; reason < static_cast<std::size_t>(StreamReason::Count); ++reason) {
        const auto delta = streamCounts.blockedByReason[reason] - held.streamCounts.blockedByReason[reason];
        if (delta == 0u) continue;
        std::snprintf(text, sizeof(text), " %s %llu", ReasonName(static_cast<StreamReason>(reason)).data(), static_cast<unsigned long long>(delta));
        line += text;
    }
    held.frames = frameCount;
    held.writeFaults = writeFaults;
    held.consumedPages = consumedPages;
    held.blocked = blocked;
    held.streamCounts = streamCounts;
    line += "; regions";
    std::size_t shown = 0;
    for (const auto& span : streams) {
        if (shown++ == 16u) {
            line += " ...";
            break;
        }
        const auto found = std::ranges::find_if(copied, [&](const auto& entry) { return entry.first == span.address; });
        std::snprintf(text, sizeof(text), " [0x%llx %.1f KiB a frame]", static_cast<unsigned long long>(span.address), each(static_cast<double>(found != copied.end() ? found->second : 0u)) / 1024.0);
        line += text;
    }
    if (!eligible.empty()) {
        line += "; eligible";
        shown = 0;
        for (const auto base : eligible) {
            if (shown++ == 16u) {
                line += " ...";
                break;
            }
            std::snprintf(text, sizeof(text), " 0x%llx", static_cast<unsigned long long>(base));
            line += text;
        }
    }
    line += "; demotions and refusals";
    shown = 0;
    for (const auto& event : events) {
        if (event.reason == StreamReason::Promoted) continue;
        const auto hash = event.program != 0u ? Downgrades::ProgramHash(event.program) : 0u;
        std::snprintf(text, sizeof(text), "0x%llx %s%s", static_cast<unsigned long long>(event.region), event.stream ? "" : "candidate refused, ", ReasonName(event.reason).data());
        if (event.program != 0u) Downgrades::Note(event.program, Downgrades::Kind::StreamDemoted, 0u, text);
        if (shown++ >= 16u) continue;
        line += " [" + std::string(text);
        std::snprintf(text, sizeof(text), " by %016llx]", static_cast<unsigned long long>(hash));
        line += text;
    }
    if (shown > 16u) line += " ... " + std::to_string(shown - 16u) + " more";
    return line + "\n";
}

}
