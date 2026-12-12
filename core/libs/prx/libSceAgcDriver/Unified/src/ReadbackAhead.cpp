#include "prx/libSceAgcDriver/Unified/include/ReadbackAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace AgcDriver::Unified::ReadbackAhead {

namespace {

constexpr std::size_t TopTallies = 5;

std::uint64_t mix(std::uint64_t value) {
    value ^= value >> 33u;
    value *= 0xff51afd7ed558ccdull;
    value ^= value >> 33u;
    value *= 0xc4ceb9fe1a85ec53ull;
    value ^= value >> 33u;
    return value;
}

std::string hex(std::uint64_t value) {
    char text[24];
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(value));
    return text;
}

template <typename TKey>
std::vector<Tally> topOf(const std::unordered_map<TKey, Tally>& tallies) {
    std::vector<Tally> sorted;
    sorted.reserve(tallies.size());
    for (const auto& [key, tally] : tallies) sorted.push_back(tally);
    std::ranges::sort(sorted, [](const Tally& a, const Tally& b) { return a.faults != b.faults ? a.faults > b.faults : a.name < b.name; });
    if (sorted.size() > TopTallies) sorted.resize(TopTallies);
    return sorted;
}

bool switchOn(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != 0 && std::string_view(value) != "0";
}

std::atomic<int>& readbackState() {
    static std::atomic<int> state{-1};
    return state;
}

std::atomic<int>& censusState() {
    static std::atomic<int> state{-1};
    return state;
}

std::string currentThreadName() {
    std::string name;
#ifdef _WIN32
    PWSTR description = nullptr;
    if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &description)) && description != nullptr) {
        for (const wchar_t* c = description; *c != 0 && name.size() < 40u; ++c) name.push_back(*c < 128 ? static_cast<char>(*c) : '?');
        LocalFree(description);
    }
#else
    char text[64]{};
    if (pthread_getname_np(pthread_self(), text, sizeof(text)) == 0) name = text;
#endif
    if (name.empty()) name = "-";
    return name;
}

const std::string& threadName() {
    thread_local const std::string name = currentThreadName();
    return name;
}

void reportDue(Learner& learner) {
    if (!learner.Due(std::chrono::steady_clock::now())) return;
    std::fprintf(stderr, "%s\n", Line(learner.TakeCensus()).c_str());
}

}

std::uint64_t KeyOf(const Fence& fence) {
    if (fence.kind == FenceKind::None) return 0;
    return mix(fence.address ^ mix((static_cast<std::uint64_t>(fence.kind) << 32u) | fence.operation)) | 1u;
}

std::string Describe(const Fence& fence) {
    char text[80];
    switch (fence.kind) {
    case FenceKind::Label:
        std::snprintf(text, sizeof(text), "label %s op 0x%x", hex(fence.address).c_str(), fence.operation);
        break;
    case FenceKind::Interrupt:
        std::snprintf(text, sizeof(text), "end-of-pipe q0x%llx id 0x%x", static_cast<unsigned long long>(fence.address), fence.operation);
        break;
    case FenceKind::Flip:
        std::snprintf(text, sizeof(text), "flip q0x%llx", static_cast<unsigned long long>(fence.address));
        break;
    default:
        std::snprintf(text, sizeof(text), "none");
        break;
    }
    return text;
}

Learner::Learner(Settings chosen) : settings(chosen) {
}

void Learner::Released(const Fence& fence) {
    std::lock_guard lock(mutex);
    if (fence.kind == FenceKind::Flip) advanceFrame();
    last = fence;
    lastKey = KeyOf(fence);
    anyReleased = lastKey != 0;
    ++window.census.releases;
}

std::uint64_t Learner::lastSeen(const BlockAge& age) const {
    return std::max(age.lastFault, age.lastLanded);
}

