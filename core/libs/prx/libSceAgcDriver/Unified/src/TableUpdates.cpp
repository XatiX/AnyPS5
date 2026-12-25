#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderMemory.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

namespace AgcDriver::Unified::TableUpdates {

namespace {

constexpr auto WaitLimit = std::chrono::milliseconds(4);
constexpr std::uint32_t MaxEntries = 1u << 14u;

struct Totals {
    std::atomic<std::uint64_t> changes{0};
    std::atomic<std::uint64_t> applied{0};
    std::atomic<std::uint64_t> refused{0};
    std::atomic<std::uint64_t> dropped{0};
    std::atomic<std::uint64_t> waits{0};
    std::atomic<std::uint64_t> waitNanoseconds{0};
    std::atomic<std::uint64_t> timeouts{0};
};

Totals& totals() {
    static auto& held = *new Totals();
    return held;
}

History& history() {
    static auto& held = *new History();
    return held;
}

DecodeOrder& order() {
    static auto& held = *new DecodeOrder();
    return held;
}

FastTlsScalar pointTls;

const Point* currentPoint() {
    return reinterpret_cast<const Point*>(static_cast<std::uintptr_t>(pointTls.Get()));
}

bool readable(std::uint64_t address, std::uint64_t bytes) {
    auto& core = MemoryCore::Get();
    return !core.Written().Any(address, bytes) && core.Pages().NoGpuOwnedIn(address, bytes);
}

}

bool Enabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_TABLE_UPDATES");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return on;
}

bool Tracks(std::uint64_t address, std::uint64_t bytes) {
    return history().Overlaps(address, bytes);
}

Cover Read(std::uint64_t address, std::uint64_t bytes, std::span<std::byte> out) {
    if (!history().Overlaps(address, bytes)) return Cover::None;
    const auto* at = currentPoint();
    if (at == nullptr) return Cover::None;
    return history().Read(address, bytes, *at, out);
}

std::uint64_t Stamp(std::uint64_t address, std::uint64_t bytes) {
    const auto* at = currentPoint();
    return at == nullptr || !history().Overlaps(address, bytes) ? 0u : history().Stamp(address, bytes, *at);
}

std::uint64_t Changes() {
    return totals().changes.load(std::memory_order_acquire);
}

void Apply(const Scatter& scatter, const Point& at) {
    std::vector<std::uint32_t> slots(scatter.count);
    std::vector<std::uint32_t> words(static_cast<std::size_t>(scatter.count) * scatter.entryBytes / sizeof(std::uint32_t));
    const auto slotBytes = std::as_writable_bytes(std::span(slots));
    const auto wordBytes = std::as_writable_bytes(std::span(words));
    const bool copied = scatter.count <= MaxEntries && readable(scatter.slots, slotBytes.size()) && readable(scatter.entries, wordBytes.size()) &&
                        MemoryCore::TryCopyGuest(scatter.slots, slotBytes.data(), slotBytes.size()) && MemoryCore::TryCopyGuest(scatter.entries, wordBytes.data(), wordBytes.size());
    static constexpr ShaderMemory::KnownMemory Known{
        [](std::uint64_t address, std::uint64_t bytes) { return Tracks(address, bytes); },
        [](std::uint64_t address, std::span<std::byte> out) { return Read(address, out.size(), out) == Cover::All; },
        [](std::uint64_t address, std::uint64_t bytes) { return Stamp(address, bytes); },
    };
    std::vector<std::byte> initial;
    if (copied && !history().Holds(scatter)) {
        initial.resize(static_cast<std::size_t>(scatter.TableBytes()));
        if (!readable(scatter.table, initial.size()) || !MemoryCore::TryCopyGuest(scatter.table, initial.data(), initial.size())) initial.clear();
    }
    totals().changes.fetch_add(1, std::memory_order_acq_rel);
    if (copied && history().Note(scatter, at, slots, words, initial)) {
        ShaderMemory::SetKnownMemory(&Known);
        totals().applied.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    history().Drop(scatter.table, scatter.TableBytes());
    totals().refused.fetch_add(1, std::memory_order_relaxed);
}

void Drop(std::uint64_t address, std::uint64_t bytes) {
    if (!history().Overlaps(address, bytes)) return;
    history().Drop(address, bytes);
    totals().dropped.fetch_add(1, std::memory_order_relaxed);
}

void NotePushed(std::uint32_t queue, std::uint64_t submission) {
    if (Enabled()) order().NotePushed(queue, submission);
}

void NoteDecoded(std::uint32_t queue, std::uint64_t submission) {
    if (Enabled()) order().NoteDecoded(queue, submission);
}

void AwaitEarlier(const Point& at) {
    const auto pending = [&] {
        for (std::uint32_t queue = 0; queue < 64u; ++queue) {
            if (queue != at.queue && history().WrittenByOther(queue) && order().EarlierPending(queue, at.submission)) return true;
        }
        return false;
    };
    if (!pending()) return;
    const auto started = std::chrono::steady_clock::now();
    totals().waits.fetch_add(1, std::memory_order_relaxed);
    while (pending()) {
        if (std::chrono::steady_clock::now() - started >= WaitLimit) {
            totals().timeouts.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        std::this_thread::yield();
    }
    totals().waitNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()), std::memory_order_relaxed);
}

std::string Line() {
    const auto& all = totals();
    const auto of = [](const std::atomic<std::uint64_t>& value) { return static_cast<unsigned long long>(value.load(std::memory_order_relaxed)); };
    char text[256];
    std::snprintf(text, sizeof(text), "[recode-table-updates] applied %llu, refused %llu, dropped %llu, decode waits %llu (%.1f ms, %llu timed out)", of(all.applied), of(all.refused), of(all.dropped), of(all.waits), static_cast<double>(of(all.waitNanoseconds)) / 1e6, of(all.timeouts));
    return text;
}

PointScope::PointScope(const Point& at) : previous(currentPoint()), point(at) {
    pointTls.Get() = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&point));
}

PointScope::~PointScope() {
    pointTls.Get() = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(previous));
}

}