void Learner::advanceFrame() {
    ++frame;
    ++window.census.frames;
    frameBytes = 0;
    for (auto it = learned.begin(); it != learned.end();) {
        std::erase_if(it->second.blocks, [&](const BlockAge& age) { return frame - lastSeen(age) > settings.ageFrames; });
        if (it->second.blocks.empty()) it = learned.erase(it);
        else ++it;
    }
    updateLearnedBlockCount();
    for (auto it = landed.begin(); it != landed.end();) {
        if (frame - it->second > settings.hitFrames) {
            ++window.census.hits;
            it = landed.erase(it);
        } else {
            ++it;
        }
    }
}

void Learner::tally(std::unordered_map<std::string, Tally>& tallies, const std::string& name, std::uint64_t nanoseconds) const {
    auto found = tallies.find(name);
    if (found == tallies.end()) {
        if (tallies.size() >= settings.maxTallies) return;
        found = tallies.emplace(name, Tally{name, 0, 0}).first;
    }
    ++found->second.faults;
    found->second.nanoseconds += nanoseconds;
}

void Learner::tally(std::unordered_map<std::uint64_t, Tally>& tallies, std::uint64_t key, const std::string& name, std::uint64_t nanoseconds) const {
    auto found = tallies.find(key);
    if (found == tallies.end()) {
        if (tallies.size() >= settings.maxTallies) return;
        found = tallies.emplace(key, Tally{name, 0, 0}).first;
    }
    ++found->second.faults;
    found->second.nanoseconds += nanoseconds;
}

Learner::Entry& Learner::entryFor(std::uint64_t key, const Fence& fence) {
    if (const auto found = learned.find(key); found != learned.end()) return found->second;
    if (learned.size() >= settings.maxFences && !learned.empty()) {
        const auto oldest = std::ranges::min_element(learned, {}, [](const auto& item) { return item.second.lastUsed; });
        learned.erase(oldest);
        updateLearnedBlockCount();
    }
    auto& entry = learned[key];
    entry.fence = fence;
    entry.lastUsed = frame;
    return entry;
}

void Learner::updateLearnedBlockCount() {
    std::size_t total = 0;
    for (const auto& [key, entry] : learned) total += entry.blocks.size();
    learnedBlockCount.store(total, std::memory_order_release);
}

void Learner::NoteFault(std::uint64_t address, bool write, std::uint64_t parkNanoseconds, std::string_view thread) {
    std::lock_guard lock(mutex);
    const auto block = BlockOf(address);
    auto& census = window.census;
    ++census.faults;
    ++(write ? census.writes : census.reads);
    census.parkNanoseconds += parkNanoseconds;
    tally(window.threads, std::string(thread.empty() ? std::string_view("-") : thread), parkNanoseconds);
    tally(window.blocks, block, hex(block), parkNanoseconds);
    if (const auto found = landed.find(block); found != landed.end()) {
        ++census.misses;
        landed.erase(found);
    }
    if (!anyReleased) {
        ++census.unfenced;
        return;
    }
    tally(window.fences, lastKey, Describe(last), parkNanoseconds);
    if (settings.maxBlocksPerFence == 0) return;
    const auto pageBit = static_cast<std::uint16_t>(1u << ((address >> 12u) & 15u));
    auto& entry = entryFor(lastKey, last);
    entry.lastUsed = frame;
    const auto found = std::ranges::find(entry.blocks, block, &BlockAge::block);
    if (found != entry.blocks.end()) {
        if (found->lastFault < frame) ++census.repeated;
        found->lastFault = frame;
        found->parkNanoseconds += parkNanoseconds;
        ++found->faultCount;
        found->pageMask |= pageBit;
        return;
    }
    const BlockAge added{block, frame, 0, parkNanoseconds, 1u, pageBit};
    if (entry.blocks.size() >= settings.maxBlocksPerFence) {
        *std::ranges::min_element(entry.blocks, {}, [&](const BlockAge& age) { return std::pair{lastSeen(age), age.parkNanoseconds}; }) = added;
        return;
    }
    entry.blocks.push_back(added);
    updateLearnedBlockCount();
}

std::vector<std::uint64_t> Learner::planLocked(std::span<const Fence> fences, std::uint64_t& budgetBytes) {
    budgetBytes = frameBytes >= settings.bytesPerFrame ? 0u : settings.bytesPerFrame - frameBytes;
    std::vector<std::uint64_t> blocks;
    if (learned.empty()) return blocks;
    std::vector<const BlockAge*> picked;
    for (const auto& fence : fences) {
        const auto found = learned.find(KeyOf(fence));
        if (found == learned.end()) continue;
        picked.clear();
        for (const auto& age : found->second.blocks) {
            if (frame - age.lastFault > settings.probeFrames) {
                ++window.census.probes;
                continue;
            }
            picked.push_back(&age);
        }
        std::ranges::sort(picked, [](const BlockAge* a, const BlockAge* b) { return a->lastFault != b->lastFault ? a->lastFault > b->lastFault : a->block < b->block; });
        std::size_t taken = 0;
        for (const auto* age : picked) {
            if (taken == settings.landBlocksPerFence) break;
            if (std::ranges::find(blocks, age->block) != blocks.end()) continue;
            blocks.push_back(age->block);
            ++taken;
        }
    }
    std::ranges::sort(blocks);
    return blocks;
}

std::vector<std::uint64_t> Learner::Plan(std::span<const Fence> fences, std::uint64_t* budgetBytes) {
    std::lock_guard lock(mutex);
    std::uint64_t budget = 0;
    auto blocks = planLocked(fences, budget);
    if (budgetBytes != nullptr) *budgetBytes = budget;
    return blocks;
}

std::uint64_t Learner::LandFor(std::span<const Fence> fences, const Lander& lander) {
    std::uint64_t budget = 0;
    std::vector<std::uint64_t> blocks;
    {
        std::lock_guard lock(mutex);
        blocks = planLocked(fences, budget);
        if (blocks.empty()) return 0;
        if (budget == 0) {
            window.census.overBudget += blocks.size();
            return 0;
        }
    }
    const auto started = std::chrono::steady_clock::now();
    const auto result = lander(blocks, budget);
    const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    std::lock_guard lock(mutex);
    auto& census = window.census;
    frameBytes += result.bytes;
    census.landedBytes += result.bytes;
    census.landedBlocks += result.blocks.size();
    census.overBudget += result.overBudget;
    ++census.releasesHeld;
    if (window.delays.size() < 65536u) window.delays.push_back(spent);
    for (const auto block : result.blocks) {
        if (landed.size() < settings.maxLandedTracked || landed.contains(block)) landed[block] = frame;
        for (const auto& fence : fences) {
            const auto found = learned.find(KeyOf(fence));
            if (found == learned.end()) continue;
            for (auto& age : found->second.blocks) {
                if (age.block == block) age.lastLanded = frame;
            }
        }
    }
    return result.bytes;
}

Census Learner::TakeCensus() {
    std::lock_guard lock(mutex);
    auto census = window.census;
    if (!window.delays.empty()) {
        auto delays = window.delays;
        const auto middle = delays.begin() + static_cast<std::ptrdiff_t>(delays.size() / 2u);
        std::nth_element(delays.begin(), middle, delays.end());
        census.delayMedianNanoseconds = *middle;
        census.delayMaxNanoseconds = *std::ranges::max_element(delays);
    }
    census.threads = topOf(window.threads);
    census.blocks = topOf(window.blocks);
    census.fences = topOf(window.fences);
    census.learnedFences = learned.size();
    for (const auto& [key, entry] : learned) census.learnedBlocks += entry.blocks.size();
    window = Window{};
    return census;
}

std::size_t Learner::LearnedBlocks(const Fence& fence) const {
    std::lock_guard lock(mutex);
    const auto found = learned.find(KeyOf(fence));
    return found != learned.end() ? found->second.blocks.size() : 0u;
}

bool Learner::Learned(const Fence& fence, std::uint64_t address) const {
    std::lock_guard lock(mutex);
    const auto found = learned.find(KeyOf(fence));
    return found != learned.end() && std::ranges::find(found->second.blocks, BlockOf(address), &BlockAge::block) != found->second.blocks.end();
}

void Learner::CopyLearnedBlocks(std::vector<LearnedBlock>& out, std::size_t maxBlocks) const {
    out.clear();
    if (maxBlocks == 0u || !HasLearnedBlocks()) return;
    std::lock_guard lock(mutex);
    struct Candidate {
        std::uint64_t block = 0;
        std::uint64_t parkNanoseconds = 0;
        std::uint64_t lastFault = 0;
        std::uint64_t lastLanded = 0;
        std::uint32_t faultCount = 0;
        std::uint16_t pageMask = 0;
    };
    std::unordered_map<std::uint64_t, Candidate> merged;
    for (const auto& [key, entry] : learned) {
        for (const auto& age : entry.blocks) {
            auto& item = merged[age.block];
            item.block = age.block;
            item.parkNanoseconds += age.parkNanoseconds;
            item.lastFault = std::max(item.lastFault, age.lastFault);
            item.lastLanded = std::max(item.lastLanded, age.lastLanded);
            item.faultCount += age.faultCount;
            item.pageMask |= age.pageMask;
        }
    }
    std::vector<Candidate> candidates;
    candidates.reserve(merged.size());
    constexpr std::uint64_t StickyParkThresholdNs = 1000000ull;
    constexpr std::uint64_t StickyIdleFrames = 256u;
    for (const auto& [block, item] : merged) {
        const bool sticky = item.faultCount >= 2u || item.parkNanoseconds >= StickyParkThresholdNs;
        const auto seen = std::max(item.lastFault, item.lastLanded);
        if (!sticky && frame - item.lastFault > settings.probeFrames) continue;
        if (sticky && frame - seen > StickyIdleFrames) continue;
        candidates.push_back(item);
    }
    if (candidates.empty()) return;
    std::ranges::sort(candidates, [](const Candidate& a, const Candidate& b) {
        if (a.parkNanoseconds != b.parkNanoseconds) return a.parkNanoseconds > b.parkNanoseconds;
        if (a.lastFault != b.lastFault) return a.lastFault > b.lastFault;
        if (a.lastLanded != b.lastLanded) return a.lastLanded > b.lastLanded;
        return a.block < b.block;
    });
    const auto count = std::min(candidates.size(), maxBlocks);
    out.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        const auto& item = candidates[index];
        const auto mask = item.pageMask != 0u ? item.pageMask : static_cast<std::uint16_t>(0xffffu);
        out.push_back(LearnedBlock{item.block, mask});
    }
}

void Learner::NoteInlineLanded(std::span<const std::uint64_t> blocks, std::uint64_t bytes) {
    if (blocks.empty() || !HasLearnedBlocks()) return;
    std::lock_guard lock(mutex);
    window.census.landedBlocks += blocks.size();
    window.census.landedBytes += bytes;
    frameBytes += bytes;
    for (const auto block : blocks) {
        if (landed.size() < settings.maxLandedTracked || landed.contains(block)) landed[block] = frame;
        for (auto& [key, entry] : learned) {
            for (auto& age : entry.blocks) {
                if (age.block == block) age.lastLanded = frame;
            }
        }
    }
}

std::uint64_t Learner::Frame() const {
    std::lock_guard lock(mutex);
    return frame;
}

std::uint64_t Learner::FrameBytes() const {
    std::lock_guard lock(mutex);
    return frameBytes;
}

bool Learner::Due(std::chrono::steady_clock::time_point now) {
    std::lock_guard lock(mutex);
    if (now - reported < std::chrono::seconds(10)) return false;
    reported = now;
    return true;
}

std::string Line(const Census& census) {
    const double frames = static_cast<double>(std::max<std::uint64_t>(census.frames, 1u));
    const auto share = [](std::uint64_t part, std::uint64_t whole) { return whole != 0u ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0; };
    char text[512];
    std::snprintf(text, sizeof(text), "[recode-owned] 10 s: %llu frames; GPU-owned faults %.1f a frame (%llu reads, %llu writes, %llu before any fence), park %.2f ms a frame; %.0f %% faulted after the same fence in an earlier frame; ahead: %.1f blocks a frame, %.2f MiB a frame, hits %.0f %% (%llu hits, %llu faulted after landing), %llu over budget, %llu probe skips, releases held %llu (delay median %.0f us, max %.0f us); learned %zu fences, %zu blocks",
        static_cast<unsigned long long>(census.frames), static_cast<double>(census.faults) / frames, static_cast<unsigned long long>(census.reads), static_cast<unsigned long long>(census.writes), static_cast<unsigned long long>(census.unfenced), static_cast<double>(census.parkNanoseconds) / 1e6 / frames,
        share(census.repeated, census.faults), static_cast<double>(census.landedBlocks) / frames, static_cast<double>(census.landedBytes) / (1024.0 * 1024.0) / frames, share(census.hits, census.hits + census.misses), static_cast<unsigned long long>(census.hits), static_cast<unsigned long long>(census.misses), static_cast<unsigned long long>(census.overBudget), static_cast<unsigned long long>(census.probes), static_cast<unsigned long long>(census.releasesHeld),
        static_cast<double>(census.delayMedianNanoseconds) / 1e3, static_cast<double>(census.delayMaxNanoseconds) / 1e3, census.learnedFences, census.learnedBlocks);
    std::string line = text;
    const auto list = [&](const char* title, const std::vector<Tally>& tallies) {
        line += "; ";
        line += title;
        if (tallies.empty()) line += " -";
        for (std::size_t index = 0; index < tallies.size(); ++index) {
            char part[160];
            std::snprintf(part, sizeof(part), "%s %s %llu (%.1f ms)", index == 0 ? "" : ",", tallies[index].name.c_str(), static_cast<unsigned long long>(tallies[index].faults), static_cast<double>(tallies[index].nanoseconds) / 1e6);
            line += part;
        }
    };
    list("threads", census.threads);
    list("blocks", census.blocks);
    list("fences", census.fences);
    return line;
}

bool Enabled() {
    auto state = readbackState().load(std::memory_order_acquire);
    if (state < 0) {
        const char* value = std::getenv("APS5_RECODE_READBACK_AHEAD");
        state = (value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0) ? 1 : 0;
        readbackState().store(state, std::memory_order_release);
    }
    return state == 1;
}

bool CensusOn() {
    auto state = censusState().load(std::memory_order_acquire);
    if (state < 0) {
        state = switchOn("APS5_RECODE_OWNED_CENSUS") || Enabled() ? 1 : 0;
        censusState().store(state, std::memory_order_release);
    }
    return state == 1;
}

void Configure(bool readbackAhead, bool census) {
    readbackState().store(readbackAhead ? 1 : 0, std::memory_order_release);
    censusState().store(census || readbackAhead ? 1 : 0, std::memory_order_release);
}

Learner& Shared() {
    static auto& learner = *new Learner();
    return learner;
}

void NoteFault(std::uint64_t address, bool write, std::uint64_t parkNanoseconds) {
    if (!CensusOn()) return;
    Shared().NoteFault(address, write, parkNanoseconds, threadName());
}

void Released(const Fence& fence) {
    if (!CensusOn()) return;
    auto& learner = Shared();
    learner.Released(fence);
    reportDue(learner);
}

void LandBeforeRelease(std::span<const Fence> fences) {
    if (fences.empty()) return;
    static_cast<void>(Shared().LandFor(fences, [](std::span<const std::uint64_t> blocks, std::uint64_t budgetBytes) {
        auto landing = MemoryCore::Get().LandAheadBlocks(blocks, BlockBytes, budgetBytes);
        return LandResult{std::move(landing.blocks), landing.bytes, landing.overBudget};
    }));
}

void BeforeRelease(std::span<const Fence> fences) {
    if (!Enabled() || fences.empty() || !Record::OnHostCopyThread()) return;
    LandBeforeRelease(fences);
}

bool HasLearnedBlocks() {
    return Shared().HasLearnedBlocks();
}

void CopyLearnedBlocks(std::vector<LearnedBlock>& out, std::size_t maxBlocks) {
    Shared().CopyLearnedBlocks(out, maxBlocks);
}

void NoteInlineLanded(std::span<const std::uint64_t> blocks, std::uint64_t bytes) {
    Shared().NoteInlineLanded(blocks, bytes);
}

}
