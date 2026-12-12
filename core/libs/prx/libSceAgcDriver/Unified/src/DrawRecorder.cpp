#include "prx/libSceAgcDriver/Unified/include/TickClock.hpp"
#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/LanePlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordPlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include "prx/libSceAgcDriver/Graphics/include/RuntimeSwitches.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libkernel/include/Api.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Execution/include/WorkerSampler.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DepthSurface.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Draw.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestBufferMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Pipeline.hpp"
#include "prx/libSceAgcDriver/Graphics/include/PipelineCache.hpp"
#include "prx/libSceAgcDriver/Graphics/include/PipelineSpecialization.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Shaders.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Graphics/include/VertexInput.hpp"
#include "prx/libSceAgcDriver/Unified/include/BuildBudget.hpp"
#include "prx/libSceAgcDriver/Unified/include/DataRing.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthRecords.hpp"
#include "prx/libSceAgcDriver/Unified/include/LabelImports.hpp"
#include "prx/libSceAgcDriver/Unified/include/StageCosts.hpp"
#include "prx/libSceAgcDriver/Unified/include/StreamMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/StructKey.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImageDetile.hpp"
#include "prx/libSceAgcDriver/Unified/include/IndirectArguments.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/MirrorHost.hpp"
#include "prx/libSceAgcDriver/Unified/include/PipelineList.hpp"
#include "prx/libSceAgcDriver/Unified/include/Releases.hpp"
#include "prx/libSceAgcDriver/Unified/include/UploadClash.hpp"
#include "prx/libSceAgcDriver/Unified/include/MetadataWatch.hpp"
#include "prx/libSceAgcDriver/Unified/include/HtileClears.hpp"
#include "prx/libSceAgcDriver/Unified/include/HostWrites.hpp"
#include "prx/libSceAgcDriver/Unified/include/MetadataClears.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/SlotPatch.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include "prx/libSceAgcDriver/Unified/include/Targets.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanHeap.hpp"
#include "ShaderCacheDirectory.hpp"
#ifdef FindResource
#undef FindResource
#endif
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "Optimization/ShaderStageInputInfo.hpp"
#include "BdaAbi.hpp"
#include "ShaderDiskCache.hpp"
#include "RuntimeAbi.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <limits>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <thread>

namespace AgcDriver::Graphics {
void WriteCheckpointMarker(const Context& context, VkCommandBuffer commands, std::uint64_t token, std::uint32_t queue);
void WriteNvCheckpointToken(const Context& context, VkCommandBuffer commands, std::uint64_t token, std::uint32_t queue);
}

namespace AgcDriver::Unified::Record {

namespace {

std::string HexHash(std::uint64_t hash) {
    char text[20];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

using Graphics::Context;

constexpr std::uint64_t UploadTimingKey = 0x7ec0de02;
constexpr std::uint64_t DrawTimingKey = Graphics::Recorder::DrawTimingFlag;
constexpr std::uint64_t DispatchTimingKey = 0x7ec0de04;
constexpr std::uint64_t RefusedIndirectDrawWork = 1ull << 24u;
constexpr std::uint32_t RefusedIndirectDispatchGroups = 1u << 24u;

bool writesFaultTokens() {
    static const bool writes = std::getenv("APS5_GPU_CHECKPOINTS") != nullptr;
    return writes;
}

thread_local std::string knownPaths;
thread_local std::uint64_t tracedKnownProgram = 0;
thread_local std::uint64_t tracedKnownSerial = 0;

const char* tracedDrawState() {
    static const char* const traced = [] {
        const char* value = std::getenv("APS5_RECODE_TRACE_DRAW_STATE");
        return value != nullptr && *value != '\0' ? value : nullptr;
    }();
    return traced;
}

bool marksHangs() {
    static const bool marking = std::getenv("APS5_RECODE_HANG_MARKS") != nullptr;
    return marking;
}

void noteKnownPath(const char* path, std::uint64_t address, std::uint64_t bytes) {
    if (tracedDrawState() == nullptr && !marksHangs()) return;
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

struct HangMarks {
    static constexpr std::uint32_t Slots = 1u << 16u;
    static constexpr std::uint32_t Snapshots = 256u;
    static constexpr std::uint32_t Inputs = 4u;
    static constexpr std::uint32_t InputBytes = 64u;
    struct Snapshot {
        std::array<std::uint64_t, Inputs> addresses{};
        std::array<std::uint32_t, Inputs> sizes{};
        std::array<std::array<std::byte, InputBytes>, Inputs> guest{};
        std::array<std::uint32_t, Inputs> writtenPieces{};
        std::array<std::uint64_t, Inputs> writtenSerial{};
        std::array<std::uint32_t, Inputs> pageState{};
        std::uint64_t completed = 0;
        std::string known;
    };
    std::mutex mutex;
    std::shared_ptr<Graphics::Buffer> buffer;
    std::shared_ptr<Graphics::Buffer> mirrorCopies;
    std::array<std::pair<std::uint64_t, std::uint64_t>, Slots> programs{};
    std::array<std::uint64_t, Slots> batches{};
    std::array<Snapshot, Snapshots> snapshots{};
    std::uint64_t detileRecords = 0;
    std::uint64_t detilePixels = 0;
    std::uint64_t detileAddress = 0;
    std::string detileKey;
    std::uint32_t next = 0;
};

std::string hangInputs(HangMarks& marks, std::uint32_t sequence) {
    const auto slot = sequence % HangMarks::Snapshots;
    const auto& snapshot = marks.snapshots[slot];
    std::string line = " | known buffers:" + snapshot.known;
    marks.mirrorCopies->Invalidate();
    const auto* mirror = marks.mirrorCopies->Bytes().data() + static_cast<std::size_t>(slot) * HangMarks::Inputs * HangMarks::InputBytes;
    char text[64];
    for (std::uint32_t input = 0; input < HangMarks::Inputs; ++input) {
        if (snapshot.sizes[input] == 0u) continue;
        std::snprintf(text, sizeof(text), " | 0x%llx (page %u, %u written pieces, newest serial %llu of %llu done) guest", static_cast<unsigned long long>(snapshot.addresses[input]), snapshot.pageState[input], snapshot.writtenPieces[input], static_cast<unsigned long long>(snapshot.writtenSerial[input]), static_cast<unsigned long long>(snapshot.completed));
        line += text;
        for (std::uint32_t at = 0; at + 8u <= snapshot.sizes[input]; at += 8u) {
            std::uint64_t value = 0;
            std::memcpy(&value, snapshot.guest[input].data() + at, sizeof(value));
            std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(value));
            line += text;
        }
        line += " mirror";
        for (std::uint32_t at = 0; at + 8u <= snapshot.sizes[input]; at += 8u) {
            std::uint64_t value = 0;
            std::memcpy(&value, mirror + input * HangMarks::InputBytes + at, sizeof(value));
            std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(value));
            line += text;
        }
    }
    return line;
}

HangMarks& hangMarks() {
    static auto& marks = *new HangMarks();
    return marks;
}

void watchHangMarks() {
    auto& marks = hangMarks();
    std::uint32_t shown = 0;
    std::uint32_t still = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        std::uint32_t seen = 0;
        std::pair<std::uint64_t, std::uint64_t> program{};
        std::string inputs;
        {
            std::lock_guard lock(marks.mutex);
            if (marks.buffer == nullptr) continue;
            marks.buffer->Invalidate();
            std::memcpy(&seen, marks.buffer->Bytes().data(), sizeof(seen));
            program = marks.programs[seen % HangMarks::Slots];
            if (seen == shown && still == 3u) inputs = hangInputs(marks, seen);
        }
        if (seen == shown) {
            if (++still == 4u) {
                std::uint32_t finished = 0;
                std::uint32_t phase = 0;
                std::uint64_t batch = 0;
                const auto completed = MemoryCore::Get().CompletedSerial();
                {
                    std::lock_guard lock(marks.mutex);
                    batch = marks.batches[seen % HangMarks::Slots];
                    std::memcpy(&finished, marks.buffer->Bytes().data() + 4, sizeof(finished));
                    std::memcpy(&phase, marks.buffer->Bytes().data() + 8, sizeof(phase));
                }
                static constexpr std::array<const char*, 10> phases{"none", "before the store flush", "before the owned uploads", "after the stores following a dispatch", "at the next item's start (before its write-backs and hand-overs)", "after the next item's write-backs for readers", "after the next item's hand-overs for writers", "before a detile batch of new records", "after a detile batch of new records", "after the owned uploads before a detile batch"};
                std::uint64_t detileRecords = 0;
                std::uint64_t detilePixels = 0;
                std::uint64_t detileAddress = 0;
                std::string detileKey;
                {
                    std::lock_guard lock(marks.mutex);
                    detileRecords = marks.detileRecords;
                    detilePixels = marks.detilePixels;
                    detileAddress = marks.detileAddress;
                    detileKey = marks.detileKey;
                }
                std::fprintf(stderr, "[recode-hang-mark] batch %llu, GPU completed through batch %llu (%s); last detile batch: %llu records, %llu pixels, first at 0x%llx%s\n", static_cast<unsigned long long>(batch), static_cast<unsigned long long>(completed), completed >= batch ? "that batch finished: the GPU waits at a later batch's start" : "that batch did not finish: the stall is inside it", static_cast<unsigned long long>(detileRecords), static_cast<unsigned long long>(detilePixels), static_cast<unsigned long long>(detileAddress), detileKey.c_str());
                std::fprintf(stderr, "[recode-hang-mark] the GPU has not passed dispatch %u for 1 s (%s; last phase mark: item %u %s): program %016llx, %llu groups%s\n", seen, finished == seen ? "that dispatch finished, the stall is in later work" : "that dispatch did not finish", phase >> 4u, phases[std::min<std::uint32_t>(phase & 15u, 9u)], static_cast<unsigned long long>(program.first), static_cast<unsigned long long>(program.second), inputs.c_str());
            }
            continue;
        }
        shown = seen;
        still = 0;
    }
}

bool hangMarking() {
    static const bool marking = std::getenv("APS5_RECODE_HANG_MARKS") != nullptr;
    return marking;
}

struct BatchWork {
    std::string item;
    const std::byte* arguments = nullptr;
    std::shared_ptr<const void> keep;
};

struct OpenBatch {
    TickClock::time_point opened;
    std::vector<BatchWork> work;
    bool shown = false;
};

struct BatchPrograms {
    std::mutex mutex;
    std::map<std::uint64_t, OpenBatch> open;
    std::array<std::pair<std::uint64_t, std::string>, 4096> recent;
    std::size_t recentNext = 0;
    bool historyShown = false;
    Graphics::Recorder* recorder = nullptr;
};

BatchPrograms& batchPrograms() {
    static BatchPrograms programs;
    return programs;
}

bool watchesBatchPrograms() {
    static const bool watching = std::getenv("APS5_RECODE_HANG_PROGRAMS") != nullptr || std::getenv("APS5_RECODE_HANG_EXIT") != nullptr;
    return watching;
}

void watchOpenBatches() {
    static const long long exitAfter = [] {
        const char* value = std::getenv("APS5_RECODE_HANG_EXIT");
        return value != nullptr ? static_cast<long long>(std::strtod(value, nullptr) * 1000.0) : 0ll;
    }();
    static const long long showAfter = [] {
        const char* value = std::getenv("APS5_RECODE_HANG_PROGRAMS");
        const auto seconds = value != nullptr ? std::strtoll(value, nullptr, 10) : 0ll;
        return seconds > 0 ? seconds : 5ll;
    }();
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        auto& programs = batchPrograms();
        std::lock_guard lock(programs.mutex);
        const auto now = TickClock::now();
        for (auto& [serial, batch] : programs.open) {
            if (batch.shown || now - batch.opened < std::chrono::seconds(showAfter)) continue;
            batch.shown = true;
            std::string list;
            for (const auto& work : batch.work) {
                list += " " + work.item;
                if (work.arguments == nullptr) continue;
                std::uint32_t counts[3] = {};
                std::memcpy(counts, work.arguments, sizeof(counts));
                list += "(" + std::to_string(counts[0]) + "x" + std::to_string(counts[1]) + "x" + std::to_string(counts[2]) + ")";
            }
            std::fprintf(stderr, "[recode-hang-batch] batch %llu not finished %lld s after its first recorded work; %zu items:%s\n", static_cast<unsigned long long>(serial), static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(now - batch.opened).count()), batch.work.size(), list.c_str());
            if (programs.recorder != nullptr) std::fprintf(stderr, "[recode-hang-stamps] batch %llu, end stamps in order:%s\n", static_cast<unsigned long long>(serial), programs.recorder->StampProgress(serial).c_str());
            if (!programs.historyShown) {
                programs.historyShown = true;
                static const std::uint64_t window = [] {
                    const char* value = std::getenv("APS5_RECODE_HANG_HISTORY_BATCHES");
                    return value != nullptr ? std::strtoull(value, nullptr, 10) : 3ull;
                }();
                for (std::size_t index = 0; index < programs.recent.size(); ++index) {
                    const auto& [batchSerial, line] = programs.recent[(programs.recentNext + index) % programs.recent.size()];
                    if (!line.empty() && batchSerial + window >= serial && batchSerial <= serial) std::fprintf(stderr, "[recode-hang-history] %s\n", line.c_str());
                }
                Loop::PrintRecentWaits();
            }
        }
        if (exitAfter > 0 && !programs.open.empty() && now - programs.open.begin()->second.opened > std::chrono::milliseconds(exitAfter)) {
            std::fprintf(stderr, "[recode-hang-batch] batch %llu still not finished after %lld ms: ending the process (APS5_RECODE_HANG_EXIT)\n", static_cast<unsigned long long>(programs.open.begin()->first), exitAfter);
            std::fflush(stderr);
            std::_Exit(3);
        }
    }
}

void noteBatchWork(Graphics::Recorder& recorder, std::uint64_t serial, const char* kind, std::uint64_t program, std::uint64_t groups, const std::byte* arguments = nullptr, std::shared_ptr<const void> keep = nullptr, std::uint32_t queue = 0, std::uint64_t submission = 0) {
    if (!watchesBatchPrograms()) return;
    static std::once_flag started;
    std::call_once(started, [] { std::thread(watchOpenBatches).detach(); });
    auto& programs = batchPrograms();
    bool first = false;
    {
        std::lock_guard lock(programs.mutex);
        programs.recorder = &recorder;
        auto [found, inserted] = programs.open.try_emplace(serial);
        if (inserted) {
            found->second.opened = TickClock::now();
            first = true;
        }
        if (found->second.work.size() < 512u) {
            char item[256];
            std::snprintf(item, sizeof(item), "%s:%016llx/%llu", kind, static_cast<unsigned long long>(program), static_cast<unsigned long long>(groups));
            found->second.work.push_back({item, arguments, std::move(keep)});
        }
        {
            char line[320];
            std::snprintf(line, sizeof(line), "batch %llu queue 0x%x submission %llu %s:%016llx/%llu", static_cast<unsigned long long>(serial), queue, static_cast<unsigned long long>(submission), kind, static_cast<unsigned long long>(program), static_cast<unsigned long long>(groups));
            programs.recent[programs.recentNext++ % programs.recent.size()] = {serial, line};
        }
    }
    if (first) recorder.OnComplete([serial] {
        auto& programs = batchPrograms();
        std::lock_guard lock(programs.mutex);
        programs.open.erase(serial);
    });
}

void noteDetileWork(std::uint64_t records, std::uint64_t pixels, std::uint64_t address) {
    auto& marks = hangMarks();
    std::lock_guard lock(marks.mutex);
    marks.detileRecords = records;
    marks.detilePixels = pixels;
    marks.detileAddress = address;
}

void noteDetileKey(const char* key) {
    auto& marks = hangMarks();
    std::lock_guard lock(marks.mutex);
    marks.detileKey = key;
}

void markHangPhase(const Context& context, Graphics::Recorder& recorder, std::uint32_t phase) {
    if (!hangMarking()) return;
    auto& marks = hangMarks();
    std::uint32_t value = 0;
    std::shared_ptr<Graphics::Buffer> buffer;
    {
        std::lock_guard lock(marks.mutex);
        value = (marks.next << 4u) | phase;
        buffer = marks.buffer;
    }
    if (buffer == nullptr) return;
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    context.Function<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(commands, buffer->Handle(), 8, 4, value);
}

void finishHangMark(const Context& context, VkCommandBuffer commands) {
    static const bool marking = std::getenv("APS5_RECODE_HANG_MARKS") != nullptr;
    if (!marking) return;
    auto& marks = hangMarks();
    std::uint32_t sequence = 0;
    std::shared_ptr<Graphics::Buffer> buffer;
    {
        std::lock_guard lock(marks.mutex);
        sequence = marks.next;
        buffer = marks.buffer;
    }
    if (buffer == nullptr) return;
    context.Function<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(commands, buffer->Handle(), 4, 4, sequence);
}

void markHang(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t hash, std::uint64_t groups, const Resolve::ResolvedDraw& work) {
    static const bool marking = std::getenv("APS5_RECODE_HANG_MARKS") != nullptr;
    if (!marking) return;
    auto& marks = hangMarks();
    std::uint32_t sequence = 0;
    std::vector<std::pair<std::uint32_t, DeviceSpan>> copies;
    {
        std::lock_guard lock(marks.mutex);
        if (marks.buffer == nullptr) {
            marks.buffer = std::make_shared<Graphics::Buffer>(context, 256u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            std::memset(marks.buffer->Bytes().data(), 0, 256u);
            const auto snapshotBytes = static_cast<std::size_t>(HangMarks::Snapshots) * HangMarks::Inputs * HangMarks::InputBytes;
            marks.mirrorCopies = std::make_shared<Graphics::Buffer>(context, snapshotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            std::memset(marks.mirrorCopies->Bytes().data(), 0, snapshotBytes);
            std::thread(watchHangMarks).detach();
        }
        sequence = ++marks.next;
        marks.programs[sequence % HangMarks::Slots] = {hash, groups};
        marks.batches[sequence % HangMarks::Slots] = recorder.OpenBatchSerial();
        auto& snapshot = marks.snapshots[sequence % HangMarks::Snapshots];
        snapshot = {};
        snapshot.known = std::move(knownPaths);
        knownPaths.clear();
        std::uint32_t input = 0;
        for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin && input < HangMarks::Inputs; ++index) {
            const auto& use = work.uses[index];
            if (use.write || use.size == 0u) continue;
            const auto shown = std::min<std::uint64_t>(use.size, HangMarks::InputBytes);
            snapshot.addresses[input] = use.address;
            snapshot.sizes[input] = static_cast<std::uint32_t>(shown);
            auto& core = MemoryCore::Get();
            const auto pieces = core.Written().In(use.address, use.size);
            snapshot.writtenPieces[input] = static_cast<std::uint32_t>(pieces.size());
            for (const auto& piece : pieces) snapshot.writtenSerial[input] = std::max(snapshot.writtenSerial[input], piece.serial);
            snapshot.pageState[input] = static_cast<std::uint32_t>(core.Pages().StateOf(use.address & ~(PageBytes - 1u)));
            snapshot.completed = recorder.CompletedThrough();
            if (Protector::Readable(use.address) && Protector::Readable(use.address + shown - 1u)) std::memcpy(snapshot.guest[input].data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(use.address)), static_cast<std::size_t>(shown));
            if (const auto span = ResidencyService::Get().MirrorSpan(use.address, shown); span && span->handle != 0u) copies.emplace_back(input, *span);
            ++input;
        }
    }
    recorder.Keep(marks.buffer);
    recorder.Keep(marks.mirrorCopies);
    const auto slot = sequence % HangMarks::Snapshots;
    const auto copy = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    for (const auto& [input, span] : copies) {
        const VkBufferCopy region{span.offset, (static_cast<VkDeviceSize>(slot) * HangMarks::Inputs + input) * HangMarks::InputBytes, std::min<VkDeviceSize>(span.bytes, HangMarks::InputBytes)};
        copy(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), marks.mirrorCopies->Handle(), 1, &region);
    }
    context.Function<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(commands, marks.buffer->Handle(), 0, 4, sequence);
}

void noteFaultToken(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::span<const Resolve::ResolvedStage> stages, FaultStage stage, const char* kind, std::uint32_t count, std::uint32_t instances) {
    try {
        if (!writesFaultTokens()) return;
        constexpr std::uint32_t queue = 0;
        auto& ring = FaultTokenRing::Instance();
        const auto token = ring.Claim();
        auto* entry = ring.Mutable(token);
        if (entry == nullptr) return;
        std::uint64_t hashes[2] = {};
        std::uint64_t address = 0;
        std::uint64_t variant = 0;
        for (const auto& one : stages) {
            if (one.program.result == nullptr) continue;
            const auto hash = one.program.result->spirv.ContentHash().low;
            const bool fragment = one.program.stage == ShaderRecompiler::ShaderStage::Fragment;
            hashes[fragment ? 1 : 0] = hash;
            if (variant == 0 || fragment) {
                variant = one.program.result->variantId;
                address = one.program.codeAddress;
            }
        }
        entry->submitSerial = recorder.OpenSerial();
        entry->programAddress = address;
        entry->variantId = variant;
        entry->stage = static_cast<std::uint32_t>(stage);
        entry->argBuffer = 0;
        entry->argOffset = 0;
        entry->argStride = 0;
        entry->argCount = 0;
        std::snprintf(entry->desc, sizeof(entry->desc), "recode %s %08x/%08x c=%u i=%u", kind, static_cast<std::uint32_t>(hashes[0]), static_cast<std::uint32_t>(hashes[1]), count, instances);
        recorder.NoteFaultToken(token);
        std::atomic_ref<FaultToken>(entry->token).store(token, std::memory_order_release);
        if (!recorder.RenderPassOpen()) Graphics::WriteCheckpointMarker(context, commands, token, queue);
        Graphics::WriteNvCheckpointToken(context, commands, token, queue);
    } catch (...) {
    }
}

constexpr std::uint64_t RingBytes = 64ull << 20u;
constexpr std::uint64_t RingZeroBytes = 65536u;
constexpr std::uint64_t DynamicWordsRange = 65536u;
constexpr std::uint32_t DynamicLayoutBit = 0x80000000u;
constexpr std::uint64_t KnownReadableBytes = 32;
constexpr std::uint32_t PoolSets = 2048;
constexpr std::uint32_t PoolBuffers = 16384;
constexpr std::uint32_t StaticPoolSets = 4096;
constexpr std::uint32_t StaticPoolBuffers = 16384;
constexpr std::uint64_t MapBudgetBytes = 256ull << 20u;
constexpr std::uint64_t SpareMapBudgetBytes = 64ull << 20u;
constexpr std::size_t TableImagesBound = 1024;
constexpr std::chrono::milliseconds TableRetirementSweepInterval{16};

bool tableMapDeltaEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_TABLE_MAP_DELTA");
        return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
    }();
    return on;
}

struct MapBuffer {
    std::shared_ptr<Graphics::Buffer> buffer;
    std::uint64_t serial = 0;
    std::uint64_t lastUse = 0;
};

struct LineageMap {
    std::shared_ptr<Graphics::Buffer> buffer;
    std::vector<std::uint32_t> shadow;
    std::uint64_t lastMirrorId = 0;
    std::uint64_t keepSerial = 0;
    std::uint64_t lastUse = 0;
};

struct TableImages {
    static constexpr std::size_t OwnerBlockSize = 64u;
    std::uint64_t lineage = 0;
    std::weak_ptr<const Tables::Mirror> base;
    const Tables::Mirror* basePtr = nullptr;
    std::shared_ptr<const Tables::Mirror> bound;
    std::uint64_t depths = 0;
    std::uint64_t sharedStamp = 0;
    std::uint64_t imagesStamp = 0;
    std::uint64_t retirements = 0;
    std::uint64_t lastUse = 0;
    Tables::ElementIndex index;
    std::vector<Heap::DeferredImage> elements;
    std::vector<std::uint32_t> slots;
    std::vector<Heap::Span> memory;
    std::vector<std::shared_ptr<const void>> owners;
    std::vector<std::shared_ptr<const std::vector<std::shared_ptr<const void>>>> ownerBlocks;
    std::vector<std::shared_ptr<Images::Surface>> records;
    std::vector<const Images::Surface*> indexedRecords;
    std::vector<std::size_t> storagePositions;
    bool reportsStores = false;
    std::vector<std::size_t> depthPositions;
    std::uint64_t feedbackDepth = 0;
    std::uint64_t feedbackStencil = 0;
    std::vector<std::size_t> retiredPositions;
    bool retiredScanAll = false;
    bool hasUnowned = false;
    std::vector<std::uint8_t> overwritten;
};

class TableReaper {
public:
    struct RetiredBatch {
        std::vector<TableImages> tables;
        std::vector<std::shared_ptr<const void>> owners;
        std::vector<std::shared_ptr<Images::Surface>> records;
        std::shared_ptr<const Tables::Mirror> bound;
        std::vector<std::shared_ptr<const Tables::Mirror>> bounds;
    };

    void Enqueue(RetiredBatch&& batch) {
        if (batch.tables.empty() && batch.owners.empty() && batch.records.empty() && batch.bound == nullptr && batch.bounds.empty()) return;
        std::lock_guard lock(mutex);
        if (!started) {
            started = true;
            std::thread([this] { run(); }).detach();
        }
        pending.push_back(std::move(batch));
        if (pending.size() >= 64u) cv.notify_one();
    }

private:
    void run() {
        AgcDriver::DriverDetail::NameDriverThread("rc table reaper");
        for (;;) {
            std::vector<RetiredBatch> local;
            {
                std::unique_lock lock(mutex);
                while (pending.empty()) cv.wait_for(lock, std::chrono::milliseconds(4));
                local.reserve(pending.size());
                while (!pending.empty()) {
                    local.push_back(std::move(pending.front()));
                    pending.pop_front();
                }
            }
        }
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<RetiredBatch> pending;
    bool started = false;
    const bool blocks = Waits::Enabled();
};

TableReaper& tableReaper() {
    static auto* reaper = new TableReaper();
    return *reaper;
}

struct FaultBuffer {
    std::shared_ptr<Graphics::Buffer> buffer;
    std::uint64_t serial = 0;
};

struct KnownWrite {
    std::uint64_t serial = 0;
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::shared_ptr<const std::vector<std::byte>> before;
};

struct BatchedWrites {
    std::mutex mutex;
    std::vector<KnownWrite> writes;
    std::vector<std::uint64_t> inlineAhead;
    std::optional<ResidencyService::InlineReadBack> inlineReadBack;
    bool inlineRecorded = false;
    bool inlineChecked = false;
};

bool inlineReadBackEnabled();
void landWritesAfterBatch(Graphics::Recorder& recorder, std::shared_ptr<BatchedWrites> held);

struct ShapeHandOverKey {
    bool bufferWrite = false;
    bool sameShape = false;
    const char* origin = "";
    std::uint64_t programHash = 0;
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::uint64_t heldBytes = 0;
    std::int64_t delta = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 0;
    std::uint32_t mips = 0;
    std::uint32_t format = 0;
    std::uint32_t dimension = 0;
    std::uint32_t tileMode = 0;
    std::uint32_t pitch = 0;
    std::uint32_t pipeBankXor = 0;
    std::uint32_t heldWidth = 0;
    std::uint32_t heldHeight = 0;
    std::uint32_t heldDepth = 0;
    std::uint32_t heldMips = 0;
    std::uint32_t heldFormat = 0;
    std::uint32_t heldDimension = 0;
    std::uint32_t heldTileMode = 0;
    std::uint32_t heldPitch = 0;
    std::uint32_t heldPipeBankXor = 0;

    bool operator==(const ShapeHandOverKey& other) const {
        return bufferWrite == other.bufferWrite && sameShape == other.sameShape && programHash == other.programHash && address == other.address && bytes == other.bytes && heldBytes == other.heldBytes && delta == other.delta && width == other.width && height == other.height && depth == other.depth && mips == other.mips && format == other.format && dimension == other.dimension && tileMode == other.tileMode && pitch == other.pitch && pipeBankXor == other.pipeBankXor && heldWidth == other.heldWidth && heldHeight == other.heldHeight && heldDepth == other.heldDepth && heldMips == other.heldMips && heldFormat == other.heldFormat && heldDimension == other.heldDimension && heldTileMode == other.heldTileMode && heldPitch == other.heldPitch && heldPipeBankXor == other.heldPipeBankXor && (origin == other.origin || std::strcmp(origin != nullptr ? origin : "", other.origin != nullptr ? other.origin : "") == 0);
    }
};

struct ShapeHandOverKeyHash {
    std::size_t operator()(const ShapeHandOverKey& key) const {
        std::uint64_t hash = key.programHash ^ (key.address * 11400714819323198485ull) ^ (key.bytes * 14029467366897019727ull);
        hash ^= (static_cast<std::uint64_t>(key.width) << 32u) | key.height;
        hash ^= (static_cast<std::uint64_t>(key.heldWidth) << 32u) | key.heldHeight;
        hash ^= (static_cast<std::uint64_t>(key.format) << 16u) | key.heldFormat;
        hash ^= (static_cast<std::uint64_t>(key.bufferWrite) << 1u) | static_cast<std::uint64_t>(key.sameShape);
        return static_cast<std::size_t>(hash ^ (hash >> 32u));
    }
};

struct WriteBackAskKey {
    bool hasAsk = false;
    bool writes = false;
    const char* origin = "";
    std::uint64_t programHash = 0;
    std::int64_t delta = 0;
    std::uint64_t askBytes = 0;
    std::uint64_t recBytes = 0;
    std::uint32_t recWidth = 0;
    std::uint32_t recHeight = 0;
    std::uint32_t recMips = 0;
    std::uint32_t recFormat = 0;
    std::uint32_t askWidth = 0;
    std::uint32_t askHeight = 0;
    std::uint32_t askMips = 0;
    std::uint32_t askFormat = 0;

    bool operator==(const WriteBackAskKey& other) const {
        return hasAsk == other.hasAsk && writes == other.writes && programHash == other.programHash && delta == other.delta && askBytes == other.askBytes && recBytes == other.recBytes && recWidth == other.recWidth && recHeight == other.recHeight && recMips == other.recMips && recFormat == other.recFormat && askWidth == other.askWidth && askHeight == other.askHeight && askMips == other.askMips && askFormat == other.askFormat && (origin == other.origin || std::strcmp(origin != nullptr ? origin : "", other.origin != nullptr ? other.origin : "") == 0);
    }
};

struct WriteBackAskKeyHash {
    std::size_t operator()(const WriteBackAskKey& key) const {
        std::uint64_t hash = key.programHash ^ (key.recBytes * 11400714819323198485ull) ^ (key.askBytes * 14029467366897019727ull);
        hash ^= static_cast<std::uint64_t>(key.delta);
        hash ^= (static_cast<std::uint64_t>(key.recWidth) << 32u) | key.recHeight;
        hash ^= (static_cast<std::uint64_t>(key.askWidth) << 32u) | key.askHeight;
        hash ^= (static_cast<std::uint64_t>(key.recFormat) << 16u) | key.askFormat;
        hash ^= (static_cast<std::uint64_t>(key.hasAsk) << 1u) | static_cast<std::uint64_t>(key.writes);
        return static_cast<std::size_t>(hash ^ (hash >> 32u));
    }
};

struct Totals {
    std::uint64_t recorded = 0;
    std::uint64_t refused = 0;
    std::uint64_t existing = 0;
    std::uint64_t linearStores = 0;
    std::uint64_t indirect = 0;
    std::uint64_t snapshotArguments = 0;
    std::uint64_t checkedArguments = 0;
    std::uint64_t pools = 0;
    std::uint64_t mapHits = 0;
    std::uint64_t mapUploads = 0;
    std::uint64_t mapUploadBytes = 0;
    std::uint64_t mapRetired = 0;
    std::uint64_t tableImageHits = 0;
    std::uint64_t tableImageBuilds = 0;
    std::uint64_t tableImageRebased = 0;
    std::uint64_t tableImageRebasedKept = 0;
    std::uint64_t tableImageRebasedChanged = 0;
    std::uint64_t tableImageStaleTouched = 0;
    std::uint64_t tableImageStaleUnbound = 0;
    std::uint64_t tableImageWhole = 0;
    std::uint64_t tableImageBinds = 0;
    std::uint64_t tableImageRefreshes = 0;
    std::uint64_t tableImageDepthKept = 0;
    std::uint64_t tableImageRetired = 0;
    std::uint64_t tableImageEntriesDropped = 0;
    std::uint64_t compressedAliases = 0;
    std::uint64_t surfaceFailures = 0;
    std::uint64_t faultReads = 0;
    std::uint64_t batchMoves = 0;
    std::uint64_t passesBegun = 0;
    std::uint64_t passesContinued = 0;
    std::uint64_t passFeedback = 0;
    std::array<std::uint64_t, Graphics::PassBreakCount> passBreaks{};
    std::uint64_t forcedIncomplete = 0;
    std::uint64_t forcedStores = 0;
    std::uint64_t forcedIndirect = 0;
    std::uint64_t forcedCount = 0;
    std::uint64_t deferredReads = 0;
    std::uint64_t targetMemoHits = 0;
    std::uint64_t targetMemoMisses = 0;
    std::array<std::uint64_t, 8> targetMemoRefusals{};
    std::uint64_t residencyLands = 0;
    std::uint64_t landingsJoined = 0;
    std::uint64_t quietDecodeReads = 0;
    std::uint64_t storeFlushNanoseconds = 0;
    std::uint64_t decodeReadNanoseconds = 0;
    std::uint64_t compareFlushNanoseconds = 0;
    std::uint64_t lockedDecodeReads = 0;
    std::uint64_t faults = 0;
    std::uint64_t unmappedFaults = 0;
    std::uint64_t faultPages = 0;
    std::uint64_t writtenRanges = 0;
    std::uint64_t writtenLate = 0;
    std::uint64_t ownedBytes = 0;
    std::uint64_t openLandedBytes = 0;
    std::uint64_t mirrorWriteBytes = 0;
    std::uint64_t mirrorArguments = 0;
    std::uint64_t patchedArguments = 0;
    std::uint64_t depthWriterHandOvers = 0;
    std::uint64_t drawLockNanoseconds = 0;
    std::uint64_t drawBodyNanoseconds = 0;
    std::uint64_t drawLandingNanoseconds = 0;
    std::array<std::uint64_t, 9> recordSplit{};
    std::array<std::uint64_t, 3> preSplit{};
    std::array<std::uint64_t, 6> dispatchSplit{};
    std::array<std::uint64_t, 8> hotSplit{};
    std::array<std::uint64_t, 4> tableSplit{};
    std::array<std::uint64_t, 4> knownSplit{};
    std::array<std::uint64_t, 4> serveSub{};
    std::array<std::uint64_t, 4> rebindSub{};
    std::array<std::uint64_t, 4> dispatchPreSplit{};
    std::unordered_map<std::string, std::uint64_t> sampledCreations;
    std::unordered_map<ShapeHandOverKey, std::uint64_t, ShapeHandOverKeyHash> shapeHandOvers;
    std::uint64_t shadowsMade = 0;
    std::uint64_t shadowRecordBytes = 0;
    std::uint64_t shadowOverlapBytes = 0;
    std::uint64_t shadowsWhole = 0;
    std::uint64_t shadowsClobbered = 0;
    std::uint64_t shadowClobberedBytes = 0;
    std::array<std::uint64_t, 3> shadowFlushes{};
    std::array<std::uint64_t, 3> shadowFlushRecordBytes{};
    std::array<std::uint64_t, 3> shadowFlushLiveBytes{};
    std::uint64_t pendingGhostsDeferred = 0;
    std::uint64_t pendingGhostsDropped = 0;
    std::uint64_t pendingGhostsFlushed = 0;
    std::uint64_t pendingGhostsSavedBytes = 0;
    std::uint64_t pendingGhostsFlushedBytes = 0;
    std::array<std::uint64_t, 7> pendingGhostsFlushCount{};
    std::array<std::uint64_t, 7> pendingGhostsFlushBytes{};
    std::unordered_map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> pendingGhostsUnattributedPrograms;
    std::uint64_t meshDraws = 0;
    std::uint64_t tessellationDraws = 0;
    std::uint64_t meshEmpty = 0;
    std::uint64_t edgeSnapshotBytes = 0;
    std::uint64_t edgeDiffBytes = 0;
    std::uint64_t writtenOverflows = 0;
    std::uint64_t writtenOnImports = 0;
    std::uint64_t importSwitches = 0;
    std::uint64_t writtenSwitches = 0;
    std::uint64_t storageWrites = 0;
    std::uint64_t drawStorageWrites = 0;
    std::uint64_t switchBytes = 0;
    std::uint64_t switchRefused = 0;
    std::uint64_t nanoseconds = 0;
    std::uint64_t dispatches = 0;
    std::uint64_t dispatchExisting = 0;
    std::uint64_t dispatchNanoseconds = 0;
    std::uint64_t pipelineWaits = 0;
    std::uint64_t pipelinesParked = 0;
    std::uint64_t indexRangesClamped = 0;
    std::uint64_t tableRetirementFullSweeps = 0;
    std::uint64_t tableWholeNew = 0;
    std::uint64_t tableWholeDepth = 0;
    std::uint64_t tableDepthRefreshes = 0;
    std::uint64_t tableDepthRebinds = 0;
    std::uint64_t pipelineWaitNanoseconds = 0;
    std::uint64_t surfaceNanoseconds = 0;
    std::uint64_t targetNanoseconds = 0;
    std::uint64_t targetColorNanoseconds = 0;
    std::uint64_t targetDepthNanoseconds = 0;
    std::uint64_t targetDrainNanoseconds = 0;
    std::uint64_t graphicsPipelineNanoseconds = 0;
    std::uint64_t uploadNanoseconds = 0;
    std::uint64_t knownServed = 0;
    std::uint64_t knownMapped = 0;
    std::uint64_t knownPaged = 0;
    std::uint64_t knownCopied = 0;
    std::uint64_t knownDirtyCopies = 0;
    std::uint64_t knownPointers = 0;
    std::uint64_t knownRefused = 0;
    std::uint64_t knownPrefixes = 0;
    std::uint64_t importExtensions = 0;
    std::uint64_t knownSwitches = 0;
    std::uint64_t knownSkipped = 0;
    std::uint64_t knownWritten = 0;
    std::uint64_t knownWriteLookups = 0;
    std::uint64_t knownWriteNotesSkipped = 0;
    std::uint64_t readShapesKept = 0;
    std::uint64_t readShapesRetiredOnWrite = 0;
    std::uint64_t readSizesKeptOverWrites = 0;
    std::uint64_t readOffsetsKeptOverWrites = 0;
    std::uint64_t sameBackingSeveral = 0;
    std::uint64_t newerOverlapping = 0;
    std::uint64_t wideWritesKept = 0;
    std::uint64_t floatsZeroed = 0;
    std::uint64_t knownWriteBytes = 0;
    std::uint64_t copyBacks = 0;
    std::uint64_t copyBackBytes = 0;
    std::uint64_t copyBackCovered = 0;
    std::uint64_t importsReturned = 0;
    std::uint64_t residencyRefreshes = 0;
    std::uint64_t refreshKeptPages = 0;
    std::uint64_t recordWrites = 0;
    std::uint64_t recordTargetDraws = 0;
    std::uint64_t recordSampled = 0;
    std::uint64_t sampledMemoHits = 0;
    std::uint64_t storageMemoHits = 0;
    std::array<std::uint64_t, 9> storageMemoMisses{};
    std::array<std::uint64_t, 5> storageSplit{};
    std::array<std::uint64_t, 6> ownedSplit{};
    std::array<std::uint64_t, 6> ownedCounts{};
    std::array<std::uint64_t, 4> sampledCreatedBy{};
    std::uint64_t tableOverwrittenKept = 0;
    std::uint64_t tableOverwrittenRevived = 0;
    std::uint64_t tableOverwrittenSkipped = 0;
    std::uint64_t tableOverwrittenWoken = 0;
    std::uint64_t overwrittenShapesKept = 0;
    std::uint64_t overwrittenShapesDropped = 0;
    std::uint64_t directWrites = 0;
    std::uint64_t writeBacks = 0;
    std::uint64_t writeBackBytes = 0;
    std::unordered_map<WriteBackAskKey, std::pair<std::uint64_t, std::uint64_t>, WriteBackAskKeyHash> writeBacksByAsk;
    std::uint64_t writeBackRefusals = 0;
    std::uint64_t shapesHandedOver = 0;
    std::uint64_t shapesReplaced = 0;
    std::uint64_t shapesKeptForLayers = 0;
    std::uint64_t shapesKeptCpuContent = 0;
    std::uint64_t shapesKeptChanged = 0;
    std::uint64_t shapesKeptPartial = 0;
    std::uint64_t writtenBackUnderLive = 0;
    std::uint64_t ownRecordsRestamped = 0;
    std::uint64_t writeBackSelfRestamps = 0;
    std::uint64_t writeBackNewerRestamps = 0;
    std::uint64_t olderWrittenBackFirst = 0;
    std::uint64_t targetsKeptForReads = 0;
    std::uint64_t colourKeptOverDepth = 0;
    std::uint64_t shapesReadFirst = 0;
    std::uint64_t recordsStartedCleared = 0;
    std::uint64_t layerTargets = 0;
    std::uint64_t depthRecordDraws = 0;
    std::uint64_t writeBacksUnserved = 0;
    std::uint64_t depthBufferReads = 0;
    std::uint64_t depthWriteBacks = 0;
    std::uint64_t depthWriteBackRefusals = 0;
    std::uint64_t depthSeeds = 0;
    std::uint64_t depthSeedRefusals = 0;
    std::uint64_t depthHtileClears = 0;
    std::uint64_t depthHtileOther = 0;
    std::uint64_t depthReseeds = 0;
    std::uint64_t depthSupersedeSeeds = 0;
    std::uint64_t depthGpuHtileClears = 0;
    std::uint64_t depthGpuHtileRefusals = 0;
    std::uint64_t depthHtileExpanded = 0;
    std::uint64_t depthHtileExpandRefusals = 0;
    std::uint64_t metadataClears = 0;
    std::uint64_t surfacesPromoted = 0;
    std::array<std::uint64_t, 6> surfacesPromotedBy{};
    std::uint64_t depthRecordsSampled = 0;
    std::uint64_t depthArraysSampled = 0;
    std::uint64_t depthLayersSampled = 0;
    std::uint64_t depthArrayGathers = 0;
    std::uint64_t recordsRefreshed = 0;
    std::uint64_t layersAbsorbed = 0;
    std::uint64_t layersAbsorbedOverChanges = 0;
    std::uint64_t staleShapes = 0;
    std::uint64_t readerWriteBacks = 0;
    std::uint64_t readerWriteBackBytes = 0;
    std::uint64_t readerWriteBackRefusals = 0;
    std::uint64_t readerStale = 0;
    std::uint64_t writerHandOvers = 0;
    std::uint64_t recordRangesNoted = 0;
    std::uint64_t sampledRecordsCreated = 0;
    std::uint64_t zeroedChains = 0;
    std::uint64_t recordTargetRefusals = 0;
    std::uint64_t indirectDispatches = 0;
    std::uint64_t dispatchesOverlapped = 0;
    std::uint64_t dispatchesAfterOther = 0;
    std::uint64_t dispatchesInConflict = 0;
    std::uint64_t gdsBindings = 0;
    std::uint64_t knownGpuWritten = 0;
    std::uint64_t knownPendingOverlays = 0;
    std::uint64_t knownPendingPieces = 0;
    std::uint64_t knownPendingFromGuest = 0;
    std::uint64_t knownPendingCopyRefused = 0;
    std::uint64_t inputsWritten = 0;
    std::uint64_t inputsCopied = 0;
    std::uint64_t inputsMirrored = 0;
    std::uint64_t storageRecordsSeeded = 0;
    std::uint64_t poisonedRecords = 0;
    std::uint64_t inputsAliased = 0;
    std::uint64_t inputsMerged = 0;
    std::map<std::string, std::uint64_t> reasons;
    std::map<std::string, std::uint64_t> dropSources;
    std::map<std::string, std::uint64_t> overwrittenDropSources;
    std::map<std::string, std::uint64_t> foreignOverlaps;
    std::uint64_t foreignOverlapLines = 0;
};

std::uint64_t elapsed(TickClock::time_point from) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(TickClock::now() - from).count());
}

bool splitTimersEnabled() {
    static const bool enabled = std::getenv("APS5_RECODE_SPLIT_TIMERS") != nullptr;
    return enabled;
}

bool mergesPasses() {
    static const bool merges = std::getenv("APS5_RECODE_NO_PASS_MERGE") == nullptr;
    return merges;
}

bool memoizesTargets() {
    static const bool memoizes = std::getenv("APS5_RECODE_NO_TARGET_MEMO") == nullptr;
    return memoizes;
}

struct TargetMemo {
    bool valid = false;
    std::uint64_t recorder = 0;
    std::uint64_t generation = 0;
    std::uint64_t epoch = 0;
    std::uint64_t proof = 0;
    std::uint64_t pending = 0;
    std::uint64_t depthSerial = 0;
    std::uint64_t depthReleased = 0;
    std::vector<Graphics::ColorTarget> colors;
    std::vector<std::weak_ptr<Graphics::StorageTexture>> residents;
    std::vector<std::uint64_t> versions;
    std::vector<VkImageView> views;
    std::optional<Graphics::DepthTarget> depth;
    bool depthWrite = false;
    bool stencilTest = false;
    bool stencilWritten = false;
    VkImageView depthView = VK_NULL_HANDLE;
};

struct RecordTargetMemo {
    bool valid = false;
    std::uint64_t recorder = 0;
    std::uint64_t generation = 0;
    std::uint64_t surfaceRetirements = 0;
    std::uint64_t depthGeneration = 0;
    std::vector<Graphics::ColorTarget> colors;
    std::vector<std::shared_ptr<Images::Surface>> targetRecords;
    std::vector<VkImageView> views;
    std::optional<Graphics::DepthTarget> depth;
    bool depthWrite = false;
    bool stencilTest = false;
    bool stencilWritten = false;
    std::shared_ptr<Images::DepthRecord> depthRecord;
    VkImageView depthView = VK_NULL_HANDLE;
};

struct CrossPassTargetMemo {
    bool valid = false;
    bool hasMetadata = false;
    std::uint64_t fingerprint = 0;
    std::uint64_t surfaceRetirements = 0;
    std::uint64_t depthGeneration = 0;
    std::uint64_t frame = 0;
    std::vector<Graphics::ColorTarget> colors;
    std::vector<std::shared_ptr<Images::Surface>> targetRecords;
    std::vector<VkImageView> views;
    std::optional<Graphics::DepthTarget> depth;
    std::shared_ptr<Images::DepthRecord> depthRecord;
    VkImageView depthView = VK_NULL_HANDLE;
};

std::uint64_t crossPassTargetFingerprint(const Graphics::State& state) {
    std::uint64_t hash = state.colors.size() * 11400714819323198485ull;
    if (!state.colors.empty()) hash ^= state.colors[0].address * 14029467366897019727ull;
    if (state.depth) {
        hash ^= state.depth->address * 1609587929392839161ull;
        hash ^= state.depth->htileAddress * 9650029242287828579ull;
    }
    return hash;
}

bool servesFaultPages() {
    static const bool serves = std::getenv("APS5_RECODE_NO_FAULT_SERVE") == nullptr;
    return serves;
}

bool overlapsDispatches() {
    static const bool overlaps = std::getenv("APS5_RECODE_NO_DISPATCH_OVERLAP") == nullptr;
    return overlaps;
}

constexpr std::uint32_t DispatchRunKey = 1u;
constexpr std::size_t RunAccessLimit = 512u;

void mergeRunAccesses(std::vector<Graphics::Recorder::RunAccess>& accesses) {
    std::sort(accesses.begin(), accesses.end(), [](const auto& left, const auto& right) { return left[2] != right[2] ? left[2] < right[2] : left[0] < right[0]; });
    std::size_t out = 0;
    for (std::size_t index = 0; index < accesses.size(); ++index) {
        const auto& access = accesses[index];
        if (out != 0u && accesses[out - 1u][2] == access[2] && access[0] <= accesses[out - 1u][1]) {
            accesses[out - 1u][1] = std::max(accesses[out - 1u][1], access[1]);
            continue;
        }
        accesses[out++] = access;
    }
    accesses.resize(out);
    std::size_t begin = 0;
    out = 0;
    while (begin < accesses.size()) {
        auto end = begin + 1u;
        while (end < accesses.size() && accesses[end][2] == accesses[begin][2]) ++end;
        if (end - begin > RunAccessLimit) {
            auto box = accesses[begin];
            for (auto index = begin + 1u; index < end; ++index) box[1] = std::max(box[1], accesses[index][1]);
            accesses[out++] = box;
        } else {
            for (auto index = begin; index < end; ++index) accesses[out++] = accesses[index];
        }
        begin = end;
    }
    accesses.resize(out);
}

bool servesKnownPrefixes() {
    static const bool serves = std::getenv("APS5_RECODE_NO_KNOWN_PREFIX") == nullptr;
    return serves;
}


std::mutex shapeNoteMutex;
std::set<std::string> shapeNotePairs;

bool firstShapePair(const Images::SurfaceKey& asked, const Images::SurfaceKey& held) {
    char pair[160];
    std::snprintf(pair, sizeof(pair), "%ux%u/%u/%u/%u/%u-%ux%u/%u/%u/%u/%u", asked.width, asked.height, asked.depth, asked.mips, asked.format, asked.dimension, held.width, held.height, held.depth, held.mips, held.format, held.dimension);
    std::lock_guard lock(shapeNoteMutex);
    if (shapeNotePairs.size() >= 64u) return false;
    return shapeNotePairs.insert(pair).second;
}

const std::uint64_t OutputProbeLimitBytes = [] {
    const char* value = std::getenv("APS5_RECODE_PROBE_LIMIT_MIB");
    return (value != nullptr && *value != '\0' ? std::max<std::uint64_t>(std::strtoull(value, nullptr, 10), 1u) : 4ull) << 20u;
}();
constexpr std::uint32_t OutputProbePrints = 6;

bool probesOutput(std::uint64_t codeAddress) {
    static const char* list = std::getenv("APS5_RECODE_PROBE_OUTPUT");
    return list != nullptr && *list != '\0' && Downgrades::Active() && Downgrades::ListedHash(list, Downgrades::ProgramHash(codeAddress));
}

bool probesInputs() {
    static const bool inputs = [] {
        const char* value = std::getenv("APS5_RECODE_PROBE_INPUTS");
        return value != nullptr && *value != '\0' && *value != '0';
    }();
    return inputs;
}

bool outputProbeDue(std::uint64_t codeAddress) {
    static std::mutex mutex;
    static std::unordered_map<std::uint64_t, std::pair<std::uint64_t, std::uint32_t>> seen;
    static const auto started = TickClock::now();
    static const std::uint64_t after = [] {
        const char* value = std::getenv("APS5_RECODE_PROBE_AFTER");
        return value != nullptr ? static_cast<std::uint64_t>(std::max(std::atoi(value), 0)) : std::uint64_t{80};
    }();
    if (static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(TickClock::now() - started).count()) < after) return false;
    static const std::uint32_t prints = [] {
        const char* value = std::getenv("APS5_RECODE_PROBE_PRINTS");
        return value != nullptr ? static_cast<std::uint32_t>(std::max(std::atoi(value), 1)) : OutputProbePrints;
    }();
    std::lock_guard lock(mutex);
    auto& entry = seen[codeAddress];
    if (entry.second >= prints) return false;
    ++entry.second;
    return true;
}

void printOutput(std::uint64_t codeAddress, const char* route, std::uint64_t address, std::span<const std::byte> bytes) {
    std::uint64_t nonZero = 0;
    std::uint64_t sum = 0;
    std::uint32_t orAll = 0;
    std::array<std::uint64_t, 16> bits{};
    const auto words = bytes.size() / sizeof(std::uint32_t);
    for (std::size_t index = 0; index < words; ++index) {
        std::uint32_t word = 0;
        std::memcpy(&word, bytes.data() + index * sizeof(word), sizeof(word));
        if (word == 0u) continue;
        ++nonZero;
        sum += word;
        orAll |= word;
        for (std::uint32_t bit = 0; bit < bits.size(); ++bit) bits[bit] += (word >> bit) & 1u;
    }
    std::string line;
    char text[160];
    std::snprintf(text, sizeof(text), "[recode-output] %016llx %s 0x%llx+0x%llx: %llu of %llu words non-zero, sum 0x%llx, or 0x%08x, bits", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), route, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes.size()), static_cast<unsigned long long>(nonZero), static_cast<unsigned long long>(words), static_cast<unsigned long long>(sum), orAll);
    line = text;
    for (const auto count : bits) line += " " + std::to_string(count);
    if (probesInputs()) {
        line += ", first";
        for (std::size_t index = 0; index < std::min<std::size_t>(words, 8u); ++index) {
            std::uint32_t word = 0;
            std::memcpy(&word, bytes.data() + index * sizeof(word), sizeof(word));
            std::snprintf(text, sizeof(text), " %08x", word);
            line += text;
        }
        static const std::uint64_t sampled = [] {
            const char* value = std::getenv("APS5_RECODE_PROBE_OFFSET");
            return value != nullptr ? std::strtoull(value, nullptr, 16) : ~0ull;
        }();
        if (sampled != ~0ull && sampled + 8u * sizeof(std::uint32_t) <= bytes.size()) {
            std::snprintf(text, sizeof(text), ", at +%llx", static_cast<unsigned long long>(sampled));
            line += text;
            for (std::size_t index = 0; index < 8u; ++index) {
                std::uint32_t word = 0;
                std::memcpy(&word, bytes.data() + sampled + index * sizeof(word), sizeof(word));
                std::snprintf(text, sizeof(text), " %08x", word);
                line += text;
            }
        }
        line += ", non-zero";
        std::uint32_t shown = 0;
        for (std::size_t index = 0; index < words && shown < 8u; ++index) {
            std::uint32_t word = 0;
            std::memcpy(&word, bytes.data() + index * sizeof(word), sizeof(word));
            if (word == 0u) continue;
            std::snprintf(text, sizeof(text), " +%zx:%08x", index * sizeof(word), word);
            line += text;
            ++shown;
        }
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    static const std::uint64_t dumpBytes = [] {
        const char* value = std::getenv("APS5_RECODE_PROBE_DUMP_BYTES");
        return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
    }();
    if (static const char* folder = std::getenv("APS5_RECODE_PROBE_DUMP"); folder != nullptr && *folder != '\0' && (dumpBytes == 0u || bytes.size() == dumpBytes)) {
        static std::atomic<std::uint32_t> dumps{0};
        static const std::uint32_t dumpCount = [] {
            const char* value = std::getenv("APS5_RECODE_PROBE_DUMP_COUNT");
            return value != nullptr ? static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10)) : 60u;
        }();
        if (const auto number = dumps.fetch_add(1, std::memory_order_relaxed); number < dumpCount) {
            char name[512];
            std::snprintf(name, sizeof(name), "%s/%04u-%016llx-%s-%llx.bin", folder, number, static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), route, static_cast<unsigned long long>(address));
            if (auto* file = std::fopen(name, "wb"); file != nullptr) {
                std::fwrite(bytes.data(), 1, bytes.size(), file);
                std::fclose(file);
            }
        }
    }
}
std::atomic<std::uint64_t> recordedFills{0};
std::atomic<std::uint64_t> recordedCopies{0};

std::atomic<std::uint64_t> flipsFromNewRecords{0};
std::atomic<std::uint64_t> flipsFromOldRecords{0};
std::atomic<std::uint64_t> flipsWithoutRecords{0};
std::atomic<std::uint32_t> flipNotes{0};
std::atomic<std::uint32_t> flipMemoryNotes{0};
std::atomic<std::uint64_t> sampleDumpsLanded{0};
std::atomic<std::uint64_t> storesToMirror{0};
std::atomic<std::uint64_t> storesBesideMirror{0};
std::atomic<std::uint64_t> storesAtOnce{0};
std::atomic<std::uint64_t> copiesInMirror{0};
std::atomic<std::uint64_t> copiesBesideMirror{0};
std::atomic<std::uint64_t> storesThroughImports{0};
std::atomic<std::uint64_t> storesRewrittenByCpu{0};std::atomic<std::uint64_t> storeLandings{0};
std::atomic<std::uint64_t> storeLandingNanoseconds{0};
std::atomic<std::uint64_t> storeLandingMaxNanoseconds{0};

bool minOneInstance() {
    static const bool forced = std::getenv("APS5_RECODE_INDIRECT_MIN_ONE_INSTANCE") != nullptr;
    return forced;
}

bool indirectCountGuardEnabled() {
    static const bool enabled = [] {
        if (std::getenv("APS5_RECODE_NO_INDIRECT_COUNT_GUARD") != nullptr) return false;
        const char* value = std::getenv("APS5_RECODE_INDIRECT_COUNT_GUARD");
        return value != nullptr && *value != '\0' && *value != '0';
    }();
    return enabled;
}

bool argumentCensusOn() {
    static const bool on = std::getenv("APS5_RECODE_ARGUMENT_CENSUS") != nullptr;
    return on;
}

struct ArgumentTally {
    std::uint64_t draws = 0;
    std::uint64_t noCount = 0;
    std::uint64_t noElements = 0;
    std::uint64_t noInstances = 0;
    std::uint64_t elements = 0;
};

std::mutex existingPacketMutex;
std::map<std::uint64_t, std::uint64_t> existingPackets;

void printExistingPackets() {
    std::lock_guard lock(existingPacketMutex);
    if (existingPackets.empty()) return;
    std::string line = "[recode-packets] packets through the existing packet loop since the last line:";
    for (const auto& [key, count] : existingPackets) {
        char text[64];
        std::snprintf(text, sizeof(text), " q%llx:0x%02llx %llu", static_cast<unsigned long long>(key >> 32u), static_cast<unsigned long long>((key >> 8u) & 0xffu), static_cast<unsigned long long>(count));
        line += text;
    }
    char totals[320];
    std::snprintf(totals, sizeof(totals), "; recode stores into the mirror %llu, outside it %llu, at once (nothing in flight) %llu; copies in the mirror %llu, outside it %llu; occlusion dumps %llu (whole run)", static_cast<unsigned long long>(storesToMirror.load()), static_cast<unsigned long long>(storesBesideMirror.load()), static_cast<unsigned long long>(storesAtOnce.load()), static_cast<unsigned long long>(copiesInMirror.load()), static_cast<unsigned long long>(copiesBesideMirror.load()), static_cast<unsigned long long>(sampleDumpsLanded.load()));
    line += totals;
    line += "; " + LabelImports::Line() + " (" + std::to_string(storesThroughImports.load()) + " stores through them, " + std::to_string(storesRewrittenByCpu.load()) + " rewritten by the CPU before their batch landed)";
    const auto landed = storeLandings.exchange(0);
    const auto landedNanoseconds = storeLandingNanoseconds.exchange(0);
    const auto landedMax = storeLandingMaxNanoseconds.exchange(0);
    if (landed != 0u) {
        char delay[160];
        std::snprintf(delay, sizeof(delay), "; store landings since the last line %llu, %.1f us average and %.1f ms longest from recording to landing", static_cast<unsigned long long>(landed), static_cast<double>(landedNanoseconds) / static_cast<double>(landed) / 1e3, static_cast<double>(landedMax) / 1e6);
        line += delay;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    existingPackets.clear();
}

std::mutex argumentCensusMutex;
std::map<std::uint64_t, ArgumentTally> argumentCensus;

void noteArgumentCensus(std::uint64_t codeAddress, std::uint32_t elements, std::uint32_t instances, std::uint32_t count) {
    std::lock_guard lock(argumentCensusMutex);
    auto& tally = argumentCensus[codeAddress];
    tally.draws++;
    if (count == 0u) tally.noCount++;
    else if (elements == 0u) tally.noElements++;
    else if (instances == 0u) tally.noInstances++;
    else tally.elements += static_cast<std::uint64_t>(elements) * instances;
}

void printArgumentCensus() {
    if (!argumentCensusOn()) return;
    std::lock_guard lock(argumentCensusMutex);
    for (const auto& [code, tally] : argumentCensus) std::fprintf(stderr, "[recode-argument-census] %016llx indirect draws %llu: no count %llu, no elements %llu, no instances %llu, drawn elements x instances %llu\n", static_cast<unsigned long long>(Downgrades::ProgramHash(code)), static_cast<unsigned long long>(tally.draws), static_cast<unsigned long long>(tally.noCount), static_cast<unsigned long long>(tally.noElements), static_cast<unsigned long long>(tally.noInstances), static_cast<unsigned long long>(tally.elements));
    argumentCensus.clear();
}
std::atomic<std::uint64_t> flipsPresentedFromRecords{0};
std::atomic<std::uint64_t> presentCatchUpTimeouts{0};

bool tracesFlips() {
    static const bool traces = std::getenv("APS5_RECODE_TRACE_FLIPS") != nullptr;
    return traces;
}

struct FlipTrace {
    std::mutex mutex;
    std::set<std::uint64_t> displays;
    std::map<std::uint64_t, std::pair<const void*, std::string>> drawn;
    std::uint32_t lines = 0;
};

FlipTrace& flipTrace() {
    static FlipTrace trace;
    return trace;
}

void noteFlipTraceDraw(const void* record, std::uint64_t address, std::uint64_t program, std::uint32_t queue, std::uint64_t submission) {
    if (!tracesFlips()) return;
    auto& trace = flipTrace();
    std::lock_guard lock(trace.mutex);
    if (!trace.displays.contains(address)) return;
    auto& [last, programs] = trace.drawn[address];
    if (last != record) {
        char text[48];
        std::snprintf(text, sizeof(text), " [record %p]", record);
        programs += text;
        last = record;
    }
    char text[48];
    std::snprintf(text, sizeof(text), " %08llx@%x/%llu", static_cast<unsigned long long>(program >> 32u), queue, static_cast<unsigned long long>(submission));
    if (programs.size() < 600u) programs += text;
}

void noteFlipTracePresent(const void* record, std::uint64_t address) {
    if (!tracesFlips()) return;
    auto& trace = flipTrace();
    std::lock_guard lock(trace.mutex);
    trace.displays.insert(address);
    auto& [last, programs] = trace.drawn[address];
    static const auto started = TickClock::now();
    if (trace.lines++ < 3000u) std::fprintf(stderr, "[recode-flip-trace] %.3f s 0x%llx record %p%s drew:%s\n", static_cast<double>(elapsed(started)) / 1e9, static_cast<unsigned long long>(address), record, last != nullptr && last != record ? " (other record than the draws)" : "", programs.empty() ? " nothing" : programs.c_str());
    programs.clear();
    last = record;
}

struct BatchLandings {
    std::atomic<std::uint64_t> pending{0};
    std::atomic<std::uint64_t> scheduled{0};
    std::atomic<std::uint64_t> ran{0};
    std::atomic<std::uint64_t> landedBytes{0};
    std::atomic<std::uint64_t> retried{0};
    std::mutex retryMutex;
    std::vector<KnownWrite> retry;
};

BatchLandings& batchLandings() {
    static auto& landings = *new BatchLandings();
    return landings;
}

bool landsInCompletions() {
    static const bool lands = [] {
        const char* value = std::getenv("APS5_RECODE_BATCH_LANDINGS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return lands && Mirror::WritesEnabled() && ResidencyService::Get().ReadsOffGpuMutex();
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> buildLandingRanges(const std::vector<KnownWrite>& writes, const std::vector<std::uint64_t>& ahead) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    ranges.reserve(writes.size() + ahead.size());
    for (const auto& written : writes) ranges.emplace_back(written.address, written.bytes);
    for (const auto page : ahead) {
        if (!ranges.empty() && ranges.back().first + ranges.back().second == page) ranges.back().second += PageBytes;
        else ranges.emplace_back(page, PageBytes);
    }
    return ranges;
}

void applyLandedMirrorPieces(const std::vector<KnownWrite>& writes, const std::vector<std::uint64_t>& ahead, std::span<const MemoryCore::MirrorPiece> pieces) {
    auto& landings = batchLandings();
    auto& core = MemoryCore::Get();
    for (const auto& written : writes) {
        const MemoryCore::MirrorPiece* single = nullptr;
        for (const auto& piece : pieces) {
            if (piece.address <= written.address && piece.address + piece.bytes.size() >= written.address + written.bytes) {
                single = &piece;
                break;
            }
        }
        if (single != nullptr) {
            core.LandDiff(written.address, *written.before, single->bytes.subspan(static_cast<std::size_t>(written.address - single->address), static_cast<std::size_t>(written.bytes)), written.serial);
            landings.landedBytes.fetch_add(written.bytes, std::memory_order_relaxed);
            continue;
        }
        std::vector<std::byte> after(static_cast<std::size_t>(written.bytes));
        std::uint64_t covered = 0;
        for (const auto& piece : pieces) {
            const auto begin = std::max(piece.address, written.address);
            const auto end = std::min(piece.address + piece.bytes.size(), written.address + written.bytes);
            if (begin >= end) continue;
            std::memcpy(after.data() + (begin - written.address), piece.bytes.data() + (begin - piece.address), static_cast<std::size_t>(end - begin));
            covered += end - begin;
        }
        if (covered < written.bytes) {
            std::lock_guard lock(landings.retryMutex);
            landings.retry.push_back(written);
            landings.retried.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        core.LandDiff(written.address, *written.before, after, written.serial);
        landings.landedBytes.fetch_add(written.bytes, std::memory_order_relaxed);
    }
    if (!ahead.empty() && !pieces.empty()) core.ApplyLandAhead(ahead, pieces);
    landings.ran.fetch_add(1, std::memory_order_relaxed);
}

void applyLandedPieces(const std::vector<KnownWrite>& writes, const std::vector<std::uint64_t>& ahead, std::span<const PendingUpload> pieces) {
    std::vector<MemoryCore::MirrorPiece> mirrorPieces;
    mirrorPieces.reserve(pieces.size());
    for (const auto& piece : pieces) mirrorPieces.push_back({piece.guest, piece.bytes});
    applyLandedMirrorPieces(writes, ahead, mirrorPieces);
}

void applyLandedInline(const std::vector<KnownWrite>& writes, const std::vector<std::uint64_t>& ahead, ResidencyService::InlineReadBack& readBack) {
    auto& residency = ResidencyService::Get();
    residency.CompleteInlineReadBack(readBack);
    std::vector<MemoryCore::MirrorPiece> mirrorPieces;
    if (readBack.staging != nullptr) {
        const auto bytes = readBack.staging->Bytes();
        mirrorPieces.reserve(readBack.pieces.size());
        for (const auto& piece : readBack.pieces) mirrorPieces.push_back({piece.guest, bytes.subspan(piece.stagingOffset, piece.size)});
    }
    try {
        applyLandedMirrorPieces(writes, ahead, mirrorPieces);
    } catch (...) {
        residency.ReleaseInlineReadBack(readBack);
        throw;
    }
    residency.ReleaseInlineReadBack(readBack);
}

void landInCompletionWith(const std::vector<KnownWrite>& writes, const std::vector<std::uint64_t>& ahead, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    const auto pieces = ResidencyService::Get().ReadBack(ranges);
    applyLandedPieces(writes, ahead, pieces);
}

void landInCompletion(const std::vector<KnownWrite>& writes) {
    const auto ahead = MemoryCore::Get().TakeLandAheadPages();
    const auto ranges = buildLandingRanges(writes, ahead);
    landInCompletionWith(writes, ahead, ranges);
}

bool ownsImages() {
    return Images::OwnersEnabled();
}

bool ownsTargets() {
    static const bool owns = Images::OwnsClass("targets");
    return owns;
}

bool ownsStorage() {
    static const bool owns = Images::OwnsClass("storage");
    return owns;
}

bool recordsTargets() {
    static const bool records = std::getenv("APS5_RECODE_TARGET_RECORDS") != nullptr || ownsImages();
    return records;
}

bool bindsGds() {
    static const bool binds = std::getenv("APS5_RECODE_NO_GDS") == nullptr;
    return binds;
}

bool notesRecordRanges() {
    static const bool notes = std::getenv("APS5_RECODE_NOTE_RECORD_RANGES") != nullptr;
    return notes;
}

bool depthHandOverForWriters() {
    static const bool hands = std::getenv("APS5_RECODE_NO_DEPTH_WRITER_HANDOVER") == nullptr;
    return hands;
}

bool handsOverForWriters() {
    static const bool hands = std::getenv("APS5_RECODE_WRITER_HANDOVER") == nullptr || std::string_view(std::getenv("APS5_RECODE_WRITER_HANDOVER")) != "0";
    return hands;
}

bool knownCopyMemoEnabled() {
    static const bool on = std::getenv("APS5_RECODE_NO_KNOWN_COPY_MEMO") == nullptr;
    return on;
}

bool fastDigestEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_FAST_DIGEST");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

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
    if (fastDigestEnabled() && hasCrc32) return digestKnownBytesCrc32(data, size);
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

struct RecordDumpRequest {
    std::uint32_t width = 0;
    std::int64_t seconds = 0;
    std::string directory;
    bool trace = false;
    std::string program;
    std::uint32_t every = 1;
};

TickClock::time_point processStart() {
    static const auto start = TickClock::now();
    return start;
}

const RecordDumpRequest& recordDumpRequest() {
    static const RecordDumpRequest request = [] {
        RecordDumpRequest parsed;
        const char* value = std::getenv("APS5_RECODE_DUMP_RECORDS");
        const char* directory = std::getenv("APS5_RECODE_DUMP_DIR");
        if (value == nullptr || directory == nullptr) return parsed;
        char* end = nullptr;
        parsed.width = static_cast<std::uint32_t>(std::strtoul(value, &end, 10));
        if (end != nullptr && *end == ':') parsed.seconds = std::strtoll(end + 1, nullptr, 10);
        parsed.directory = directory;
        parsed.trace = std::getenv("APS5_RECODE_DUMP_DRAWS") != nullptr;
        if (const char* program = std::getenv("APS5_RECODE_DUMP_PROGRAM")) parsed.program = program;
        if (const char* every = std::getenv("APS5_RECODE_DUMP_EVERY")) parsed.every = std::max<std::uint32_t>(static_cast<std::uint32_t>(std::strtoul(every, nullptr, 10)), 1u);
        return parsed;
    }();
    return request;
}

struct NanCensus {
    std::int64_t seconds = 0;
    std::uint32_t draws = 0;
};

struct CensusDump {
    std::string directory;
    std::uint32_t count = 0;
};

const CensusDump& censusDump() {
    static const CensusDump dump = [] {
        CensusDump parsed;
        const char* count = std::getenv("APS5_RECODE_NAN_CENSUS_DUMP");
        const char* directory = std::getenv("APS5_RECODE_DUMP_DIR");
        if (count == nullptr || directory == nullptr) return parsed;
        parsed.count = static_cast<std::uint32_t>(std::strtoul(count, nullptr, 10));
        parsed.directory = directory;
        return parsed;
    }();
    return dump;
}

struct FrameCapture {
    std::string directory;
    std::int64_t seconds = 0;
    std::uint32_t ops = 0;
    std::uint64_t bytes = 0;
    std::string from;
};

const FrameCapture& frameCapture() {
    static const FrameCapture capture = [] {
        FrameCapture parsed;
        const char* value = std::getenv("APS5_RECODE_FRAME_CAPTURE");
        const char* directory = std::getenv("APS5_RECODE_DUMP_DIR");
        if (value == nullptr || directory == nullptr) return parsed;
        char* end = nullptr;
        parsed.seconds = std::strtoll(value, &end, 10);
        parsed.ops = 3000u;
        parsed.bytes = std::uint64_t{8} << 30;
        if (end != nullptr && *end == ':') parsed.ops = static_cast<std::uint32_t>(std::strtoul(end + 1, &end, 10));
        if (end != nullptr && *end == ':') parsed.bytes = static_cast<std::uint64_t>(std::strtoull(end + 1, &end, 10)) << 20;
        parsed.directory = directory;
        if (const char* from = std::getenv("APS5_RECODE_FRAME_CAPTURE_FROM"); from != nullptr) parsed.from = from;
        return parsed;
    }();
    return capture;
}

struct CaptureEvents {
    std::mutex mutex;
    std::vector<std::string> lines;
};

CaptureEvents& captureEvents() {
    static CaptureEvents events;
    return events;
}

std::vector<std::string> takeCaptureEvents() {
    auto& events = captureEvents();
    std::lock_guard lock(events.mutex);
    return std::exchange(events.lines, {});
}

const std::string& targetTraceList() {
    static const std::string list = [] {
        const char* value = std::getenv("APS5_RECODE_TRACE_TARGETS");
        return std::string(value == nullptr ? "" : value);
    }();
    return list;
}

std::atomic<std::uint32_t> targetTraceLines{0};

std::uint64_t targetTraceAddress() {
    static const std::uint64_t address = [] {
        const char* value = std::getenv("APS5_RECODE_TRACE_TARGET_ADDRESS");
        return value == nullptr ? std::uint64_t{0} : static_cast<std::uint64_t>(std::strtoull(value, nullptr, 16));
    }();
    return address;
}

bool targetDetailOn() {
    static const bool on = std::getenv("APS5_RECODE_TRACE_TARGET_DETAIL") != nullptr;
    return on;
}

std::atomic<std::uint32_t> targetDetailLines{0};
std::atomic<std::uint32_t> meshTraceLines{0};
std::atomic<std::uint32_t> layeredTraceLines{0};
std::atomic<std::uint32_t> inputRefusalLines{0};

bool meshDrawsSkipped() {
    static const bool skipped = std::getenv("APS5_RECODE_MESH_SKIP_DRAW") != nullptr;
    return skipped;
}

std::uint64_t sourcesOfProgram() {
    static const std::uint64_t program = [] {
        const char* value = std::getenv("APS5_RECODE_TRACE_SOURCES_OF");
        return value == nullptr ? std::uint64_t{0} : static_cast<std::uint64_t>(std::strtoull(value, nullptr, 16));
    }();
    return program;
}

std::mutex sourcesMutex;
std::vector<std::pair<std::uint64_t, std::uint64_t>> sourceRecords;
std::atomic<std::uint32_t> sourceTargetLines{0};

void noteSampledSource(std::uint64_t program, std::uint64_t record, std::uint64_t bytes) {
    if (sourcesOfProgram() == 0 || program != sourcesOfProgram()) return;
    std::lock_guard lock(sourcesMutex);
    if (std::ranges::find(sourceRecords, std::pair{record, bytes}) == sourceRecords.end() && sourceRecords.size() < 64u) {
        sourceRecords.emplace_back(record, bytes);
        std::fprintf(stderr, "[recode-source] program %016llx samples record 0x%llx+0x%llx\n", static_cast<unsigned long long>(program), static_cast<unsigned long long>(record), static_cast<unsigned long long>(bytes));
        if (bytes >= 0x100000u) Downgrades::WatchSampled(program, record, bytes);
    }
}

bool sourceTarget(std::uint64_t record, std::uint64_t bytes) {
    if (sourcesOfProgram() == 0) return false;
    std::lock_guard lock(sourcesMutex);
    return std::ranges::any_of(sourceRecords, [&](const auto& source) { return record < source.first + source.second && source.first < record + bytes; }) && sourceTargetLines.fetch_add(1, std::memory_order_relaxed) < 4000u;
}

bool traceTargetRecord(std::uint64_t address, std::uint64_t bytes) {
    if (sourcesOfProgram() != 0) return sourceTarget(address, bytes);
    const auto wanted = targetTraceAddress();
    if (wanted == 0) return targetTraceLines.fetch_add(1, std::memory_order_relaxed) < (targetTraceList() == "all" ? 20000u : 400u);
    return wanted >= address && wanted < address + bytes;
}

bool tracedProgram(std::uint64_t hash) {
    return targetTraceList() == "all" || Downgrades::ListedHash(targetTraceList(), hash);
}

const std::vector<std::pair<std::uint32_t, std::uint32_t>>& censusSizes() {
    static const std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes = [] {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> parsed;
        const char* value = std::getenv("APS5_RECODE_NAN_CENSUS_SIZE");
        while (value != nullptr && *value != 0) {
            char* end = nullptr;
            const auto width = static_cast<std::uint32_t>(std::strtoul(value, &end, 10));
            if (end == nullptr || *end != 0x78) break;
            const auto height = static_cast<std::uint32_t>(std::strtoul(end + 1, &end, 10));
            parsed.emplace_back(width, height);
            if (end == nullptr || *end != 0x2c) break;
            value = end + 1;
        }
        return parsed;
    }();
    return sizes;
}

const std::string& censusReads() {
    static const std::string list = [] {
        const char* value = std::getenv("APS5_RECODE_NAN_CENSUS_READS");
        return std::string(value == nullptr ? "" : value);
    }();
    return list;
}

bool censusReadsOf(std::uint64_t program) {
    return !censusReads().empty() && (censusReads() == "all" || Downgrades::ListedHash(censusReads(), program));
}

const std::string& censusWriters() {
    static const std::string list = [] {
        const char* value = std::getenv("APS5_RECODE_NAN_CENSUS_WRITERS");
        return std::string(value == nullptr ? "" : value);
    }();
    return list;
}

void traceQueue(const char* kind, std::uint64_t codeAddress, std::uint32_t queue, std::uint64_t submission) {
    static const bool on = std::getenv("APS5_RECODE_TRACE_QUEUES") != nullptr;
    if (!on || codeAddress == 0u) return;
    static std::mutex mutex;
    static std::vector<std::pair<std::uint64_t, std::uint32_t>> seen;
    const auto hash = Downgrades::ProgramHash(codeAddress);
    std::lock_guard lock(mutex);
    if (std::ranges::find(seen, std::pair{hash, queue}) != seen.end()) return;
    seen.emplace_back(hash, queue);
    std::fprintf(stderr, "[recode-queue] %s %016llx on queue %u (submission %llu)%c", kind, static_cast<unsigned long long>(hash), queue, static_cast<unsigned long long>(submission), 10);
}

std::uint32_t censusCrop() {
    static const std::uint32_t crop = [] {
        const char* value = std::getenv("APS5_RECODE_NAN_CENSUS_CROP");
        return value == nullptr ? 0u : static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10));
    }();
    return crop;
}

const NanCensus& nanCensus() {
    static const NanCensus census = [] {
        NanCensus parsed;
        const char* value = std::getenv("APS5_RECODE_NAN_CENSUS");
        if (value == nullptr) return parsed;
        char* end = nullptr;
        parsed.seconds = std::strtoll(value, &end, 10);
        parsed.draws = end != nullptr && *end == ':' ? static_cast<std::uint32_t>(std::strtoul(end + 1, nullptr, 10)) : 200u;
        return parsed;
    }();
    return census;
}

bool memoizesSampled() {
    static const bool memoizes = std::getenv("APS5_RECODE_NO_SAMPLED_MEMO") == nullptr;
    return memoizes;
}

struct SampledMemoKey {
    std::uint32_t kind = 0;
    std::array<std::uint32_t, 8> words{};
    std::uint32_t flags = 0;

    bool operator==(const SampledMemoKey&) const = default;
};

struct SampledMemoHash {
    std::size_t operator()(const SampledMemoKey& key) const noexcept {
        std::uint64_t hash = 0xcbf29ce484222325ull ^ key.kind ^ (static_cast<std::uint64_t>(key.flags) << 32u);
        for (std::size_t i = 0; i < 8u; i += 2u) {
            const std::uint64_t pair = static_cast<std::uint64_t>(key.words[i]) | (static_cast<std::uint64_t>(key.words[i + 1u]) << 32u);
            hash = (hash ^ pair) * 0x9e3779b97f4a7c15ull;
        }
        return static_cast<std::size_t>(hash ^ (hash >> 29u));
    }
};

struct SampledMemo {
    std::weak_ptr<Images::Surface> record;
    std::uint64_t view = 0;
    std::uint64_t depths = 0;
    std::uint32_t layer = 0;
    std::uint64_t sharedStamp = 0;
    std::uint64_t touchedFrame = 0;
    std::uint32_t slot = Heap::NoSlot;
    const Heap::VulkanHeapDevice* heap = nullptr;
    std::weak_ptr<Images::DepthRecord> depth;
    std::uint64_t depthAddress = 0;
    bool stencil = false;
    std::uint64_t keptSerial = 0;
    VkImage image = VK_NULL_HANDLE;
    std::uint64_t cleanStamp = 0;
    std::uint64_t surfaceGeneration = 0;
};

struct SampledHoist {
    Images::SurfaceTable* table = nullptr;
    bool memoizes = false;
    bool refreshes = false;
    bool hasSampledHooks = false;
    bool anyMetadataClears = false;
    std::uint64_t depthGeneration = 0;
    std::uint64_t currentFrame = 0;
    std::uint64_t currentShared = 0;
    const Heap::VulkanHeapDevice* currentHeap = nullptr;
    std::uint64_t batchSerial = 0;
    bool deferDrain = false;
};

constexpr std::size_t SampledMemosKept = 16384;

bool refreshesRecords() {
    static const bool refreshes = [] {
        const char* value = std::getenv("APS5_RECODE_RECORD_REFRESH");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return refreshes;
}

bool refreshesLayerReads() {
    static const bool refreshes = [] {
        const char* value = std::getenv("APS5_RECODE_LAYER_READ_REFRESH");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return refreshes;
}

bool presentsRecords() {
    static const bool presents = [] {
        const char* value = std::getenv("APS5_RECODE_PRESENT_RECORDS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return presents;
}

bool seedsStorageRecords() {
    static const bool seeds = [] {
        const char* value = std::getenv("APS5_RECODE_SEED_STORAGE");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return seeds;
}

bool clearsTransientWrites() {
    static const bool clears = std::getenv("APS5_RECODE_SEED_TRANSIENT") == nullptr;
    return clears;
}

bool handsOverThroughMemory() {
    static const bool through = std::getenv("APS5_RECODE_HANDOVERS_THROUGH_MEMORY") != nullptr;
    return through;
}

bool zeroesNewChains() {
    static const bool zeroes = std::getenv("APS5_RECODE_ZERO_NEW_CHAINS") != nullptr;
    return zeroes;
}

std::optional<VkClearColorValue> poisonValue() {
    static const auto value = []() -> std::optional<VkClearColorValue> {
        const char* text = std::getenv("APS5_RECODE_POISON_NEW");
        if (text == nullptr) return std::nullopt;
        const std::string_view name(text);
        std::uint32_t word = 0;
        if (name == "nan") word = 0x7fc00000u;
        else if (name == "big") word = 0x47000000u;
        else if (name == "one") word = 0x3f800000u;
        else if (name != "zero") return std::nullopt;
        VkClearColorValue clear{};
        for (auto& channel : clear.uint32) channel = word;
        return clear;
    }();
    return value;
}

bool writesBackDepth() {
    static const bool writes = [] {
        const char* value = std::getenv("APS5_RECODE_DEPTH_WRITE_BACK");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return writes;
}

bool seedsDepth() {
    static const bool seeds = [] {
        const char* value = std::getenv("APS5_RECODE_DEPTH_SEED");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return seeds;
}

std::uint64_t dumpsSampledWanted() {
    static const std::uint64_t wanted = [] {
        const char* value = std::getenv("APS5_RECODE_DUMP_SAMPLED_BY");
        return value == nullptr || std::getenv("APS5_RECODE_DUMP_DIR") == nullptr ? std::uint64_t{0} : static_cast<std::uint64_t>(std::strtoull(value, nullptr, 16));
    }();
    return wanted;
}

bool dumpsSampledEnabled() {
    return dumpsSampledWanted() != 0u;
}

bool dumpsSampled(std::uint64_t program) {
    const auto wanted = dumpsSampledWanted();
    return wanted != 0u && program == wanted;
}

bool gathersDepthArrays() {
    static const bool gathers = std::getenv("APS5_RECODE_DEPTH_ARRAY_LAYER0") == nullptr;
    return gathers;
}

bool zeroesAllNewTargets() {
    static const bool all = [] {
        const char* value = std::getenv("APS5_RECODE_ZERO_NEW_CHAINS");
        return value != nullptr && std::string_view(value) == "all";
    }();
    return all;
}

bool dumpsRecords() {
    return recordDumpRequest().width != 0u;
}

bool recordsMipChains() {
    static const bool records = [] {
        const char* value = std::getenv("APS5_RECODE_MIP_CHAIN_RECORDS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return records;
}

std::uint32_t mipChainMinWidth() {
    static const std::uint32_t width = [] {
        const char* value = std::getenv("APS5_RECODE_MIP_CHAIN_RECORDS");
        if (value == nullptr || std::string_view(value).rfind("min:", 0) != 0) return 0u;
        return static_cast<std::uint32_t>(std::strtoul(value + 4, nullptr, 10));
    }();
    return width;
}

bool countsSamples() {
    static const bool counts = std::getenv("APS5_RECODE_NO_SAMPLE_COUNTS") == nullptr;
    return counts;
}

bool recordsLayeredTargets() {
    static const bool records = std::getenv("APS5_RECODE_NO_LAYERED_TARGETS") == nullptr;
    return records;
}

bool recordsMipTailTargets() {
    static const bool records = std::getenv("APS5_RECODE_NO_MIP_TAIL_TARGETS") == nullptr;
    return records;
}

bool marksDispatchWrites() {
    static const bool marks = std::getenv("APS5_RECODE_NO_DISPATCH_WRITTEN_PAGES") == nullptr;
    return marks;
}

std::atomic<bool>& pendingRunNotes() {
    static std::atomic<bool> pending{false};
    return pending;
}

bool buildsPipelinesAhead() {
    static const bool ahead = std::getenv("APS5_RECODE_ASYNC_COMPUTE_PIPELINES") != nullptr;
    return ahead;
}

bool recordsIndirectDispatches() {
    static const bool records = std::getenv("APS5_RECODE_NO_INDIRECT_DISPATCHES") == nullptr;
    return records;
}

bool refusesGpuWrittenCopies() {
    static const bool refuses = std::getenv("APS5_RECODE_COPY_GPU_WRITTEN_KNOWN") == nullptr;
    return refuses;
}

struct DrawInput {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
};

enum class InputSource : std::uint8_t { Refused, Written, Mirrored, Aliased };

bool mirrorMode() {
    return Mirror::WritesEnabled();
}

bool mirrorPart(const char* part) {
    static const char* const chosen = std::getenv("APS5_RECODE_MIRROR_PARTS");
    static const char* const parts = chosen != nullptr ? chosen : "writes,args";
    return mirrorMode() && std::strstr(parts, part) != nullptr;
}

bool argumentsFromMirror() {
    static const bool fromMirror = std::getenv("APS5_RECODE_ARGS_SNAPSHOT") == nullptr;
    return fromMirror;
}

bool gpuPending(std::uint64_t address, std::uint64_t bytes) {
    return mirrorMode() && MemoryCore::Get().Written().Any(address, bytes);
}

std::optional<DrawInput> mirrorInput(std::uint64_t address, std::uint64_t bytes) {
    static const std::uint64_t margin = [] {
        const char* value = std::getenv("APS5_RECODE_MIRROR_INPUTS_MARGIN");
        return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
    }();
    if (margin != 0u) static_cast<void>(ResidencyService::Get().MirrorSpan(address, bytes + margin));
    const auto span = ResidencyService::Get().MirrorSpan(address, bytes);
    if (!span) return std::nullopt;
    return DrawInput{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span->handle)), static_cast<VkDeviceSize>(span->offset)};
}

constexpr std::uint64_t InputCopyLimitBytes = 64ull << 10u;

bool streamServes() {
    static const bool serves = StreamMemory::Enabled();
    return serves;
}

std::uint64_t writtenCopyLimit() {
    return streamServes() ? std::max(InputCopyLimitBytes, StreamMemory::CopyLimitBytes) : InputCopyLimitBytes;
}

std::uint64_t streamClamped(std::uint64_t address, std::uint64_t end, std::uint64_t extended) {
    if (!streamServes() || extended == end) return extended;
    return MemoryCore::Get().Pages().StreamIn(address, extended - address) ? end : extended;
}

bool copiesInputs() {
    static const bool copies = std::getenv("APS5_RECODE_NO_INPUT_COPIES") == nullptr;
    return copies;
}

std::atomic<std::uint64_t>& inputConsumes() {
    static std::atomic<std::uint64_t> count{0};
    return count;
}

std::optional<DrawInput> drawInput(const Context& context, std::uint64_t address, std::uint64_t bytes, InputSource& source, std::uint64_t submission = 0u) {
    source = InputSource::Refused;
    if (!mirrorMode()) return std::nullopt;
    auto& pages = MemoryCore::Get().Pages();
    static const std::uint64_t margin = [] {
        const char* value = std::getenv("APS5_RECODE_MIRROR_INPUTS_MARGIN");
        return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
    }();
    struct DrawInputCacheEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t removals = 0;
        std::uint64_t frame = 0;
        std::uint64_t allocGen = 0;
        VkDevice device = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
    };
    thread_local std::array<DrawInputCacheEntry, 4096> cache{};
    std::optional<DrawInput> input;
    std::uint64_t removals = 0;
    std::uint64_t frame = 0;
    std::uint64_t allocGen = 0;
    std::size_t cacheSlot = 0;
    bool cacheHit = false;
    if (margin == 0u) {
        const auto& residency = ResidencyService::Get();
        removals = residency.Removals();
        frame = residency.Frame();
        allocGen = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        cacheSlot = static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 52u) & (cache.size() - 1u);
        const auto& entry = cache[cacheSlot];
        if (entry.buffer != VK_NULL_HANDLE && entry.device == context.device && entry.address == address && entry.bytes == bytes && entry.removals == removals && entry.frame == frame && entry.allocGen == allocGen) {
            input = DrawInput{entry.buffer, entry.offset};
            cacheHit = true;
        }
    }
    if (!cacheHit) {
        if (DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(address), static_cast<std::size_t>(bytes))) {
            source = InputSource::Aliased;
            return std::nullopt;
        }
        RouteMemory::OwnedSpan span;
        const bool served = RouteMemory::ServeOwned(context, address, bytes, &span);
        if (margin == 0u && served && span.handle != 0u && address >= span.origin) {
            input = DrawInput{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), static_cast<VkDeviceSize>(address - span.origin)};
            cache[cacheSlot] = {address, bytes, removals, frame, allocGen, context.device, input->buffer, input->offset};
        } else {
            input = mirrorInput(address, bytes);
        }
    }
    if (!input) return std::nullopt;
    if (streamServes() && pages.StreamIn(address, bytes)) {
        if (bytes <= StreamMemory::CopyLimitBytes && copiesInputs()) {
            source = InputSource::Written;
            return input;
        }
        StreamMemory::Demote(address, bytes, StreamReason::LargeCopy);
    }
    static const bool consumes = std::getenv("APS5_RECODE_NO_INPUT_CONSUME") == nullptr;
    static const bool globalConsume = std::getenv("APS5_RECODE_INPUT_CONSUME") != nullptr && std::string_view(std::getenv("APS5_RECODE_INPUT_CONSUME")) == "global";
    static const bool rehashEveryDraw = std::getenv("APS5_RECODE_REHASH_EVERY_DRAW") != nullptr;
    struct InputConsumeEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t epoch = 0;
        std::uint64_t submission = 0;
    };
    thread_local std::array<InputConsumeEntry, 2048> consumeCache{};
    const std::size_t consumeSlot = static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 53u) & (consumeCache.size() - 1u);
    auto& cEntry = consumeCache[consumeSlot];
    const auto epoch = !rehashEveryDraw ? MemoryCore::Get().ConsumeEpoch() : 0u;
    if (consumes && !globalConsume && !rehashEveryDraw && bytes > InputCopyLimitBytes) {
        if (cEntry.address == address && cEntry.bytes == bytes && ((cEntry.epoch != 0u && cEntry.epoch == epoch) || (submission != 0u && cEntry.submission == submission)) && pages.NoFaultsIn(address, bytes, 32768u)) {
            source = InputSource::Mirrored;
            return input;
        }
    }
    static const bool quietFirst = std::getenv("APS5_RECODE_NO_QUIET_READS") == nullptr;
    const bool quiet = quietFirst && pages.QuietIn(address, bytes);
    static const bool copiesSmall = std::getenv("APS5_RECODE_MIRROR_INPUTS_COPY_SMALL") != nullptr;
    if (quiet && !copiesSmall) {
        if (consumes && !globalConsume && !rehashEveryDraw && bytes > InputCopyLimitBytes && pages.NoFaultsIn(address, bytes, 32768u)) {
            cEntry = {address, bytes, epoch, submission};
        }
        source = InputSource::Mirrored;
        return input;
    }
    const bool gpu = pages.GpuWrittenIn(address, bytes) || (!quiet && !pages.NoGpuOwnedIn(address, bytes)) || gpuPending(address, bytes);
    const bool dirty = consumes && !gpu && !quiet && (quietFirst || !pages.CleanIn(address, bytes));
    if (consumes && !gpu && (copiesSmall || dirty) && copiesInputs() && bytes <= InputCopyLimitBytes && !globalConsume) {
        source = InputSource::Written;
        return input;
    }
    if (dirty) {
        if (globalConsume) {
            RouteMemory::ConsumeNow();
            inputConsumes().fetch_add(1, std::memory_order_relaxed);
        } else {
            if (!rehashEveryDraw && cEntry.address == address && cEntry.bytes == bytes && ((cEntry.epoch != 0u && cEntry.epoch == epoch) || (submission != 0u && cEntry.submission == submission)) && pages.NoFaultsIn(address, bytes, 32768u)) {
                source = InputSource::Mirrored;
                return input;
            }
            const std::array range{std::pair<std::uint64_t, std::uint64_t>{address, bytes}};
            const auto consumed = RouteMemory::ConsumeIn(range);
            inputConsumes().fetch_add(1, std::memory_order_relaxed);
            if (!rehashEveryDraw && ((consumed == 0u && MemoryCore::Get().ConsumeEpoch() == epoch) || (consumed != 0u && submission != 0u)) && pages.NoFaultsIn(address, bytes, 32768u)) {
                cEntry = {address, bytes, consumed == 0u ? epoch : 0u, submission};
            }
        }
    } else if (consumes && !globalConsume && !rehashEveryDraw && bytes > InputCopyLimitBytes && pages.NoFaultsIn(address, bytes, 32768u)) {
        cEntry = {address, bytes, quiet ? epoch : 0u, submission};
    }
    source = InputSource::Mirrored;
    return input;
}

struct InputRange {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::size_t merged = 0;
};

std::uint64_t unclampedInputEnd(const ShaderRecompiler::VertexAttribute& attribute, std::uint64_t address, std::uint64_t end) {
    constexpr std::uint64_t Cap = 64ull << 20u;
    static const bool extends = std::getenv("APS5_RECODE_NO_UNCLAMPED_INPUT_RANGES") == nullptr;
    if (!extends || !mirrorMode() || Graphics::NullVertexDescriptor(attribute)) return end;
    const auto stride = (attribute.resource.fields[1] >> 16u) & 0x3fffu;
    if (stride == 0u || Graphics::VertexBufferOutOfBoundsSelect(attribute) > 1u) return end;
    struct UnclampedAllocCache {
        std::uint64_t allocGen = 0;
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
    };
    thread_local std::array<UnclampedAllocCache, 256> cache{};
    const auto allocGen = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const std::size_t slot = static_cast<std::size_t>(((address >> 20u) * 11400714819323198485ull) >> 56u) & (cache.size() - 1u);
    const auto& cached = cache[slot];
    if (cached.allocGen == allocGen && cached.end > cached.begin && address >= cached.begin && address < cached.end) {
        return std::max(end, std::min<std::uint64_t>(cached.end, address + Cap));
    }
    const auto found = GuestAllocations::GuestAllocationsLookup_nid_postfix(static_cast<std::uintptr_t>(address), false);
    if (!found || found->bytes == 0u || found->address > address) return end;
    const auto foundEnd = found->address + found->bytes;
    cache[slot] = {allocGen, found->address, foundEnd};
    return std::max(end, std::min<std::uint64_t>(foundEnd, address + Cap));
}

bool mergesInputs() {
    static const bool merges = std::getenv("APS5_RECODE_NO_INPUT_MERGE") == nullptr;
    return merges;
}

void mergeInputsInto(std::vector<InputRange>& ranges, std::vector<std::pair<std::uint64_t, std::uint64_t>>& unions) {
    unions.clear();
    if (!mergesInputs()) {
        unions.reserve(ranges.size());
        for (auto& range : ranges) {
            range.merged = unions.size();
            unions.emplace_back(range.begin, range.end);
        }
        return;
    }
    std::array<std::size_t, 32> orderStack;
    thread_local std::vector<std::size_t> orderHeap;
    std::span<std::size_t> order;
    if (ranges.size() <= orderStack.size()) {
        order = std::span<std::size_t>(orderStack.data(), ranges.size());
    } else {
        orderHeap.resize(ranges.size());
        order = std::span<std::size_t>(orderHeap.data(), ranges.size());
    }
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::ranges::sort(order, {}, [&](std::size_t index) { return ranges[index].begin; });
    for (const auto index : order) {
        auto& range = ranges[index];
        if (!unions.empty() && range.begin < unions.back().second) unions.back().second = std::max(unions.back().second, range.end);
        else unions.emplace_back(range.begin, range.end);
        range.merged = unions.size() - 1;
    }
}

void countInput(Totals& totals, InputSource source) {
    switch (source) {
        case InputSource::Written: ++totals.inputsWritten; break;
        case InputSource::Mirrored: ++totals.inputsMirrored; break;
        case InputSource::Aliased: ++totals.inputsAliased; break;
        case InputSource::Refused: break;
    }
}

constexpr std::uint64_t KnownBufferLimitBytes = 1024ull << 20u;
constexpr std::uint64_t KnownCopyLimitBytes = 64ull << 10u;
constexpr std::uint64_t LargeKnownBytes = 16ull << 20u;
constexpr std::uint64_t KnownWriteLimitBytes = 1ull << 20u;
constexpr std::size_t ExtentsShown = 3;
std::uint32_t coldSmallWrites() {
    static const std::uint32_t limit = [] {
        const char* value = std::getenv("APS5_RECODE_DIRECT_SMALL_WRITES");
        if (value == nullptr) return 4u;
        if (std::string_view(value) == "all") return 0xffffffffu;
        return static_cast<std::uint32_t>(std::max(std::atoi(value), 0));
    }();
    return limit;
}
constexpr std::uint32_t PagesPerChunk = static_cast<std::uint32_t>(ChunkBytes / PageBytes);

bool shaderDataBinding(const Resolve::ResolvedStage& stage, std::uint32_t index) {
    const auto& bindings = stage.program.result->bindings;
    return index < bindings.size() && bindings[index].role == ShaderRecompiler::DescriptorRole::ShaderData;
}

bool writesStencil(const Graphics::State& state) {
    const auto keeps = [](const VkStencilOpState& face) {
        return face.writeMask == 0u || (face.failOp == VK_STENCIL_OP_KEEP && face.passOp == VK_STENCIL_OP_KEEP && face.depthFailOp == VK_STENCIL_OP_KEEP);
    };
    return state.stencilTest && (!keeps(state.stencilFront) || !keeps(state.stencilBack));
}

std::optional<Graphics::State> maskedOutputs(const Graphics::State& state, std::uint32_t outputs) {
    std::optional<Graphics::State> masked;
    for (std::size_t index = 0; index < state.blends.size(); ++index) {
        if ((index < 32u && ((outputs >> index) & 1u) != 0u) || state.blends[index].colorWriteMask == 0u) continue;
        if (!masked.has_value()) masked = state;
        masked->blends[index].colorWriteMask = 0;
    }
    return masked;
}

std::uint64_t vertexAddress(const ShaderRecompiler::VertexAttribute& attribute) {
    const auto& fields = attribute.resource.fields;
    return fields[0] | (static_cast<std::uint64_t>(fields[1] & 0xffffu) << 32u);
}

bool precheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::vector<std::pair<std::uint64_t, std::uint64_t>>* reads, std::string& reason) {
    if (draw.state == nullptr || draw.stages.empty()) {
        reason = "no state or stages";
        return false;
    }
    if (!draw.complete) {
        reason = "placeholder images";
        return false;
    }
    const auto& state = *draw.state;
    static const bool recordsTessellation = std::getenv("APS5_RECODE_NO_TESSELLATION") == nullptr;
    if ((state.stages.tessellation && (!recordsTessellation || state.stages.tessellationGeometry || state.stages.mesh)) || state.tessellationCapture != nullptr) {
        reason = state.stages.tessellationGeometry || state.tessellationCapture != nullptr ? "tessellation with geometry" : "tessellation";
        return false;
    }
    if (state.stages.mesh) {
        const auto& mesh = *state.stages.mesh;
        if (parameters.indirect && (parameters.indirect->count != 1u || parameters.indirect->countIndirect)) {
            reason = "mesh: multi-draw or count-indirect";
            return false;
        }
        if (mesh.primitivesPerGroup == 0u) {
            reason = "mesh: no primitives per group";
            return false;
        }
        if (parameters.indexed && ((state.stages.registerValue >> 19u) & 3u) != 0u) {
            reason = "mesh: indexed fast launch";
            return false;
        }
        if (std::ranges::any_of(draw.stages, [](const Resolve::ResolvedStage& stage) { return stage.program.result->barycentricEmulation.active; })) {
            reason = "mesh: emulated barycentrics";
            return false;
        }
    }
    for (const auto& stage : draw.stages) {
        if (stage.program.result->readsDepthRemapPush) {
            reason = "depth remap push";
            return false;
        }
    }
    for (const auto& color : state.colors) {
        if (color.samples > 1u) {
            reason = "multisampled color target";
            return false;
        }
        if (color.mipTail && !recordsMipTailTargets()) {
            reason = "color target in a mip tail";
            return false;
        }
        if (color.layers == 0u || (color.layers != 1u && !recordsLayeredTargets())) {
            reason = color.layers == 0u ? "colour target without layers" : "layered color target";
            return false;
        }
    }
    if (state.depth && state.depth->samples > 1u) {
        reason = "multisampled depth";
        return false;
    }
    for (const auto& binding : draw.layout.bindings) {
        if (binding.count != 1u) {
            reason = "buffer array binding";
            return false;
        }
        if (binding.source == Bindings::Source::Guest || (binding.source == Bindings::Source::Gds && !bindsGds())) {
            reason = binding.source == Bindings::Source::Gds ? "GDS buffer binding" : "guest buffer binding";
            return false;
        }
        if (binding.source == Bindings::Source::TableMap && draw.stages.at(binding.stage).tableMap == nullptr) {
            reason = "table map without a mirror";
            return false;
        }
    }
    for (const auto& attribute : draw.stages.front().program.vertexAttributes) {
        if (Graphics::NullVertexDescriptor(attribute) || Graphics::VertexFetchOutOfRange(attribute)) {
            reason = "null or out-of-range vertex descriptor";
            return false;
        }
        if (attribute.fetchIndex > 1u) {
            reason = "vertex fetch index";
            return false;
        }
        const auto address = vertexAddress(attribute);
        if (reads != nullptr) reads->emplace_back(address, address + Graphics::VertexBufferExtent(attribute));
    }
    if (parameters.indexed && parameters.indexSize != 2u && parameters.indexSize != 4u) {
        reason = "index size";
        return false;
    }
    if (parameters.indirect) {
        const auto& args = *parameters.indirect;
        if (args.drawIndexEnabled || args.baseVertexSgpr >= 0 || args.startInstanceSgpr >= 0 || args.drawIndexSgpr >= 0) {
            reason = "indirect draw feeds user data";
            return false;
        }
        if (args.RangeBytes() == 0u) {
            reason = "empty indirect draw";
            return false;
        }
    }
    return true;
}

struct ComputePipeline {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkDestroyPipeline destroyPipeline = nullptr;
    PFN_vkDestroyPipelineLayout destroyLayout = nullptr;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineCreationFeedbackFlags feedback = 0;
    std::uint64_t lockNanoseconds = 0;

    ComputePipeline() = default;
    ComputePipeline(const ComputePipeline&) = delete;
    ComputePipeline& operator=(const ComputePipeline&) = delete;
    ~ComputePipeline() {
        if (pipeline != VK_NULL_HANDLE) destroyPipeline(device, pipeline, nullptr);
        if (layout != VK_NULL_HANDLE) destroyLayout(device, layout, nullptr);
    }
};

struct DrawPipelineJob {
    std::uint64_t hash = 0;
    Graphics::Context context;
    VulkanDevice* owner = nullptr;
    std::shared_ptr<const Graphics::State> state;
    Graphics::VertexInputLayout vertexInput;
    VkDescriptorSetLayout main = VK_NULL_HANDLE;
    VkDescriptorSetLayout fragment = VK_NULL_HANDLE;
    VkDescriptorSetLayout heap = VK_NULL_HANDLE;
    bool split = false;
    std::vector<std::uint32_t> mainKey;
    std::vector<std::uint32_t> fragmentKey;
    std::vector<std::shared_ptr<const ShaderRecompiler::RecompileResult>> results;
    std::vector<Graphics::CompiledShader> shaders;
};

struct DrawPipelineBuilds {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable drain;
    std::deque<std::unique_ptr<DrawPipelineJob>> queue;
    std::unordered_set<std::uint64_t> pending;
    std::unordered_set<std::uint64_t> built;
    std::uint32_t activeWorkers = 0;
    std::uint64_t unsavedNanoseconds = 0;
    bool saving = false;
    bool started = false;
};

DrawPipelineBuilds& drawPipelineBuilds() {
    static auto* builds = new DrawPipelineBuilds;
    return *builds;
}

void runDrawPipelineBuilds() {
    AgcDriver::DriverDetail::NameDriverThread("rc draw builds");
    auto& builds = drawPipelineBuilds();
    constexpr std::uint64_t DrawSaveThresholdNanoseconds = 500'000'000u;
    constexpr std::uint64_t ColdDrawBuildFloorNanoseconds = 5'000'000u;
    for (;;) {
        std::unique_ptr<DrawPipelineJob> job;
        {
            std::unique_lock lock(builds.mutex);
            builds.wake.wait(lock, [&] { return !builds.saving && !builds.queue.empty(); });
            job = std::move(builds.queue.front());
            builds.queue.pop_front();
            builds.activeWorkers++;
        }
        const auto started = TickClock::now();
        try {
            const Graphics::PipelineSetLayouts layouts{job->main, job->fragment, job->split, job->mainKey, job->fragmentKey, job->heap};
            static_cast<void>(Graphics::CachedPipeline(job->context, *job->state, job->vertexInput, layouts, job->shaders, VK_IMAGE_LAYOUT_GENERAL));
        } catch (const std::exception&) {
        }
        const auto built = elapsed(started);
        VulkanDevice* saveOwner = nullptr;
        {
            std::unique_lock lock(builds.mutex);
            builds.activeWorkers--;
            builds.pending.erase(job->hash);
            builds.built.insert(job->hash);
            if (built >= ColdDrawBuildFloorNanoseconds) builds.unsavedNanoseconds += built;
            const bool thresholdMet = builds.unsavedNanoseconds >= DrawSaveThresholdNanoseconds;
            const bool burstDone = builds.queue.empty() && builds.activeWorkers == 0u && builds.unsavedNanoseconds != 0u;
            if (!builds.saving && (thresholdMet || burstDone) && job->owner != nullptr) {
                builds.saving = true;
                builds.unsavedNanoseconds = 0;
                saveOwner = job->owner;
                builds.drain.wait(lock, [&] { return builds.activeWorkers == 0u; });
            } else if (builds.activeWorkers == 0u) {
                builds.drain.notify_all();
            }
        }
        if (Waits::Enabled()) Loop::Wake();
        if (saveOwner != nullptr) {
            try {
                saveOwner->SavePipelineCache();
            } catch (...) {
            }
            {
                std::lock_guard lock(builds.mutex);
                builds.saving = false;
            }
            builds.wake.notify_all();
            builds.drain.notify_all();
        }
    }
}

bool queueDrawPipelineBuild(const Graphics::Context& context, VulkanDevice* owner, const Resolve::ResolvedDraw& draw, const Graphics::VertexInputLayout& vertexInput, const Graphics::PipelineSetLayouts& sets, std::span<const Graphics::CompiledShader> shaders) {
    thread_local std::vector<std::byte> key;
    Graphics::BuildPipelineStoreKey(key, context, *draw.state, vertexInput, sets, shaders, VK_IMAGE_LAYOUT_GENERAL);
    if (key.empty()) return false;
    std::uint64_t hash = 0xcbf29ce484222325ull;
    std::size_t at = 0;
    for (; at + 8u <= key.size(); at += 8u) {
        std::uint64_t word = 0;
        std::memcpy(&word, key.data() + at, sizeof(word));
        hash ^= word;
        hash *= 0x100000001b3ull;
    }
    for (; at < key.size(); ++at) {
        hash ^= static_cast<std::uint8_t>(key[at]);
        hash *= 0x100000001b3ull;
    }
    auto& builds = drawPipelineBuilds();
    std::lock_guard lock(builds.mutex);
    if (builds.built.contains(hash)) return false;
    if (builds.pending.contains(hash)) return true;
    auto job = std::make_unique<DrawPipelineJob>();
    job->hash = hash;
    job->context = context;
    job->owner = owner;
    job->state = draw.state;
    job->vertexInput = vertexInput;
    job->main = sets.main;
    job->fragment = sets.fragment;
    job->heap = sets.heap;
    job->split = sets.split;
    job->mainKey.assign(sets.mainKey.begin(), sets.mainKey.end());
    job->fragmentKey.assign(sets.fragmentKey.begin(), sets.fragmentKey.end());
    for (std::size_t index = 0; index < draw.stages.size() && index < shaders.size(); ++index) {
        job->results.push_back(draw.stages[index].program.result);
        auto shader = shaders[index];
        shader.program = job->results.back().get();
        job->shaders.push_back(shader);
    }
    builds.pending.insert(hash);
    builds.queue.push_back(std::move(job));
    if (!builds.started) {
        builds.started = true;
        const auto workers = std::clamp(std::thread::hardware_concurrency() / 4u, 2u, 4u);
        for (unsigned worker = 0; worker < workers; ++worker) std::thread(runDrawPipelineBuilds).detach();
    }
    builds.wake.notify_one();
    return true;
}

struct PipelineJob {
    std::vector<std::uint64_t> key;
    Graphics::Context context;
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
    VkDescriptorSetLayout main = VK_NULL_HANDLE;
    VkDescriptorSetLayout heap = VK_NULL_HANDLE;
    VkDescriptorSetLayout empty = VK_NULL_HANDLE;
    VkDescriptorSetLayout workgroup = VK_NULL_HANDLE;
    VkPipelineCreateFlags flags = 0;
    VkPipelineShaderStageCreateFlags stageFlags = 0;
    std::uint32_t subgroupSize = 0;
    VulkanDevice* owner = nullptr;
    std::uint64_t codeAddress = 0;
    std::uint64_t spirvBytes = 0;
    bool listed = false;
};

constexpr std::uint64_t UnsavedBuildNanoseconds = 1'000'000'000u;

bool dispatchPrecheck(const Resolve::ResolvedDraw& dispatch, std::string& reason) {
    if (dispatch.stages.size() != 1u || dispatch.stages.front().program.stage != ShaderRecompiler::ShaderStage::Compute) {
        reason = "not one compute stage";
        return false;
    }
    if (!dispatch.complete) {
        reason = "placeholder images";
        return false;
    }
    if (dispatch.operation.dispatch.indirect && (dispatch.operation.dispatch.indirectAddress == 0u || !recordsIndirectDispatches())) {
        reason = "indirect dispatch";
        return false;
    }
    const auto& result = *dispatch.stages.front().program.result;
    if (result.scratchPoolSlotDwords != 0u) {
        reason = "scratch pool";
        return false;
    }
    if (dispatch.stages.front().program.words.pushConstants.size() > Graphics::ComputePushConstantBytes) {
        reason = "push data outside the block";
        return false;
    }
    for (const auto& binding : dispatch.layout.bindings) {
        if (binding.count != 1u) {
            reason = "buffer array binding";
            return false;
        }
        if (binding.source == Bindings::Source::Guest || (binding.source == Bindings::Source::Gds && !bindsGds())) {
            reason = binding.source == Bindings::Source::Gds ? "GDS buffer binding" : "guest buffer binding";
            return false;
        }
        if (binding.source == Bindings::Source::TableMap && dispatch.stages.front().tableMap == nullptr) {
            reason = "table map without a mirror";
            return false;
        }
    }
    return true;
}

std::span<const std::uint32_t> wordsOf(const decltype(Resolve::StageProgram::words)& stageWords, const Resolve::StageProgram& program, std::uint32_t index) {
    for (const auto& [position, words] : stageWords.bindings) {
        if (position == index) return words;
    }
    return program.result->bindings.at(index).guestDescriptor;
}

std::span<const std::uint32_t> wordsOf(const Resolve::ResolvedStage& stage, std::uint32_t index) {
    return wordsOf(stage.program.words, stage.program, index);
}

void noteStages(const Resolve::ResolvedDraw& draw, Downgrades::Kind kind, std::string_view detail) {
    if (!Downgrades::Active()) return;
    for (const auto& stage : draw.stages) Downgrades::Note(stage.program.codeAddress, kind, 0, detail);
}

void noteStagesWork(const Resolve::ResolvedDraw& draw, Downgrades::Work work, std::uint64_t groups) {
    if (!Downgrades::Active()) return;
    for (const auto& stage : draw.stages) Downgrades::NoteWork(stage.program.codeAddress, work, groups);
}

bool excludedStages(const Resolve::ResolvedDraw& draw, std::string& reason) {
    if (!std::ranges::any_of(draw.stages, [](const Resolve::ResolvedStage& stage) { return Downgrades::Excluded(stage.program.codeAddress); })) return false;
    reason = "excluded by APS5_RECODE_EXCLUDE";
    return true;
}

class DrawRecorder {
public:
    bool Precheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::vector<std::pair<std::uint64_t, std::uint64_t>>* reads, std::string& reason) {
        const bool excluded = excludedStages(draw, reason);
        if (!excluded && precheck(draw, parameters, reads, reason)) return true;
        noteStages(draw, Downgrades::Kind::ExistingPath, reason);
        if (!excluded) Downgrades::RefuseExistingPath(draw.stages.empty() ? 0u : draw.stages.back().program.codeAddress, "draw", reason);
        std::lock_guard lock(mutex);
        totals.existing++;
        const auto key = "existing path: " + reason.substr(0, 45);
        if (totals.reasons.size() < 24u || totals.reasons.contains(key)) totals.reasons[key]++;
        return false;
    }

    void PrebuildDraw(const Context& context, const Resolve::ResolvedDraw& draw) {
        static_cast<void>(drawPipeline(context, draw, false));
    }

    bool DrawPipelinePending(const Context& context, const Resolve::ResolvedDraw& draw) {
        const auto* heap = Resolve::HeapDevice();
        if (heap == nullptr) return false;
        if (draw.lanePlan != nullptr) {
            struct PlanBuiltEntry {
                VkDevice device = VK_NULL_HANDLE;
                VkDescriptorSetLayout heap = VK_NULL_HANDLE;
                const void* raw = nullptr;
                std::weak_ptr<const void> plan;
            };
            thread_local std::array<PlanBuiltEntry, 2048> builtCache{};
            const auto* raw = draw.lanePlan.get();
            const auto slot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(raw) >> 6u) ^ (reinterpret_cast<std::uintptr_t>(raw) >> 17u)) & (builtCache.size() - 1u);
            const auto& entry = builtCache[slot];
            if (entry.device == context.device && entry.heap == heap->Layout() && entry.raw == raw && !entry.plan.expired() && !entry.plan.owner_before(draw.lanePlan) && !draw.lanePlan.owner_before(entry.plan)) return false;
            const bool pending = drawPipeline(context, draw, true);
            if (!pending) builtCache[slot] = {context.device, heap->Layout(), raw, draw.lanePlan};
            return pending;
        }
        if (draw.state != nullptr && !draw.stages.empty() && draw.stages.size() <= 4u) {
            struct DrawBuiltEntry {
                VkDevice device = VK_NULL_HANDLE;
                VkDescriptorSetLayout heap = VK_NULL_HANDLE;
                const Graphics::State* stateRaw = nullptr;
                std::weak_ptr<const Graphics::State> state;
                std::uint32_t stageCount = 0;
                bool split = false;
                std::array<const ShaderRecompiler::RecompileResult*, 4> resultRaws{};
                std::array<std::weak_ptr<const ShaderRecompiler::RecompileResult>, 4> results{};
                std::array<std::uint32_t, 4> stages{};
                std::array<std::uint32_t, 4> pushOffsets{};
                std::uint64_t vertexHash = 0;
                std::uint64_t layoutHash = 0;
            };
            thread_local std::array<DrawBuiltEntry, 2048> drawBuiltCache{};
            bool valid = true;
            std::uint64_t hash = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(draw.state.get())) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(heap->Layout())) << 7u);
            for (const auto& stage : draw.stages) {
                if (stage.program.result == nullptr) {
                    valid = false;
                    break;
                }
                hash = (hash ^ static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(stage.program.result.get())) ^ (static_cast<std::uint64_t>(stage.program.pushOffset) << 3u) ^ static_cast<std::uint64_t>(stage.program.stage)) * 0x100000001b3ull;
            }
            if (valid) {
                std::uint64_t vHash = 0xcbf29ce484222325ull;
                for (const auto& attr : draw.stages.front().program.vertexAttributes) {
                    const bool zero = Graphics::VertexFetchUsesZeroBuffer(attr);
                    const bool nullDesc = Graphics::NullVertexDescriptor(attr);
                    vHash = (vHash ^ attr.location ^ (static_cast<std::uint64_t>(attr.fetchIndex) << 8u) ^ (static_cast<std::uint64_t>(attr.components) << 16u) ^ (static_cast<std::uint64_t>(attr.formatComponents) << 24u) ^ (zero ? (1ull << 32u) : 0ull) ^ (nullDesc ? (1ull << 33u) : 0ull)) * 0x100000001b3ull;
                    vHash = (vHash ^ (static_cast<std::uint64_t>(attr.resource.fields[1] & 0xffff0000u) << 32u) ^ attr.resource.fields[3]) * 0x100000001b3ull;
                }
                std::uint64_t lHash = draw.layout.split ? 1ull : 0ull;
                for (const auto word : draw.layout.keys[0]) lHash = (lHash ^ word) * 0x100000001b3ull;
                for (const auto word : draw.layout.keys[1]) lHash = (lHash ^ word) * 0x100000001b3ull;
                hash ^= vHash ^ (lHash * 0x9e3779b97f4a7c15ull);
                const auto slot = static_cast<std::size_t>(hash ^ (hash >> 17u)) & (drawBuiltCache.size() - 1u);
                const auto& entry = drawBuiltCache[slot];
                if (entry.device == context.device && entry.heap == heap->Layout() && entry.stateRaw == draw.state.get() && entry.stageCount == draw.stages.size() && entry.split == draw.layout.split && entry.vertexHash == vHash && entry.layoutHash == lHash && !entry.state.expired() && !entry.state.owner_before(draw.state) && !draw.state.owner_before(entry.state)) {
                    bool stagesMatch = true;
                    for (std::size_t i = 0; i < draw.stages.size(); ++i) {
                        const auto& st = draw.stages[i].program;
                        if (entry.resultRaws[i] != st.result.get() || entry.stages[i] != static_cast<std::uint32_t>(st.stage) || entry.pushOffsets[i] != st.pushOffset || entry.results[i].expired() || entry.results[i].owner_before(st.result) || st.result.owner_before(entry.results[i])) {
                            stagesMatch = false;
                            break;
                        }
                    }
                    if (stagesMatch) return false;
                }
                const bool pending = drawPipeline(context, draw, true);
                if (!pending) {
                    auto& dst = drawBuiltCache[slot];
                    dst.device = context.device;
                    dst.heap = heap->Layout();
                    dst.stateRaw = draw.state.get();
                    dst.state = draw.state;
                    dst.stageCount = static_cast<std::uint32_t>(draw.stages.size());
                    dst.split = draw.layout.split;
                    dst.vertexHash = vHash;
                    dst.layoutHash = lHash;
                    for (std::size_t i = 0; i < draw.stages.size(); ++i) {
                        const auto& st = draw.stages[i].program;
                        dst.resultRaws[i] = st.result.get();
                        dst.results[i] = st.result;
                        dst.stages[i] = static_cast<std::uint32_t>(st.stage);
                        dst.pushOffsets[i] = st.pushOffset;
                    }
                }
                return pending;
            }
        }
        return drawPipeline(context, draw, true);
    }

    bool drawPipeline(const Context& context, const Resolve::ResolvedDraw& draw, bool deferred) {
        const auto* heap = Resolve::HeapDevice();
        if (heap == nullptr || draw.state == nullptr || draw.stages.empty()) return false;
        std::array<Graphics::CompiledShader, 6> shadersStorage{};
        if (draw.stages.size() > shadersStorage.size()) return false;
        std::size_t shaderCount = 0;
        for (const auto& stage : draw.stages) {
            if (stage.program.result == nullptr) return false;
            shadersStorage[shaderCount++] = {stage.program.stage, stage.program.result.get(), stage.program.pushOffset};
        }
        const std::span<const Graphics::CompiledShader> shaders(shadersStorage.data(), shaderCount);
        Graphics::VertexInputLayout vertexInput;
        const auto& attributes = draw.stages.front().program.vertexAttributes;
        if (!attributes.empty()) {
            vertexInput = Graphics::BuildVertexInputLayout(context, attributes);
            for (std::size_t index = 0; index < attributes.size(); ++index) {
                if (vertexInput.attributes[index].format != Graphics::DecodeVertexFormat(attributes[index]).format) return false;
            }
        }
        Graphics::PipelineSetLayouts sets;
        sets.main = setLayout(context, draw, 0);
        sets.split = draw.layout.split;
        if (sets.split) sets.fragment = setLayout(context, draw, 1);
        const auto mainKey = layoutKeyFor(draw, 0);
        const auto fragmentKey = layoutKeyFor(draw, 1);
        sets.mainKey = mainKey;
        sets.fragmentKey = fragmentKey;
        sets.heap = heap->Layout();
        const auto started = TickClock::now();
        if (deferred) {
            const bool pending = queueDrawPipelineBuild(context, attachedOwner.load(std::memory_order_acquire), draw, vertexInput, sets, shaders);
            drawPrebuildNanoseconds.fetch_add(elapsed(started), std::memory_order_relaxed);
            if (pending) drawPipelinesParked.fetch_add(1, std::memory_order_relaxed);
            return pending;
        }
        static_cast<void>(Graphics::CachedPipeline(context, *draw.state, vertexInput, sets, shaders, VK_IMAGE_LAYOUT_GENERAL));
        drawPrebuildNanoseconds.fetch_add(elapsed(started), std::memory_order_relaxed);
        return false;
    }

    bool NeedsIndirectPrepatch(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
        if (!indirectPrepatchEnabled() || context.recorder == nullptr || !parameters.indirect || draw.state == nullptr || draw.state->stages.mesh.has_value()) return false;
        const auto& args = *parameters.indirect;
        if (args.countIndirect || args.RangeBytes() == 0u || !PatchableArguments(args)) return false;
        using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
        const bool rewritten = args.vertexRule == Rule::Constant || args.instanceRule == Rule::Constant;
        const bool drawsAnyCount = !indirectCountGuardEnabled();
        if (!(rewritten || minOneInstance() || !drawsAnyCount)) return false;
        std::lock_guard lock(mutex);
        const auto serial = context.recorder->OpenBatchSerial();
        const PrepatchedArgumentKey key{draw.operation.queue, draw.operation.submission, draw.operation.packetOffset};
        if (const auto found = prepatchedArguments.find(key); found != prepatchedArguments.end() && found->second.serial == serial) return false;
        return true;
    }

    void PrepatchIndirectArguments(const Context& context, std::span<const IndirectPrepatchItem> items) {
        if (!indirectPrepatchEnabled() || context.recorder == nullptr || items.empty()) return;
        std::lock_guard lock(mutex);
        std::string attachReason;
        if (!attach(context, attachReason) || ring == nullptr || !space.has_value() || ringAddress == 0u) return;
        auto* recorder = context.recorder;
        const auto commands = recorder->Commands();
        const auto serial = recorder->OpenBatchSerial();
        const auto completed = recorder->CompletedThrough();
        if (prepatchedSerial != serial) {
            prepatchedArguments.clear();
            prepatchedSerial = serial;
        }
        bool anyPatched = false;
        using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
        const bool drawsAnyCount = !indirectCountGuardEnabled();
        thread_local std::vector<Graphics::Recorder::DrawArgumentBatchItem> gpuBatch;
        gpuBatch.clear();
        for (const auto& item : items) {
            if (item.draw == nullptr || item.parameters == nullptr || !item.parameters->indirect.has_value() || item.draw->state == nullptr || item.draw->state->stages.mesh.has_value()) continue;
            const auto& args = *item.parameters->indirect;
            const auto bytes = static_cast<std::size_t>(args.RangeBytes());
            if (bytes == 0u || args.countIndirect || !PatchableArguments(args)) continue;
            const bool rewritten = args.vertexRule == Rule::Constant || args.instanceRule == Rule::Constant;
            if (!(rewritten || minOneInstance() || !drawsAnyCount)) continue;
            const PrepatchedArgumentKey key{item.draw->operation.queue, item.draw->operation.submission, item.draw->operation.packetOffset};
            if (const auto found = prepatchedArguments.find(key); found != prepatchedArguments.end() && found->second.serial == serial) continue;
            if (!mirrorPart("args")) continue;
            const auto argumentInput = mirrorInput(args.arguments, bytes);
            if (!argumentInput) continue;
            const bool needsGpuPatch = (rewritten || minOneInstance() || !drawsAnyCount) && !args.countIndirect && ringAddress != 0u && PatchableArguments(args);
            const auto mirrored = needsGpuPatch ? ResidencyService::Get().MirrorSpan(args.arguments, bytes) : std::nullopt;
            const VkDeviceAddress sourceDevice = mirrored.has_value() && mirrored->handle == reinterpret_cast<std::uintptr_t>(argumentInput->buffer) && mirrored->offset == argumentInput->offset ? mirrored->address : 0u;
            if (!(rewritten || sourceDevice != 0u)) continue;
            const auto placed = space->Allocate(bytes, serial, completed);
            if (!placed.has_value()) break;
            const std::uint32_t maxWork = drawsAnyCount ? 0xffffffffu : static_cast<std::uint32_t>(RefusedIndirectDrawWork);
            const Graphics::Recorder::DrawArgumentRules rules{args.count, args.stride / 4u, args.recordBytes / 4u, maxWork, args.vertexRule == Rule::Constant ? 1u : 0u, args.VertexDwordOffset() / 4u, args.vertexConstant, (args.instanceRule == Rule::Constant ? 1u : 0u) | (minOneInstance() ? 2u : 0u), args.InstanceDwordOffset() / 4u, args.instanceConstant};
            if (sourceDevice != 0u) {
                gpuBatch.push_back({sourceDevice, ringAddress + *placed, rules, 0u, 0u});
            } else {
                PatchIndirectArguments(context, commands, args, argumentInput->buffer, argumentInput->offset, ring->Handle(), *placed);
                if (minOneInstance()) {
                    const std::uint32_t one = 1u;
                    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                    for (std::uint32_t record = 0; record < args.count; ++record) context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, ring->Handle(), *placed + static_cast<VkDeviceSize>(record) * args.stride + 4u, 4, &one);
                    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
                }
            }
            prepatchedArguments.insert_or_assign(key, PrepatchedArgument{*placed, bytes, serial});
            totals.patchedArguments++;
            anyPatched = true;
        }
        if (!gpuBatch.empty()) {
            std::optional<std::uint64_t> batchPlaced;
            if (gpuBatch.size() > 1u) {
                const auto batchBytes = std::as_bytes(std::span(gpuBatch));
                batchPlaced = ringWrite(batchBytes, serial, completed);
            }
            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            bool dispatchedBatch = false;
            if (batchPlaced.has_value()) {
                dispatchedBatch = recorder->RecordDrawArgumentsBatch(commands, ringAddress + *batchPlaced, static_cast<std::uint32_t>(gpuBatch.size()), false);
            }
            if (dispatchedBatch) {
                if (indirectCountGuardEnabled()) totals.checkedArguments += gpuBatch.size();
            } else {
                for (const auto& entry : gpuBatch) {
                    if (recorder->RecordDrawArguments(commands, entry.source, entry.arguments, entry.rules, false) && indirectCountGuardEnabled()) totals.checkedArguments++;
                }
            }
        }
        if (anyPatched) Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
    }

    bool Record(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason) {
        const auto waitStarted = TickClock::now();
        std::lock_guard lock(mutex);
        const auto started = TickClock::now();
        totals.drawLockNanoseconds += elapsed(waitStarted) - elapsed(started);
        if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 4u);
        bool recorded = false;
        const auto openSerial = context.recorder != nullptr ? context.recorder->OpenSerial() : 0u;
        try {
            lastHangDrawWork = parameters.indirect ? 0u : static_cast<std::uint64_t>(parameters.indexCount) * std::max(parameters.instanceCount, 1u);
            beginPlanned(draw, false);
            recorded = record(context, draw, parameters, reason);
            if (recorded && context.recorder != nullptr && !draw.stages.empty() && watchesBatchPrograms()) noteBatchWork(*context.recorder, openSerial, "draw", Downgrades::ProgramHash(draw.stages.back().program.codeAddress), lastHangDrawWork, nullptr, nullptr, draw.operation.queue, draw.operation.submission);
            const auto landStarted = TickClock::now();
            totals.drawBodyNanoseconds += elapsed(started) - elapsed(landStarted);
            landWrites();
            scheduleLandings(context);
            totals.drawLandingNanoseconds += elapsed(landStarted);
        } catch (const std::exception& error) {
            reason = std::string("record failed: ") + error.what();
        }
        const auto recordSpent = elapsed(started);
        totals.nanoseconds += recordSpent;
        StageCosts::Note(StageCosts::Stage::Record, recordSpent);
        endPlanned(draw, recorded, recordSpent);
        if (recorded) {
            totals.recorded++;
            noteExtent(draw);
            noteStagesWork(draw, Downgrades::Work::Draw, 0);
            if (!draw.stages.empty()) Downgrades::NoteDrawWork(draw.stages.front().program.codeAddress, draw.stages.back().program.codeAddress, static_cast<std::uint64_t>(parameters.indexCount) * std::max(parameters.instanceCount, 1u), static_cast<bool>(parameters.indirect));
            noteUses(draw, "draw");
            return true;
        }
        noteStages(draw, Downgrades::Kind::Dropped, reason);
        refuse(reason);
        Downgrades::RefuseExistingPath(draw.stages.empty() ? 0u : draw.stages.back().program.codeAddress, "draw", "dropped while recording: " + reason);
        return false;
    }

    void NoteLoopItem(std::uint32_t queue, std::uint64_t run, bool operation) {
        std::lock_guard lock(mutex);
        if (operation && runNotes.SameRun(queue, run) && runNotes.Operations() < RecordPlans::RunNoteOperations) return;
        flushRunNotes(RecordPlans::Flush::RunEnd);
    }

    void FlushRunNotes() {
        std::lock_guard lock(mutex);
        flushRunNotes(RecordPlans::Flush::Idle);
    }

    void NoteRecordFrame() {
        std::lock_guard lock(mutex);
        flushRunNotes(RecordPlans::Flush::Frame);
        tapeRun.open = false;
        RecordPlans::SharedRuns().Close();
        RecordPlans::NoteFlip();
        static_cast<void>(RecordPlans::Shared().EndFrame(RecordPlans::Frame()));
    }

    bool RecordColorMetadataPass(const Context& context, const Graphics::ColorMetadataPass& pass, std::string& reason) {
        std::lock_guard lock(mutex);
        if (context.recorder == nullptr) {
            reason = "no recorder";
            return false;
        }
        if (!attach(context, reason)) return false;
        if (pass.mode != Graphics::ColorMetadataPass::Mode::EliminateFastClear && pass.mode != Graphics::ColorMetadataPass::Mode::DccDecompress) {
            reason = "unsupported color metadata pass mode";
            return false;
        }
        drainSurfaces(context, *context.recorder);
        if (Images::MetadataClearsOn() && metadataClears == nullptr) metadataClears = std::make_unique<Images::MetadataClears>(context);
        auto* table = Resolve::Surfaces();
        for (const auto& color : pass.targets) {
            if (color.samples != 1u) {
                reason = "multisampled color metadata pass";
                return false;
            }
            if (metadataClears != nullptr) metadataClears->NoteTarget(color);
            if (table == nullptr) continue;
            const auto resource = Graphics::SurfaceForTarget(color);
            std::string why;
            const auto key = Images::KeyOf(resource, why);
            if (!key.has_value()) continue;
            const auto found = table->FindResource(key->surface, resource, why);
            if (found.has_value() && found->surface != nullptr) applyMetadataClear(context, found->surface, 0u);
        }
        landWrites();
        scheduleLandings(context);
        return true;
    }

    bool DispatchPipelinePending(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch) {
        if (attachedDevice.load(std::memory_order_acquire) == context.device) attachedOwner.store(&owner, std::memory_order_release);
        std::unique_lock lock(mutex);
        std::string reason;
        if (excludedStages(dispatch, reason) || !dispatchPrecheck(dispatch, reason)) return false;
        const auto key = pipelineKey(dispatch);
        startListReplay(context, owner);
        std::lock_guard pipelineLock(pipelineMutex);
        if (computePipelines.contains(key) || failedPipelines.contains(key)) return false;
        if (!queuePipeline(context, owner, dispatch, key, reason)) return false;
        const auto queued = std::ranges::find_if(pipelineJobs, [&](const PipelineJob& job) { return job.key == key; });
        if (queued != pipelineJobs.end() && queued != pipelineJobs.begin()) std::rotate(pipelineJobs.begin(), queued, std::next(queued));
        totals.pipelinesParked++;
        return true;
    }

    bool DispatchPrecheck(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::string& reason) {
        if (attachedDevice.load(std::memory_order_acquire) == context.device) attachedOwner.store(&owner, std::memory_order_release);
        std::unique_lock lock(mutex);
        const bool excluded = excludedStages(dispatch, reason);
        if (!excluded && dispatchPrecheck(dispatch, reason) && pipelineReady(context, owner, dispatch, lock, reason)) return true;
        if (excluded && !dispatch.stages.empty() && context.recorder != nullptr && probesOutput(dispatch.stages.front().program.codeAddress) && outputProbeDue(dispatch.stages.front().program.codeAddress)) {
            const auto codeAddress = dispatch.stages.front().program.codeAddress;
            for (std::size_t index = 0; index < dispatch.uses.size() && index < dispatch.imageBegin; ++index) {
                const auto& use = dispatch.uses[index];
                if (!use.write || use.size == 0u || use.size > OutputProbeLimitBytes) continue;
                context.recorder->OnComplete([codeAddress, address = use.address, size = use.size] {
                    if (!GuestMemory::Accessible(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(size), false)) return;
                    printOutput(codeAddress, "existing-path", address, std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(size)));
                });
            }
        }
        noteStages(dispatch, Downgrades::Kind::ExistingPath, reason);
        if (!excluded) Downgrades::RefuseExistingPath(dispatch.stages.empty() ? 0u : dispatch.stages.front().program.codeAddress, "dispatch", reason);
        totals.dispatchExisting++;
        const auto key = "existing path dispatch: " + reason.substr(0, 45);
        if (totals.reasons.size() < 24u || totals.reasons.contains(key)) totals.reasons[key]++;
        return false;
    }

    bool RecordDispatch(const Context& context, const Resolve::ResolvedDraw& dispatch, const std::array<std::uint32_t, 3>& groups, std::string& reason) {
        std::lock_guard lock(mutex);
        const auto started = TickClock::now();
        if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 4u);
        bool recorded = false;
        const auto openSerial = context.recorder != nullptr ? context.recorder->OpenSerial() : 0u;
        lastHangArguments = nullptr;
        try {
            beginPlanned(dispatch, true);
            recorded = recordDispatch(context, dispatch, groups, reason);
            if (recorded && context.recorder != nullptr && !dispatch.stages.empty() && watchesBatchPrograms()) {
                char kind[160];
                if (dispatch.operation.dispatch.indirect) std::snprintf(kind, sizeof(kind), "indirect@%llx[record %08x %08x %08x %08x %08x %08x %08x %08x%s]", static_cast<unsigned long long>(lastArgumentsAddress), lastArgumentsCpu[0], lastArgumentsCpu[1], lastArgumentsCpu[2], lastArgumentsCpu[3], lastArgumentsCpu[4], lastArgumentsCpu[5], lastArgumentsCpu[6], lastArgumentsCpu[7], lastArgumentsGpu ? " gpu" : "");
                else std::snprintf(kind, sizeof(kind), "dispatch");
                noteBatchWork(*context.recorder, openSerial, kind, Downgrades::ProgramHash(dispatch.stages.front().program.codeAddress), static_cast<std::uint64_t>(groups[0]) * groups[1] * groups[2], lastHangArguments, lastHangArguments != nullptr ? hangArguments : nullptr, dispatch.operation.queue, dispatch.operation.submission);
            }
            landWrites();
            scheduleLandings(context);
        } catch (const std::exception& error) {
            reason = std::string("record failed: ") + error.what();
        }
        totals.dispatchNanoseconds += elapsed(started);
        endPlanned(dispatch, recorded, elapsed(started));
        if (recorded) {
            totals.dispatches++;
            const bool indirect = dispatch.operation.dispatch.indirect;
            noteStagesWork(dispatch, indirect ? Downgrades::Work::IndirectDispatch : Downgrades::Work::Dispatch, indirect ? 0u : static_cast<std::uint64_t>(groups[0]) * groups[1] * groups[2]);
            noteUses(dispatch, "dispatch");
            return true;
        }
        noteStages(dispatch, Downgrades::Kind::Dropped, reason);
        refuse("dispatch " + reason);
        Downgrades::RefuseExistingPath(dispatch.stages.empty() ? 0u : dispatch.stages.front().program.codeAddress, "dispatch", "dropped while recording: " + reason);
        return false;
    }

    void probeOutputs(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, const Resolve::ResolvedDraw& dispatch, std::uint64_t codeAddress, bool inputs = false) {
        auto& residency = ResidencyService::Get();
        const auto copy = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
        if (!inputs) std::fprintf(stderr, "[recode-output-at] %016llx submission %llu\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), static_cast<unsigned long long>(dispatch.operation.submission));
        const auto written = [&](const auto& read) {
            for (std::size_t index = 0; index < dispatch.uses.size() && index < dispatch.imageBegin; ++index) {
                const auto& use = dispatch.uses[index];
                if (use.write && use.address < read.address + read.size && read.address < use.address + use.size) return true;
            }
            return false;
        };
        for (std::size_t index = 0; index < dispatch.uses.size() && index < dispatch.imageBegin; ++index) {
            const auto& use = dispatch.uses[index];
            if (use.write == inputs || use.size == 0u || use.size > OutputProbeLimitBytes) continue;
            if (inputs && written(use)) continue;
            static const bool windows = std::getenv("APS5_RECODE_PROBE_WINDOW") != nullptr;
            for (std::uint64_t base = use.address - 32u; windows && inputs && use.size <= 8u && base <= use.address; base += 32u) {
                const auto span = residency.Translate(base, 32u);
                if (!span || span->handle == 0u) continue;
                auto window = std::make_shared<Graphics::Buffer>(context, 32u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                const VkBufferCopy windowRegion{span->offset, 0, 32u};
                copy(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span->handle)), window->Handle(), 1, &windowRegion);
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT);
                recorder.Keep(window);
                recorder.OnComplete([window, codeAddress, base] { printOutput(codeAddress, "window-mirror", base, window->Bytes()); });
                if (GuestMemory::Accessible(reinterpret_cast<const std::byte*>(base), 32u, false)) printOutput(codeAddress, "window-guest", base, std::span(reinterpret_cast<const std::byte*>(base), 32u));
            }
            VkBuffer source = VK_NULL_HANDLE;
            VkDeviceSize offset = 0;
            const char* where = inputs ? "residency-input" : "residency";
            if (const auto span = residency.Translate(use.address, use.size)) {
                source = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span->handle));
                offset = span->offset;
            }
            if (source == VK_NULL_HANDLE) continue;
            auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(use.size), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            const VkBufferCopy region{offset, 0, use.size};
            copy(commands, source, buffer->Handle(), 1, &region);
            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT);
            recorder.Keep(buffer);
            recorder.OnComplete([buffer, codeAddress, address = use.address, where] { printOutput(codeAddress, where, address, buffer->Bytes()); });
        }
    }

    void probeArguments(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t address, VkBuffer used, VkDeviceSize usedOffset, std::uint64_t codeAddress) {
        constexpr VkDeviceSize bytes = 3u * sizeof(std::uint32_t);
        auto& residency = ResidencyService::Get();
        const auto copy = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
        const auto read = [&](VkBuffer source, VkDeviceSize offset, const char* where) {
            auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(bytes), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            const VkBufferCopy region{offset, 0, bytes};
            copy(commands, source, buffer->Handle(), 1, &region);
            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT);
            recorder.Keep(buffer);
            recorder.OnComplete([buffer, codeAddress, address, where] { printOutput(codeAddress, where, address, buffer->Bytes()); });
        };
        read(used, usedOffset, ring != nullptr && used == ring->Handle() ? "arguments-used-snapshot" : "arguments-used-residency");
        if (const auto span = residency.Translate(address, bytes)) read(reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span->handle)), span->offset, "arguments-in-residency");
    }

    void traceSmallReads(const Resolve::ResolvedDraw& work) {
        static const char* listed = std::getenv("APS5_RECODE_TRACE_READS");
        if (listed == nullptr || work.stages.empty()) return;
        const auto hash = Downgrades::ProgramHash(work.stages.back().program.codeAddress);
        if (!Downgrades::ListedHash(listed, hash)) return;
        static std::atomic<std::uint32_t> lines{0};
        if (lines.fetch_add(1, std::memory_order_relaxed) >= 20000u) return;
        std::string line;
        char text[160];
        std::snprintf(text, sizeof(text), "[recode-reads] %.3f s %016llx:", static_cast<double>(elapsed(processStart())) / 1e9, static_cast<unsigned long long>(hash));
        line += text;
        for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
            const auto& use = work.uses[index];
            if (use.write || use.size == 0u || use.size > 64u) continue;
            std::snprintf(text, sizeof(text), " 0x%llx:", static_cast<unsigned long long>(use.address));
            line += text;
            if (!Protector::Readable(use.address) || !Protector::Readable(use.address + use.size - 1u)) {
                line += " unreadable";
                continue;
            }
            for (std::uint64_t at = 0; at + 8u <= use.size; at += 8u) {
                std::uint64_t value = 0;
                std::memcpy(&value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(use.address + at)), sizeof(value));
                std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(value));
                line += text;
            }
        }
        std::fprintf(stderr, "%s\n", line.c_str());
    }

    struct CensusWatched {
        std::mutex mutex;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
        std::atomic<bool> any{false};
    };

    static CensusWatched& censusWatched() {
        static CensusWatched watched;
        return watched;
    }

    static void watchCensusRange(std::uint64_t address, std::uint64_t bytes) {
        auto& watched = censusWatched();
        std::lock_guard lock(watched.mutex);
        if (watched.ranges.size() >= 8u || std::ranges::any_of(watched.ranges, [&](const auto& range) { return range.first == address; })) return;
        watched.ranges.emplace_back(address, bytes);
        watched.any.store(true, std::memory_order_release);
        std::fprintf(stderr, "[recode-writer] watching writers of bad census input 0x%llx+0x%llx\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
    }

    static void watchRecordEvent(const char* event, const Images::Surface& record, std::uint64_t program, const std::string& detail = {}) {
        auto& watched = censusWatched();
        if (!watched.any.load(std::memory_order_acquire)) return;
        {
            std::lock_guard lock(watched.mutex);
            if (std::ranges::none_of(watched.ranges, [&](const auto& range) { return range.first < record.key.address + record.key.bytes && record.key.address < range.first + range.second; })) return;
        }
        static std::atomic<std::uint32_t> lines{0};
        if (lines.fetch_add(1, std::memory_order_relaxed) >= 400u) return;
        const auto& key = record.key;
        std::fprintf(stderr, "[recode-watch-record] %s record %p 0x%llx+0x%llx %ux%ux%u mips %u format %u tile %u dimension %u pitch %u xor %u gpu-newer %u mirror-stale %u by %016llx%s%s\n", event, static_cast<const void*>(&record), static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.depth, key.mips, key.format, key.tileMode, key.dimension, key.pitch, key.pipeBankXor, record.gpuNewer ? 1u : 0u, record.mirrorStale ? 1u : 0u, static_cast<unsigned long long>(program), detail.empty() ? "" : ": ", detail.c_str());
    }

    void traceWriters(const Resolve::ResolvedDraw& work, const char* what) {
        static const std::vector<std::pair<std::uint64_t, std::uint64_t>> watched = [] {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> parsed;
            const char* value = std::getenv("APS5_RECODE_TRACE_WRITERS");
            for (const char* at = value; at != nullptr && *at != '\0';) {
                char* end = nullptr;
                const auto address = std::strtoull(at, &end, 16);
                if (end == at) break;
                std::uint64_t bytes = 1;
                if (*end == ':') {
                    const char* size = end + 1;
                    bytes = std::max<std::uint64_t>(std::strtoull(size, &end, 16), 1u);
                }
                parsed.emplace_back(address, bytes);
                at = *end == ',' ? end + 1 : end;
            }
            return parsed;
        }();
        auto& found = censusWatched();
        if ((watched.empty() && !found.any.load(std::memory_order_acquire)) || work.stages.empty()) return;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges = watched;
        if (found.any.load(std::memory_order_acquire)) {
            std::lock_guard lock(found.mutex);
            ranges.insert(ranges.end(), found.ranges.begin(), found.ranges.end());
        }
        const auto program = Downgrades::ProgramHash(work.stages.back().program.codeAddress);
        for (std::size_t index = 0; index < work.uses.size(); ++index) {
            const auto& use = work.uses[index];
            if (!use.write) continue;
            for (const auto& [address, bytes] : ranges) {
                if (use.address >= address + bytes || address >= use.address + use.size) continue;
                if (!writersSeen.insert({program, use.address}).second) continue;
                const char* kind = index >= work.imageBegin ? "image" : index >= work.targetBegin && index < work.targetEnd ? "target" : "memory";
                std::fprintf(stderr, "[recode-writer] %016llx %s writes %s 0x%llx+0x%llx over 0x%llx\n", static_cast<unsigned long long>(program), what, kind, static_cast<unsigned long long>(use.address), static_cast<unsigned long long>(use.size), static_cast<unsigned long long>(address));
            }
        }
    }

    void noteUses(const Resolve::ResolvedDraw& work, const char* what) {
        traceSmallReads(work);
        traceSourceWrites(work);
        traceWriters(work, what);
        if (!Downgrades::Active() || work.stages.empty()) return;
        const auto code = work.stages.back().program.codeAddress;
        if (!usesNoted.insert(code).second) return;
        std::string line = "[recode-uses] ";
        char text[96];
        std::snprintf(text, sizeof(text), "%016llx %s:", static_cast<unsigned long long>(Downgrades::ProgramHash(code)), what);
        line += text;
        constexpr std::size_t Shown = 28;
        std::size_t memoryShown = 0;
        std::size_t memoryHidden = 0;
        for (const bool memoryPass : {false, true}) {
            for (std::size_t index = 0; index < work.uses.size(); ++index) {
                const auto& use = work.uses[index];
                const bool memory = index < work.imageBegin && !(index >= work.targetBegin && index < work.targetEnd);
                if (memory != memoryPass) continue;
                if (memory && memoryShown++ >= Shown) {
                    ++memoryHidden;
                    continue;
                }
                const char* kind = !memory && index >= work.imageBegin ? "image" : memory ? "memory" : "target";
                std::snprintf(text, sizeof(text), " %s %s 0x%llx+0x%llx", use.write ? "WRITE" : "read", kind, static_cast<unsigned long long>(use.address), static_cast<unsigned long long>(use.size));
                line += text;
            }
        }
        if (memoryHidden != 0u) line += " ... " + std::to_string(memoryHidden) + " more memory ranges";
        for (const auto& stage : work.stages) {
            if (stage.program.variant == nullptr) continue;
            const auto& infos = stage.program.variant->info.info.knownBuffers;
            const auto written = static_cast<std::size_t>(std::ranges::count_if(infos, [](const ShaderRecompiler::KnownBuffer& known) { return known.written; }));
            line += "; known buffers " + std::to_string(infos.size()) + " (" + std::to_string(written) + " written), stores through addresses " + (stage.program.result != nullptr && Graphics::ShaderStoresThroughAddresses(stage.program.result->spirv) ? "yes" : "no");
        }
        std::fprintf(stderr, "%s\n", line.c_str());
    }

    const std::array<std::uint64_t, 9>& RecordSplits() const {
        return totals.recordSplit;
    }

    std::pair<std::uint64_t, std::uint64_t> PassCounts() const {
        return {totals.passesBegun, totals.passFeedback};
    }

    std::string Line() {
        std::lock_guard lock(mutex);
        printArgumentCensus();
        printExistingPackets();
        std::fprintf(stderr, "%s\n", StageCosts::Line(ResidencyService::Get().Frame()).c_str());
        if (const auto census = StreamMemory::CensusLine(); !census.empty()) std::fputs(census.c_str(), stderr);
        if (auto replay = StructKey::CensusLine(); !replay.empty()) {
            while (!replay.empty() && replay.back() == '\n') replay.pop_back();
            replay += Resolve::Plans::CensusText();
            replay += '\n';
            std::fputs(replay.c_str(), stderr);
        }
        if (const auto lists = ReadLists::CensusLine(ResidencyService::Get().Frame()); !lists.empty()) std::fputs(lists.c_str(), stderr);
        if (const auto planned = RecordPlans::CensusLine(); !planned.empty()) std::fputs(planned.c_str(), stderr);
        if (const auto writes = HostWrites::CensusLine(); !writes.empty()) std::fputs(writes.c_str(), stderr);
        if (!totals.sampledCreations.empty()) {
            std::vector<std::pair<std::uint64_t, std::string>> top;
            for (const auto& [shape, count] : totals.sampledCreations) top.emplace_back(count, shape);
            std::ranges::sort(top, std::greater<>());
            std::string line = "[recode-sampled-creations] records made from memory for a sampled read, most repeated:";
            for (std::size_t index = 0; index < top.size() && index < 12u; ++index) line += " [" + std::to_string(top[index].first) + "x " + top[index].second + "]";
            std::fprintf(stderr, "%s; %zu shapes\n", line.c_str(), top.size());
            totals.sampledCreations.clear();
        }
        if (!totals.shapeHandOvers.empty()) {
            std::vector<std::pair<std::uint64_t, const ShapeHandOverKey*>> top;
            top.reserve(totals.shapeHandOvers.size());
            for (const auto& [key, count] : totals.shapeHandOvers) top.emplace_back(count, &key);
            std::ranges::sort(top, [](const auto& a, const auto& b) { return a.first > b.first; });
            std::string line = "[recode-shape-handovers] records retired for another shape, most repeated:";
            if (shadowsGhosts()) {
                const auto mib = [](std::uint64_t bytes) { return static_cast<double>(bytes) / 1048576.0; };
                std::fprintf(stderr, "[recode-ghost-shadow] partial buffer-write hand-overs %llu (%.0f MiB of records, %.0f MiB under the writers, %llu wholly covered); later wholly overwritten %llu (%.0f MiB); flushed by a buffer read %llu (%.0f MiB of records, %.0f MiB live), by a record seeded from memory %llu (%.0f, %.0f live), by age %llu (%.0f, %.0f live); held %zu, peak %zu (%.0f MiB)\n",
                             static_cast<unsigned long long>(totals.shadowsMade), mib(totals.shadowRecordBytes), mib(totals.shadowOverlapBytes), static_cast<unsigned long long>(totals.shadowsWhole), static_cast<unsigned long long>(totals.shadowsClobbered), mib(totals.shadowClobberedBytes),
                             static_cast<unsigned long long>(totals.shadowFlushes[0]), mib(totals.shadowFlushRecordBytes[0]), mib(totals.shadowFlushLiveBytes[0]), static_cast<unsigned long long>(totals.shadowFlushes[1]), mib(totals.shadowFlushRecordBytes[1]), mib(totals.shadowFlushLiveBytes[1]),
                             static_cast<unsigned long long>(totals.shadowFlushes[2]), mib(totals.shadowFlushRecordBytes[2]), mib(totals.shadowFlushLiveBytes[2]), shadowGhosts.size(), shadowPeak, mib(shadowPeakBytes));
                shadowPeak = shadowGhosts.size();
                shadowPeakBytes = 0;
            }
            if (pendingGhostsEnabled() && (totals.pendingGhostsDeferred != 0u || !pendingGhosts.empty())) {
                const auto mib = [](std::uint64_t bytes) { return static_cast<double>(bytes) / 1048576.0; };
                std::fprintf(stderr, "[recode-ghosts] deferred %llu, dropped %llu (%.1f MiB saved), flushed %llu (%.1f MiB: unattributed %llu/%.1f, reader %llu/%.1f, writer %llu/%.1f, seed %llu/%.1f, cap %llu/%.1f, age %llu/%.1f, other %llu/%.1f), held %zu (%.1f MiB)",
                             static_cast<unsigned long long>(totals.pendingGhostsDeferred), static_cast<unsigned long long>(totals.pendingGhostsDropped), mib(totals.pendingGhostsSavedBytes),
                             static_cast<unsigned long long>(totals.pendingGhostsFlushed), mib(totals.pendingGhostsFlushedBytes),
                             static_cast<unsigned long long>(totals.pendingGhostsFlushCount[0]), mib(totals.pendingGhostsFlushBytes[0]),
                             static_cast<unsigned long long>(totals.pendingGhostsFlushCount[1]), mib(totals.pendingGhostsFlushBytes[1]),
                             static_cast<unsigned long long>(totals.pendingGhostsFlushCount[2]), mib(totals.pendingGhostsFlushBytes[2]),
                             static_cast<unsigned long long>(totals.pendingGhostsFlushCount[3]), mib(totals.pendingGhostsFlushBytes[3]),
                             static_cast<unsigned long long>(totals.pendingGhostsFlushCount[4]), mib(totals.pendingGhostsFlushBytes[4]),
                             static_cast<unsigned long long>(totals.pendingGhostsFlushCount[5]), mib(totals.pendingGhostsFlushBytes[5]),
                             static_cast<unsigned long long>(totals.pendingGhostsFlushCount[6]), mib(totals.pendingGhostsFlushBytes[6]),
                             pendingGhosts.size(), mib(pendingGhostBytes));
                if (!totals.pendingGhostsUnattributedPrograms.empty()) {
                    std::vector<std::pair<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>>> culprits(totals.pendingGhostsUnattributedPrograms.begin(), totals.pendingGhostsUnattributedPrograms.end());
                    std::ranges::sort(culprits, [](const auto& a, const auto& b) { return a.second.second != b.second.second ? a.second.second > b.second.second : a.second.first > b.second.first; });
                    std::fprintf(stderr, "; top unattributed:");
                    for (std::size_t idx = 0; idx < culprits.size() && idx < 6u; ++idx) {
                        std::fprintf(stderr, " [%016llx %llux %.1f MiB]", static_cast<unsigned long long>(culprits[idx].first), static_cast<unsigned long long>(culprits[idx].second.first), mib(culprits[idx].second.second));
                    }
                }
                std::fputc(10, stderr);
            }
            for (std::size_t index = 0; index < top.size() && index < 8u; ++index) {
                const auto& key = *top[index].second;
                char pair[320];
                if (key.bufferWrite) {
                    std::snprintf(pair, sizeof(pair), "buffer write 0x%llx+0x%llx by %016llx retired %ux%ux%u mips %u format %u at +0x%llx", static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), static_cast<unsigned long long>(key.programHash), key.heldWidth, key.heldHeight, key.heldDepth, key.heldMips, key.heldFormat, 0ull);
                } else {
                    const int written = std::snprintf(pair, sizeof(pair), "%s %ux%ux%u mips %u format %u dim %u by %016llx retired %ux%ux%u mips %u format %u dim %u", key.origin != nullptr ? key.origin : "", key.width, key.height, key.depth, key.mips, key.format, key.dimension, static_cast<unsigned long long>(key.programHash), key.heldWidth, key.heldHeight, key.heldDepth, key.heldMips, key.heldFormat, key.heldDimension);
                    if (written > 0 && static_cast<std::size_t>(written) < sizeof(pair) && key.sameShape) {
                        std::snprintf(pair + written, sizeof(pair) - static_cast<std::size_t>(written), " (address %+lld, bytes %llu/%llu, tile %u/%u, pitch %u/%u, xor %u/%u)", static_cast<long long>(key.delta), static_cast<unsigned long long>(key.bytes), static_cast<unsigned long long>(key.heldBytes), key.tileMode, key.heldTileMode, key.pitch, key.heldPitch, key.pipeBankXor, key.heldPipeBankXor);
                    }
                }
                line += " [" + std::to_string(top[index].first) + "x asked " + pair + "]";
            }
            std::fprintf(stderr, "%s\n", line.c_str());
            totals.shapeHandOvers.clear();
        }
        std::fprintf(stderr, "[recode-record-split] ms: write-backs for readers %.1f, hand-overs for writers %.1f, deferred images %.1f; inputs %.1f, targets and pipeline %.1f, open batch %.1f, input copies and sets %.1f, push and draw inputs %.1f, uploads and stores %.1f, pass access %.1f, start pass %.1f, binds and draw %.1f\n", totals.preSplit[0] / 1e6, totals.preSplit[1] / 1e6, totals.preSplit[2] / 1e6, totals.recordSplit[0] / 1e6, totals.recordSplit[1] / 1e6, totals.recordSplit[2] / 1e6, totals.recordSplit[3] / 1e6, totals.recordSplit[4] / 1e6, totals.recordSplit[5] / 1e6, totals.recordSplit[6] / 1e6, totals.recordSplit[7] / 1e6, totals.recordSplit[8] / 1e6);
        std::fprintf(stderr, "[recode-dispatch-split] ms: pre %.1f, deferred %.1f, sets and known %.1f, decode and uploads %.1f, dispatch %.1f, post %.1f\n", totals.dispatchSplit[0] / 1e6, totals.dispatchSplit[1] / 1e6, totals.dispatchSplit[2] / 1e6, totals.dispatchSplit[3] / 1e6, totals.dispatchSplit[4] / 1e6, totals.dispatchSplit[5] / 1e6);
        std::fprintf(stderr, "[recode-hot-split] ms: unmapped %.1f, dirtyCheck %.1f, consumeIn %.1f, uploads %.1f; dispCopy %.1f, dispTable %.1f, storage %.1f, sampled %.1f\n", totals.hotSplit[0] / 1e6, totals.hotSplit[1] / 1e6, totals.hotSplit[2] / 1e6, totals.hotSplit[3] / 1e6, totals.hotSplit[4] / 1e6, totals.hotSplit[5] / 1e6, totals.hotSplit[6] / 1e6, totals.hotSplit[7] / 1e6);
        std::fprintf(stderr, "[recode-detail-split] ms: table(retire %.1f, changed %.1f, rebind %.1f, build %.1f); known(sets %.1f, serve %.1f, copy %.1f, args %.1f)\n", totals.tableSplit[0] / 1e6, totals.tableSplit[1] / 1e6, totals.tableSplit[2] / 1e6, totals.tableSplit[3] / 1e6, totals.knownSplit[0] / 1e6, totals.knownSplit[1] / 1e6, totals.knownSplit[2] / 1e6, totals.knownSplit[3] / 1e6);
        std::fprintf(stderr, "[recode-sub-split] ms: serve(write %.1f, pages %.1f, owned %.1f, mapped %.1f); rebind(setup %.1f, hit %.1f, miss %.1f, storage %.1f); dpre(guard %.1f, tape %.1f, wb %.1f, ho %.1f)\n", totals.serveSub[0] / 1e6, totals.serveSub[1] / 1e6, totals.serveSub[2] / 1e6, totals.serveSub[3] / 1e6, totals.rebindSub[0] / 1e6, totals.rebindSub[1] / 1e6, totals.rebindSub[2] / 1e6, totals.rebindSub[3] / 1e6, totals.dispatchPreSplit[0] / 1e6, totals.dispatchPreSplit[1] / 1e6, totals.dispatchPreSplit[2] / 1e6, totals.dispatchPreSplit[3] / 1e6);
        if (surfaceDetiler != nullptr) {
            const auto detile = surfaceDetiler->TakeCounts();
            std::fprintf(stderr, "[recode-drain-split] calls %llu, surfaces %llu (%.1f MiB), disp %llu; ms: serve %.1f, upload %.1f, direct %.1f, throughBuf %.1f; scratch %llu hits / %llu misses\n", static_cast<unsigned long long>(detile.recordCalls), static_cast<unsigned long long>(detile.surfaces), static_cast<double>(detile.bytes) / 1048576.0, static_cast<unsigned long long>(detile.dispatches), static_cast<double>(detile.serveNs) / 1e6, static_cast<double>(detile.uploadNs) / 1e6, static_cast<double>(detile.directNs) / 1e6, static_cast<double>(detile.throughBufNs) / 1e6, static_cast<unsigned long long>(detile.scratchHits), static_cast<unsigned long long>(detile.scratchMisses));
        }
        const auto pipelineCounts = takePipelineCounts();
        char text[768];
        const auto draws = totals.recorded + totals.refused;
        const auto ring = space.has_value() ? space->TakeCounts() : RingCounts{};
        std::snprintf(text, sizeof(text), "[recode-record] %llu recorded, %llu dropped, %llu to the existing path, %.1f us per draw; %llu indirect (%llu argument snapshots); ring %llu allocations, %.1f MiB, %llu wraps, %llu full; %llu descriptor pools", static_cast<unsigned long long>(totals.recorded), static_cast<unsigned long long>(totals.refused), static_cast<unsigned long long>(totals.existing), draws == 0 ? 0.0 : static_cast<double>(totals.nanoseconds) / 1000.0 / static_cast<double>(draws), static_cast<unsigned long long>(totals.indirect), static_cast<unsigned long long>(totals.snapshotArguments), static_cast<unsigned long long>(ring.allocations), static_cast<double>(ring.bytes) / 1048576.0, static_cast<unsigned long long>(ring.wraps), static_cast<unsigned long long>(ring.full), static_cast<unsigned long long>(totals.pools));
        std::string line = text;
        line += "; linear target stores " + std::to_string(totals.linearStores);
        line += "; batch moved before the pass " + std::to_string(totals.batchMoves);
        line += "; passes " + std::to_string(totals.passesBegun) + " begun, " + std::to_string(totals.passesContinued) + " draws continued, " + std::to_string(totals.passFeedback) + " broken by a target read";
        line += " (begun after:";
        for (std::size_t index = 1; index < Graphics::PassBreakCount; ++index) {
            if (totals.passBreaks[index] != 0u) line += std::string(" ") + Graphics::PassBreakNames[index] + " " + std::to_string(totals.passBreaks[index]);
        }
        line += "; forced by incomplete " + std::to_string(totals.forcedIncomplete) + ", image stores " + std::to_string(totals.forcedStores) + ", indirect in place " + std::to_string(totals.forcedIndirect) + ", indirect count " + std::to_string(totals.forcedCount) + ")";
        line += "; storage images written by draws " + std::to_string(totals.drawStorageWrites);
        line += "; small known writes stored straight through their import " + std::to_string(totals.directWrites) + " (" + std::to_string(smallWrites.size()) + " addresses seen)";
        line += "; target memo " + std::to_string(totals.targetMemoHits) + " hits, " + std::to_string(totals.targetMemoMisses) + " misses (not remembered " + std::to_string(totals.targetMemoRefusals[0]) + ", another pass " + std::to_string(totals.targetMemoRefusals[1]) + ", diagnostics " + std::to_string(totals.targetMemoRefusals[2]) + ", metadata clears pending " + std::to_string(totals.targetMemoRefusals[3]) + ", a surface retired " + std::to_string(totals.targetMemoRefusals[4]) + ", other colours " + std::to_string(totals.targetMemoRefusals[5]) + ", other depth " + std::to_string(totals.targetMemoRefusals[6]) + ", record retired " + std::to_string(totals.targetMemoRefusals[7]) + "); " + std::to_string(totals.deferredReads) + " draws with reads bound at record";
        line += "; decode reads " + std::to_string(totals.quietDecodeReads) + " clean without the page table's lock, " + std::to_string(totals.lockedDecodeReads) + " checked under it";
        line += "; draw store flushes " + std::to_string(totals.storeFlushNanoseconds / 1000000u) + " ms, decode reads and uploads " + std::to_string(totals.decodeReadNanoseconds / 1000000u) + " ms, compare flushes " + std::to_string(totals.compareFlushNanoseconds / 1000000u) + " ms";
        line += "; residency updates landed " + std::to_string(totals.residencyLands) +"; known-write landings joined to their batch's " + std::to_string(totals.landingsJoined);
        line += "; known buffers " + std::to_string(totals.knownServed) + " served, " + std::to_string(totals.knownMapped) + " mapped (" + std::to_string(totals.knownPaged) + " paged in), " + std::to_string(totals.knownCopied) + " copied (" + std::to_string(totals.knownPendingOverlays) + " over unlanded GPU writes with " + std::to_string(totals.knownPendingPieces) + " pieces from the mirror, " + std::to_string(totals.knownPendingFromGuest) + " over unlanded GPU writes taken whole from guest memory (" + std::to_string(totals.knownPendingCopyRefused) + " of those refused: not committed or GPU-owned pages), " + std::to_string(totals.knownGpuWritten) + " GPU-written ranges not copied, " + std::to_string(totals.knownDirtyCopies) + " CPU-dirty ranges a compute program would have read from its owned region), " + std::to_string(totals.knownRefused) + " unresolved, " + std::to_string(totals.knownPrefixes) + " bound to their mapped prefix (" + std::to_string(totals.importExtensions) + " chunks moved to their written import to make a known buffer contiguous, " + std::to_string(totals.knownSwitches) + " of them from residency), " + std::to_string(totals.knownSkipped) + " skipped (" + std::to_string(totals.knownPointers) + " of them pointers); known writes " + std::to_string(totals.knownWritten) + " direct (" + std::to_string(totals.knownWriteBytes >> 10u) + " KiB landed), " + std::to_string(totals.knownWriteLookups) + " through the page table, " + std::to_string(totals.knownWriteNotesSkipped) + " repeat notes skipped, " + std::to_string(totals.copyBacks) + " copied back to their import after the dispatch (" + std::to_string(totals.copyBackBytes >> 20u) + " MiB, " + std::to_string(totals.copyBackCovered >> 10u) + " KiB of written pieces not landed, " + std::to_string(totals.importsReturned) + " chunks returned from their import, " + std::to_string(totals.residencyRefreshes) + " residency refreshes before the dispatch, " + std::to_string(totals.refreshKeptPages) + " GPU-written pages kept from them)";
        line += "; draw inputs " + std::to_string(totals.inputsWritten) + " after CPU writes (" + std::to_string(totals.inputsCopied) + " copied into the ring), " + std::to_string(totals.inputsMirrored) + " read from the mirror, " + std::to_string(totals.inputsAliased) + " aliased, " + std::to_string(totals.inputsMerged) + " served with an overlapping input";
        std::snprintf(text, sizeof(text), "; draw phases surfaces %.1f ms, targets %.1f ms (colour %.1f, depth %.1f, drain %.1f), pipelines %.1f ms, owned uploads %.1f ms", static_cast<double>(totals.surfaceNanoseconds) / 1e6, static_cast<double>(totals.targetNanoseconds) / 1e6, static_cast<double>(totals.targetColorNanoseconds) / 1e6, static_cast<double>(totals.targetDepthNanoseconds) / 1e6, static_cast<double>(totals.targetDrainNanoseconds) / 1e6,static_cast<double>(totals.graphicsPipelineNanoseconds) / 1e6, static_cast<double>(totals.uploadNanoseconds) / 1e6);
        line += text;
        std::snprintf(text, sizeof(text), "; dispatches %llu recorded (%llu indirect, %llu storage images written, %llu overlapped with the one before, %llu after other commands, %llu in conflict with the run), %llu to the existing path, %.1f us per dispatch; compute pipelines %zu held, %llu queued (%llu ahead of recording), %llu built in %.1f ms, %zu building, %zu failed", static_cast<unsigned long long>(totals.dispatches), static_cast<unsigned long long>(totals.indirectDispatches), static_cast<unsigned long long>(totals.storageWrites), static_cast<unsigned long long>(totals.dispatchesOverlapped), static_cast<unsigned long long>(totals.dispatchesAfterOther), static_cast<unsigned long long>(totals.dispatchesInConflict), static_cast<unsigned long long>(totals.dispatchExisting), totals.dispatches == 0 ? 0.0 : static_cast<double>(totals.dispatchNanoseconds) / 1000.0 / static_cast<double>(totals.dispatches), pipelineCounts.held, static_cast<unsigned long long>(pipelinesQueued.load(std::memory_order_relaxed)), static_cast<unsigned long long>(pipelinesPrebuilt.load(std::memory_order_relaxed)), static_cast<unsigned long long>(pipelineCounts.built), static_cast<double>(pipelineCounts.nanoseconds) / 1e6, pipelineCounts.building, pipelineCounts.failed);
        line += text;
        line += "; pipeline builders " + std::to_string(pipelineCounts.builders) + " threads, at most " + std::to_string(pipelineCounts.mostAtOnce) + " builds at once, " + std::to_string(pipelinesReplayed.load(std::memory_order_relaxed)) + " built from the list";
        std::snprintf(text, sizeof(text), "; table maps %llu hits, %llu uploads (%.1f MiB), %llu retired, %zu held (%.1f MiB); table images %llu reused, %llu bound (%llu whole), %llu elements bound, %llu checked for a refresh, %llu depth kept, %llu retired, %zu held, %llu rebased (%llu elements kept, %llu changed), elements stale %llu touched and %llu unbound; compressed records beside another format %llu; consumes for CPU-written mirror inputs %llu",static_cast<unsigned long long>(totals.mapHits), static_cast<unsigned long long>(totals.mapUploads), static_cast<double>(totals.mapUploadBytes) / 1048576.0, static_cast<unsigned long long>(totals.mapRetired), maps.size(), static_cast<double>(mapBytes) / 1048576.0, static_cast<unsigned long long>(totals.tableImageHits), static_cast<unsigned long long>(totals.tableImageBuilds), static_cast<unsigned long long>(totals.tableImageWhole), static_cast<unsigned long long>(totals.tableImageBinds), static_cast<unsigned long long>(totals.tableImageRefreshes), static_cast<unsigned long long>(totals.tableImageDepthKept), static_cast<unsigned long long>(totals.tableImageRetired), tableImages.size(), static_cast<unsigned long long>(totals.tableImageRebased), static_cast<unsigned long long>(totals.tableImageRebasedKept), static_cast<unsigned long long>(totals.tableImageRebasedChanged), static_cast<unsigned long long>(totals.tableImageStaleTouched), static_cast<unsigned long long>(totals.tableImageStaleUnbound), static_cast<unsigned long long>(totals.compressedAliases), static_cast<unsigned long long>(inputConsumes().load(std::memory_order_relaxed)));
        line += text;
        line += "; table retirement full sweeps " + std::to_string(totals.tableRetirementFullSweeps) + ", records indexed to tables " + std::to_string(recordTables.size()) + "; tessellated draws " + std::to_string(totals.tessellationDraws) + "; whole table builds new " + std::to_string(totals.tableWholeNew) + ", for a depth change " + std::to_string(totals.tableWholeDepth) + "; depth-only refreshes " + std::to_string(totals.tableDepthRefreshes) + " rebinding " + std::to_string(totals.tableDepthRebinds) + " positions";
        line += "; table image entries dropped for retired records " + std::to_string(totals.tableImageEntriesDropped);
        line += "; record ranges noted GPU-written for the memory core " + std::to_string(totals.recordRangesNoted) + "; surfaces promoted to storage/mutable " + std::to_string(totals.surfacesPromoted) + " (metadata " + std::to_string(totals.surfacesPromotedBy[0]) + ", feedback " + std::to_string(totals.surfacesPromotedBy[1]) + ", target format " + std::to_string(totals.surfacesPromotedBy[2]) + ", storage " + std::to_string(totals.surfacesPromotedBy[3]) + ", sampled format " + std::to_string(totals.surfacesPromotedBy[4]) + ", display " + std::to_string(totals.surfacesPromotedBy[5]) + "); records made for a sampled shape after a hand-over " + std::to_string(totals.sampledRecordsCreated) + " (table images kept as placeholders after a write of another shape " + std::to_string(totals.tableOverwrittenKept) + ", bound again to a record of their shape " + std::to_string(totals.tableOverwrittenRevived) + ", memory changes skipped for them " + std::to_string(totals.tableOverwrittenSkipped) + ", woken by a record made at their address " + std::to_string(totals.tableOverwrittenWoken) + ", kept across tables " + std::to_string(totals.overwrittenShapesKept) + ", dropped from that memory " + std::to_string(totals.overwrittenShapesDropped) + ")" + " (direct " + std::to_string(totals.sampledCreatedBy[0]) + ", direct over GPU-written memory " + std::to_string(totals.sampledCreatedBy[1]) + ", table " + std::to_string(totals.sampledCreatedBy[2]) + ", table over GPU-written memory " + std::to_string(totals.sampledCreatedBy[3]) + ")" + ", new storage records started from their memory " + std::to_string(totals.storageRecordsSeeded) + "; new chains zeroed " + std::to_string(totals.zeroedChains) + ", new records poisoned " + std::to_string(totals.poisonedRecords);
        if (metadataClears != nullptr) {
            const auto metadata = metadataClears->TakeCounts();
            line += "; metadata clears: DCC writes " + std::to_string(metadata.pendingDcc) + ", CMASK writes " + std::to_string(metadata.pendingCmask) + ", applied to records " + std::to_string(totals.metadataClears) + " (DCC " + std::to_string(metadata.dccApplied) + " optimal " + std::to_string(metadata.dccOptimalApplied) + ", CMASK " + std::to_string(metadata.cmaskApplied) + " optimal " + std::to_string(metadata.cmaskOptimalApplied) + "), refused " + std::to_string(metadata.refused) + ", DCC checks that found keys that disagree (not applied) " + std::to_string(metadata.dccMixed) + ", metadata set to expanded after a check " + std::to_string(metadata.expanded) + ", pending from writes before the target was seen " + std::to_string(metadata.earlyWrites);
        }
        if (htileClears != nullptr) {
            const auto outcomes = htileClears->TakeOutcomes();
            line += "; HTILE checks finished: every tile cleared " + std::to_string(outcomes.cleared) + ", no tile cleared " + std::to_string(outcomes.untouched) + ", tiles disagree (not applied) " + std::to_string(outcomes.mixed);
        }
        line += "; records written back for buffer readers " + std::to_string(totals.readerWriteBacks) + " (" + std::to_string(totals.readerWriteBackBytes >> 20u) + " MiB, " + std::to_string(totals.readerWriteBackRefusals) + " refused, " + std::to_string(totals.readerStale) + " skipped: memory changed since their GPU write), handed over before a buffer writer " + std::to_string(totals.writerHandOvers);
        line += "; GPU-written records replaced by another shape without a write-back " + std::to_string(totals.shapesReplaced) + ", records started cleared over them " + std::to_string(totals.recordsStartedCleared) + "; hand-overs kept through memory: " + std::to_string(totals.shapesKeptForLayers) + " over a layer run, " + std::to_string(totals.shapesKeptCpuContent) + " over CPU content, " + std::to_string(totals.shapesKeptChanged) + " over memory changed by no record since the GPU write, " + std::to_string(totals.shapesKeptPartial) + " not covered by the new shape, " + std::to_string(totals.writtenBackUnderLive) + " changed only by live records and written back anyway, " + std::to_string(totals.ownRecordsRestamped) + " records re-stamped after their own writer's range note, " + std::to_string(totals.writeBackSelfRestamps) + " after their own write-back, " + std::to_string(totals.writeBackNewerRestamps) + " newer records after an older write-back over them, " + std::to_string(totals.olderWrittenBackFirst) + " older overlapping records written back before a newer one, " + std::to_string(totals.targetsKeptForReads) + " live targets of the draw kept through a read of another shape over them, " + std::to_string(totals.colourKeptOverDepth) + " GPU-written colour records kept through a depth write-back over them, " + std::to_string(totals.shapesReadFirst) + " lookups for a sampled or read-only shape";
        if (!totals.dropSources.empty()) {
            line += "; dropped hand-overs by ownerless change source:";
            for (const auto& [source, count] : totals.dropSources) line += " " + source + " " + std::to_string(count) + ",";
            line.pop_back();
        }
        if (!totals.overwrittenDropSources.empty()) {
            line += "; overwritten table shapes forgotten by:";
            for (const auto& [source, count] : totals.overwrittenDropSources) line += " " + source + " " + std::to_string(count) + ",";
            line.pop_back();
        }
        if (!totals.foreignOverlaps.empty()) {
            line += "; dispatch writes over live GPU-written records of other work by use kind:";
            for (const auto& [kind, count] : totals.foreignOverlaps) line += " " + kind + " " + std::to_string(count) + ",";
            line.pop_back();
        }
        line += "; read shapes kept beside another shape " + std::to_string(totals.readShapesKept) + " (" + std::to_string(totals.readShapesRetiredOnWrite) + " retired at another shape's first GPU write, " + std::to_string(totals.readSizesKeptOverWrites) + " GPU-written records kept beside a read of another size, " + std::to_string(totals.readOffsetsKeptOverWrites) + " beside a read at another base address)" + "; widebuffer writes that kept their images " + std::to_string(totals.wideWritesKept) + "; float records zeroed instead of filled from memory " + std::to_string(totals.floatsZeroed) + "; record lookups with several same-backing records " + std::to_string(totals.sameBackingSeveral) + ", returning a record older than an overlapping GPU write " + std::to_string(totals.newerOverlapping);
        line += "; records handed to another shape " + std::to_string(totals.shapesHandedOver) + " (" + std::to_string(totals.writeBacks) + " written back into the mirror, " + std::to_string(totals.writeBackBytes >> 20u) + " MiB, " + writeBacksByAskText() + ", " + std::to_string(totals.writeBackRefusals) + " refused, " + std::to_string(totals.staleShapes) + " not written back: memory changed since their GPU write, " + std::to_string(totals.writeBacksUnserved) + " retired unwritten: the write-back was refused); draws with a recode depth record " + std::to_string(totals.depthRecordDraws) + " (" + std::to_string(Images::Depths().Size()) + " records, " + std::to_string(Images::Depths().Counts().cleared) + " started from their clear value, " + std::to_string(Images::Depths().Counts().refused) + " refused, " + std::to_string(Images::Depths().Counts().superseded) + " superseded by a record over their memory, " + std::to_string(Images::Depths().Counts().retired) + " retired by colour or storage writes, " + std::to_string(Images::ReusedDepthImages()) + " built on a reused image, " + std::to_string(Images::Depths().Counts().htileWrites) + " driver writes over HTILE, " + std::to_string(totals.depthRecordsSampled) + " sampled reads of them (" + std::to_string(totals.depthArraysSampled) + " as layer arrays, " + std::to_string(totals.depthArrayGathers) + " array gathers, " + std::to_string(totals.depthLayersSampled) + " of a later layer), " + std::to_string(totals.depthBufferReads) + " buffer reads of their memory, " + std::to_string(totals.depthWriteBacks) + " depth write-backs into the mirror for them, " + std::to_string(totals.depthWriteBackRefusals) + " refused; " + std::to_string(totals.depthSeeds) + " started from memory (" + std::to_string(totals.depthSeedRefusals) + " refused), HTILE writes re-cleared " + std::to_string(totals.depthHtileClears) + ", HTILE writes without a clear " + std::to_string(totals.depthHtileOther) + "; CPU writes over their planes " + std::to_string(Images::Depths().Counts().cpuPlaneWrites) + ", seeded again from memory " + std::to_string(totals.depthReseeds) + ", seeded from a superseded record " + std::to_string(totals.depthSupersedeSeeds) + "; GPU writes over HTILE " + std::to_string(Images::Depths().Counts().gpuHtileWrites) +", checked for a clear on the GPU " + std::to_string(totals.depthGpuHtileClears) + " (" + std::to_string(totals.depthGpuHtileRefusals) + " refused), HTILE set to expanded after a clear " + std::to_string(totals.depthHtileExpanded) + " (" + std::to_string(totals.depthHtileExpandRefusals) + " refused)); targets and sampled views served as layers of a containing record " + std::to_string(totals.layerTargets) + ", records copied in as layers of a new record " + std::to_string(totals.layersAbsorbed) + " (" + std::to_string(totals.layersAbsorbedOverChanges) + " over a change note); CPU-content records detiled again after their memory changed " + std::to_string(totals.recordsRefreshed);
        line += "; flips from a GPU-written record " + std::to_string(flipsFromNewRecords.load(std::memory_order_relaxed)) + ", over a record not GPU-written " + std::to_string(flipsFromOldRecords.load(std::memory_order_relaxed)) + ", with no record " + std::to_string(flipsWithoutRecords.load(std::memory_order_relaxed)) + ", presented straight from the record " + std::to_string(flipsPresentedFromRecords.load(std::memory_order_relaxed)) + " (" + std::to_string(presentCatchUpTimeouts.load(std::memory_order_relaxed)) + " before the record loop caught up)";
        {
            auto& landings = batchLandings();
            line += "; landings after their batch " + std::to_string(landings.scheduled.load(std::memory_order_relaxed)) + " scheduled, " + std::to_string(landings.ran.load(std::memory_order_relaxed)) + " ran (" + std::to_string(landings.landedBytes.load(std::memory_order_relaxed) >> 10u) + " KiB), " + std::to_string(landings.pending.load(std::memory_order_relaxed)) + " pending, " + std::to_string(landings.retried.load(std::memory_order_relaxed)) + " retried later";
        }
        line += "; storage writes to recode surfaces " + std::to_string(totals.recordWrites) + "; draws into recode surface targets " + std::to_string(totals.recordTargetDraws) + " (" + std::to_string(totals.recordTargetRefusals) + " targets refused";
        for (const auto& [why, count] : recordTargetReasons) line += " [" + why + " " + std::to_string(count) + "]";
        line += ")";
        if (ownsImages()) {
            if (auto* ownerTable = Resolve::Surfaces()) line += "; " + ownerTable->OwnersLine() + "; sampled reads served by recode records " + std::to_string(totals.recordSampled) + " (" + std::to_string(totals.sampledMemoHits) + " from the sampled memo), storage binds from the storage memo " + std::to_string(totals.storageMemoHits) + " (misses: no entry " + std::to_string(totals.storageMemoMisses[0]) + ", record gone " + std::to_string(totals.storageMemoMisses[1]) + ", retired " + std::to_string(totals.storageMemoMisses[2]) + ", unseeded " + std::to_string(totals.storageMemoMisses[3]) + ", no device " + std::to_string(totals.storageMemoMisses[4]) + ", retired after a metadata clear " + std::to_string(totals.storageMemoMisses[5]) + ", slot refused " + std::to_string(totals.storageMemoMisses[6]) + "; not stored " + std::to_string(totals.storageMemoMisses[7]) + ", memo cleared when full " + std::to_string(totals.storageMemoMisses[8]) + ")" + " (miss path ms: key " + std::to_string(totals.storageSplit[0] / 1000000u) + ", owned record " + std::to_string(totals.storageSplit[1] / 1000000u) + ", create and seed " + std::to_string(totals.storageSplit[2] / 1000000u) + ", slot " + std::to_string(totals.storageSplit[3] / 1000000u) + ", memo " + std::to_string(totals.storageSplit[4] / 1000000u) + "; owned record ms/calls: overlap lookup " + std::to_string(totals.ownedSplit[0] / 1000000u) + " for " + std::to_string(totals.ownedCounts[0]) + " overlaps, same record " + std::to_string(totals.ownedSplit[1] / 1000000u) + "/" + std::to_string(totals.ownedCounts[1]) + ", layer " + std::to_string(totals.ownedSplit[2] / 1000000u) + "/" + std::to_string(totals.ownedCounts[2]) + ", replaced " + std::to_string(totals.ownedSplit[3] / 1000000u) + "/" + std::to_string(totals.ownedCounts[3]) + ", hand-over refused " + std::to_string(totals.ownedSplit[4] / 1000000u) + "/" + std::to_string(totals.ownedCounts[4]) + ", none or handed over " + std::to_string(totals.ownedSplit[5] / 1000000u) + "/" + std::to_string(totals.ownedCounts[5]) + ")";
        }
        line += "; fill and copy kernels recorded " + std::to_string(recordedFills.load(std::memory_order_relaxed)) + " and " + std::to_string(recordedCopies.load(std::memory_order_relaxed));
        line += "; GDS bound " + std::to_string(totals.gdsBindings) + " times;dispatches waited for their pipeline " + std::to_string(totals.pipelineWaits) + " times (" + std::to_string(totals.pipelineWaitNanoseconds / 1000000u) + " ms), parked on the shared record thread until built " + std::to_string(totals.pipelinesParked) + " times, draw pipeline checks that found a build pending " + std::to_string(drawPipelinesParked.load(std::memory_order_relaxed)) + "; indirect index ranges clamped to committed memory " + std::to_string(totals.indexRangesClamped);
        std::snprintf(text, sizeof(text), "; fault buffers %zu in flight, %llu read: %llu faults (%llu unmapped), %llu fault pages served, %llu written ranges (%llu pieces landed late), %llu written overflows", faults.size(), static_cast<unsigned long long>(totals.faultReads), static_cast<unsigned long long>(totals.faults), static_cast<unsigned long long>(totals.unmappedFaults), static_cast<unsigned long long>(totals.faultPages), static_cast<unsigned long long>(totals.writtenRanges), static_cast<unsigned long long>(totals.writtenLate), static_cast<unsigned long long>(totals.writtenOverflows));
        line += text;
        if (Mirror::WritesEnabled()) {
            std::snprintf(text, sizeof(text), "; mirror writes %.1f MiB, pages left GPU-owned %.1f MiB, edges landed whole %.1f MiB, edges snapshot %.1f MiB and landed by diff %.1f MiB, indirect arguments from the mirror %llu", static_cast<double>(totals.mirrorWriteBytes) / 1048576.0, static_cast<double>(totals.ownedBytes) / 1048576.0, static_cast<double>(totals.openLandedBytes) / 1048576.0, static_cast<double>(totals.edgeSnapshotBytes) / 1048576.0, static_cast<double>(totals.edgeDiffBytes) / 1048576.0, static_cast<unsigned long long>(totals.mirrorArguments));
            line += text;
        }
        std::snprintf(text, sizeof(text), "; indirect draw arguments copied on the GPU for a constant rule or a count check %llu (%llu with the check); mesh draws %llu (%llu empty); depth records written back before a buffer writer %llu; draw record split: lock wait %.1f ms, body %.1f ms, landings %.1f ms", static_cast<unsigned long long>(totals.patchedArguments), static_cast<unsigned long long>(totals.checkedArguments), static_cast<unsigned long long>(totals.meshDraws), static_cast<unsigned long long>(totals.meshEmpty), static_cast<unsigned long long>(totals.depthWriterHandOvers), static_cast<double>(totals.drawLockNanoseconds) / 1e6, static_cast<double>(totals.drawBodyNanoseconds) / 1e6, static_cast<double>(totals.drawLandingNanoseconds) / 1e6);
        line += text;
        std::snprintf(text, sizeof(text), "; GPU-written chunks %llu switched to their import from the written bitmap (%.1f MiB copied over), %llu from other GPU writes, %llu refused, %llu written pieces already on an import", static_cast<unsigned long long>(totals.importSwitches), static_cast<double>(totals.switchBytes) / 1048576.0, static_cast<unsigned long long>(totals.writtenSwitches), static_cast<unsigned long long>(totals.switchRefused), static_cast<unsigned long long>(totals.writtenOnImports));
        line += text;
        for (const auto& [reasonCode, count] : faultReasons) line += "; fault reason " + std::to_string(reasonCode) + " " + std::to_string(count);
        faultReasons.clear();
        for (const auto& [why, count] : totals.reasons) line += "; " + why + " " + std::to_string(count);
        line += "\n" + extentLine();
        if (Releases::FlipsFollowWork() || landsInCompletions()) line += "\n" + Releases::Line();
        const auto pools = totals.pools;
        totals = {};
        totals.pools = pools;
        return line;
    }

private:
    void noteExtent(const Resolve::ResolvedDraw& draw) {
        if (draw.state == nullptr) return;
        const auto width = static_cast<std::uint32_t>(std::lround(std::fabs(draw.state->viewport.width)));
        const auto height = static_cast<std::uint32_t>(std::lround(std::fabs(draw.state->viewport.height)));
        ++extents[{width, height}];
    }

    std::string extentLine() {
        std::vector<std::pair<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>>> ranked;
        std::uint64_t total = 0;
        std::uint64_t draws = 0;
        for (const auto& [size, count] : extents) {
            const auto pixels = count * size.first * size.second;
            ranked.emplace_back(pixels, size);
            total += pixels;
            draws += count;
        }
        extents.clear();
        if (total == 0u) return "[recode-extent] none";
        std::ranges::sort(ranked, std::greater{});
        std::string line = "[recode-extent]";
        std::uint64_t shown = 0;
        char part[64];
        for (std::size_t index = 0; index < ranked.size() && index < ExtentsShown; ++index) {
            const auto& [count, size] = ranked[index];
            std::snprintf(part, sizeof(part), " %ux%u %llu%%", size.first, size.second, static_cast<unsigned long long>(count * 100u / total));
            line += part;
            shown += count;
        }
        if (shown < total) {
            std::snprintf(part, sizeof(part), " other %llu%%", static_cast<unsigned long long>((total - shown) * 100u / total));
            line += part;
        }
        std::snprintf(part, sizeof(part), " of the pixels drawn; %llu draws", static_cast<unsigned long long>(draws));
        return line + part;
    }

public:
    std::uint64_t WriteBackAll(const Context& context, Graphics::Recorder& recorder) {
        std::lock_guard lock(mutex);
        std::uint64_t written = 0;
        if (device != context.device) return 0u;
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        written += flushAllPendingGhosts(context, recorder, 6u);
        if (auto* table = Resolve::Surfaces(); table != nullptr && ownsImages()) {
            for (const auto& record : table->StaleOverlapping(MirrorGuestBase(), MirrorWindow())) {
                if (record->retired || table->ChangedSinceWrite(*record)) continue;
                std::string reason;
                if (!surfaceDetiler->WriteBack(recorder, record, reason)) continue;
                noteWrittenBack(recorder, record->key.address, record->key.bytes, false, "flush write-backs");
                table->MarkWrittenBack(*record);
                ++written;
            }
        }
        if (Images::DepthRecordsOn()) {
            for (const auto& record : Images::Depths().Overlapping(MirrorGuestBase(), MirrorWindow())) {
                if (!record->Initialized() || !record->TakeDrawn()) continue;
                std::vector<std::pair<std::uint64_t, std::uint64_t>> planes;
                std::string reason;
                if (!surfaceDetiler->WriteBackDepth(recorder, record, planes, reason)) continue;
                for (const auto& [begin, size] : planes) noteWrittenBack(recorder, begin, size, false, "depth flush write-backs");
                ++written;
            }
        }
        return written;
    }

    void Detach(const Context& context) {
        const VkDevice replaced = context.device;
        listReplayStops.store(true, std::memory_order_release);
        while (listReplaying.load(std::memory_order_acquire)) std::this_thread::yield();
        listReplayStops.store(false, std::memory_order_release);
        {
            auto& builds = drawPipelineBuilds();
            std::unique_lock buildLock(builds.mutex);
            builds.queue.clear();
            builds.pending.clear();
            builds.built.clear();
            builds.unsavedNanoseconds = 0;
            builds.drain.wait(buildLock, [&] { return builds.activeWorkers == 0u && !builds.saving; });
        }
        {
            std::unique_lock jobs(pipelineMutex);
            ++framesWaiting;
            jobsReady.notify_all();
            pipelinesDone.wait(jobs, [&] { return pipelineJobs.empty() && buildingPipelines.empty(); });
            --framesWaiting;
        }
        std::lock_guard lock(mutex);
        if (device != replaced && device != VK_NULL_HANDLE) return;
        const bool destroyHandles = device == replaced && device != VK_NULL_HANDLE;
        const auto destroyLayout = destroyHandles ? context.Function<PFN_vkDestroyDescriptorSetLayout>("vkDestroyDescriptorSetLayout") : nullptr;
        const auto destroyPool = destroyHandles ? context.Function<PFN_vkDestroyDescriptorPool>("vkDestroyDescriptorPool") : nullptr;
        device = VK_NULL_HANDLE;
        allocateDescriptorSetsFn = nullptr;
        updateDescriptorSetsFn = nullptr;
        cachedSets.clear();
        cachedSetSerial = 0;
        cmdPushConstantsFn = nullptr;
        cmdCopyBufferFn = nullptr;
        attachedDevice.store(VK_NULL_HANDLE, std::memory_order_release);
        attachedOwner.store(nullptr, std::memory_order_release);
        listReplayStarted.store(false, std::memory_order_release);
        ring.reset();
        workgroupMemory.reset();
        ringAddress = 0;
        prepatchedArguments.clear();
        prepatchedSerial = 0;
        cachedMirrorTable.reset();
        cachedMirrorDetaches = ~std::uint64_t{0};
        space.reset();
        faults.clear();
        spareFaults.clear();
        knownWrites.clear();
        writtenRecords.clear();
        stageStorageImages.clear();
        sampledMemos.clear();
        sampledFastPtrs.fill(nullptr);
        storageMemos.clear();
        storageFastPtrs.fill(nullptr);
        depthPrimaryGeneration = ~std::uint64_t{0};
        depthPrimaryAddresses.clear();
        groupReads.reset();
        argumentReads.reset();
        {
            std::lock_guard layoutLock(layoutMutex);
            if (destroyLayout != nullptr) {
                for (const auto& [key, handle] : layouts) {
                    if (handle != VK_NULL_HANDLE) destroyLayout(replaced, handle, nullptr);
                }
                if (emptyLayout != VK_NULL_HANDLE) destroyLayout(replaced, emptyLayout, nullptr);
                if (workgroupLayout != VK_NULL_HANDLE) destroyLayout(replaced, workgroupLayout, nullptr);
            }
            layouts.clear();
            for (auto& entry : layoutFastCache) {
                entry.key.clear();
                entry.layout = VK_NULL_HANDLE;
                entry.valid = false;
            }
            emptyLayout = VK_NULL_HANDLE;
            workgroupLayout = VK_NULL_HANDLE;
        }
        if (destroyPool != nullptr) {
            for (const auto& [pool, serial] : pools) {
                if (pool != VK_NULL_HANDLE) destroyPool(replaced, pool, nullptr);
            }
            for (const auto pool : spare) {
                if (pool != VK_NULL_HANDLE) destroyPool(replaced, pool, nullptr);
            }
            for (const auto pool : staticPools) {
                if (pool != VK_NULL_HANDLE) destroyPool(replaced, pool, nullptr);
            }
        }
        pools.clear();
        spare.clear();
        staticPools.clear();
        mapRetireEpoch = 0;
        maps.clear();
        lineageMaps.clear();
        retiredMaps.clear();
        spareMaps.clear();
        mapUploadScratch.clear();
        deltaRunsScratch.clear();
        deltaWordsScratch.clear();
        keptMirrorTableRecorder = 0;
        keptMirrorTableSerial = 0;
        keptMirrorTable.reset();
        keptTableMapRecorder = 0;
        keptTableMapSerial = 0;
        keptTableMap = nullptr;
        lastMapId = 0;
        lastMapHandle = VK_NULL_HANDLE;
        lastMapEntry = nullptr;
        mapUseClock = 0;
        mapBytes = 0;
        spareMapBytes = 0;
        copiedKnownCache.fill({});
        readableRangeCache.fill({});
        mappedKnownCache.fill({});
        ownedKnownCache.fill({});
        mirrorSpanCache.fill({});
        cleanConsumeCache.fill({});
        storesThroughAddrCache.fill({});
        unattributedBdaStoreCache.fill({});
        staticSetCache.fill({});
        tableImages.clear();
        lineageLastId.clear();
        recordTables.clear();
        tableImagesSweepAt = TableImagesBound;
        lastTableLineage = 0;
        lastTableEntry = nullptr;
        depthPrimaryGeneration = ~std::uint64_t{0};
        surfaceDetiler.reset();
        depthsInAttachmentLayout.clear();
        colorsInAttachmentLayout.clear();
        storageSurfaceAddresses.clear();
        pendingGhosts.clear();
        pendingGhostBytes = 0;
        pendingGhostCount.store(0u, std::memory_order_release);
        metadataClears.reset();
        htileClears.reset();
        {
            std::lock_guard jobs(pipelineMutex);
            computePipelines.clear();
            failedPipelines.clear();
            for (auto& entry : computePipelineFastCache) {
                entry.key.clear();
                entry.pipeline.reset();
            }
        }
        landing.clear();
        landingSerials.clear();
        pendingDiffs.clear();
        targetMemo = {};
        recordTargetMemo = {};
        lastNotedPassGen = 0;
        lastNotedDepthRecord = nullptr;
        lastNotedDepthAspects = 0;
        crossPassTargets = {};
        crossPassTargetNext = 0;
        wordsRingCache = {};
        tapePass.Close();
        ++recordEpoch;
        flushRunNotes(RecordPlans::Flush::Frame);
        RecordPlans::BumpTapeEpoch();
        tapeRun = {};
        planned = {};
        runStream = {};
        RecordPlans::Shared().Clear();
        std::fprintf(stderr, "[recode-record] detached from the replaced device; the next recorded work attaches to the new one\n");
    }

private:
    bool attach(const Context& context, std::string& reason) {
        if (device == context.device && ring != nullptr) return true;
        if (device != VK_NULL_HANDLE) {
            reason = "a second device";
            return false;
        }
        if (ResidencyService::MirrorAddressing() && !ResidencyService::Get().Attach(context)) {
            reason = "residency service did not attach";
            return false;
        }
        device = context.device;
        allocateDescriptorSetsFn = context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets");
        updateDescriptorSetsFn = context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets");
        cmdPushConstantsFn = context.Function<PFN_vkCmdPushConstants>("vkCmdPushConstants");
        cmdCopyBufferFn = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
        alignment = std::max<std::uint64_t>(context.limits.minStorageBufferOffsetAlignment, 16u);
        const auto ringMemory = ResidencyService::ShaderReadMemory(context, RingBytes);
        const VkBufferUsageFlags addressable = context.bufferDeviceAddress ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u;
        ring = std::make_shared<Graphics::Buffer>(context, RingBytes + RingZeroBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | addressable, ringMemory);
        std::memset(ring->Bytes().data() + RingBytes, 0, RingZeroBytes);
        ringAddress = addressable != 0u ? ring->DeviceAddress() : 0u;
        space.emplace(RingBytes, alignment);
        attachedDevice.store(device, std::memory_order_release);
        std::fprintf(stderr, "[recode-record] ring %llu MiB, alignment %llu, %s memory\n", static_cast<unsigned long long>(RingBytes >> 20u), static_cast<unsigned long long>(alignment), (ringMemory & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0 ? "device" : "host");
        return true;
    }

    void refuse(const std::string& reason) {
        totals.refused++;
        auto key = "dropped: " + reason.substr(0, 50);
        if (seen.insert(key).second) std::fprintf(stderr, "[recode-record] first drop: %s\n", reason.c_str());
        if (totals.reasons.size() < 24u || totals.reasons.contains(key)) totals.reasons[key]++;
    }

    void maybeDumpDepthArray(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthArray>& array) {
        static const long long seconds = [] {
            const char* value = std::getenv("APS5_RECODE_DUMP_DEPTH_ARRAY");
            return value == nullptr ? -1ll : std::strtoll(value, nullptr, 10);
        }();
        static const char* const directory = std::getenv("APS5_RECODE_DUMP_DIR");
        if (seconds < 0 || directory == nullptr || depthArrayDumps >= 3u) return;
        if (TickClock::now() - dumpClock < std::chrono::seconds(seconds)) return;
        if (array->Format() != VK_FORMAT_D16_UNORM && array->Format() != VK_FORMAT_D32_SFLOAT) return;
        const auto texel = array->Format() == VK_FORMAT_D16_UNORM ? 2u : 4u;
        const auto commands = recorder.Commands();
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(array->Width()) * array->Height() * texel * array->Layers(), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, array->Layers()};
        region.imageExtent = {array->Width(), array->Height(), 1u};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, array->Image(), VK_IMAGE_LAYOUT_GENERAL, buffer->Handle(), 1, &region);
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
        recorder.Keep(buffer);
        recorder.Keep(array);
        char name[160];
        std::snprintf(name, sizeof(name), "/depth-array%u-%ux%ux%u-d%u.raw", depthArrayDumps, array->Width(), array->Height(), array->Layers(), texel * 8u);
        recorder.OnComplete([buffer, file = std::string(directory) + name] {
            auto* out = std::fopen(file.c_str(), "wb");
            if (out == nullptr) return;
            buffer->Invalidate();
            const auto bytes = buffer->Bytes();
            std::fwrite(bytes.data(), 1, bytes.size(), out);
            std::fclose(out);
        });
        std::fprintf(stderr, "[recode-dump] depth array %u (%ux%u, %u layers) copied for dumping\n", depthArrayDumps, array->Width(), array->Height(), array->Layers());
        ++depthArrayDumps;
    }

    void drainSurfaces(const Context& context, Graphics::Recorder& recorder) {
        if (!pendingSampledDumps.empty()) {
            for (const auto& [record, program] : std::exchange(pendingSampledDumps, {})) maybeDumpSampled(context, recorder, record, program);
        }
        for (auto& pending : Images::Depths().Gathers(drawingDepth)) {
            if (!pending.array->NeedsGather(pending.sources)) continue;
            if (!pending.array->Gather(recorder.Commands(), pending.sources)) continue;
            totals.depthArrayGathers++;
            maybeDumpDepthArray(context, recorder, pending.array);
            recorder.Keep(pending.array);
            for (auto& source : pending.sources) {
                if (source != nullptr) {
                    if (Images::DepthOptimalLayoutEnabled() && source->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED && source->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                        noteDepthInAttachmentLayout(source);
                    }
                    recorder.Keep(std::move(source));
                }
            }
        }
        auto* table = Resolve::Surfaces();
        if (table == nullptr || !table->HasWork()) return;
        auto work = table->TakeWork();
        if (work.empty()) return;
        if (!pendingGhosts.empty()) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> seeded;
            seeded.reserve(work.size());
            for (const auto& surface : work) seeded.emplace_back(surface->key.address, surface->key.bytes);
            flushPendingGhostsIn(context, recorder, seeded, 3u);
        }
        if (shadowsGhosts() && !shadowGhosts.empty()) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> seeded;
            seeded.reserve(work.size());
            for (const auto& surface : work) seeded.emplace_back(surface->key.address, surface->key.bytes);
            triggerShadows(seeded, 1u);
        }
        static const bool zeroesFloats = std::getenv("APS5_RECODE_ZERO_FLOAT_FROM_MEMORY") != nullptr;
        if (zeroesFloats) {
            std::erase_if(work, [&](const std::shared_ptr<Images::Surface>& surface) {
                auto* vulkan = dynamic_cast<Images::VulkanSurface*>(surface->device.get());
                if (vulkan == nullptr || vulkan->Compressed()) return false;
                const auto format = vulkan->Format();
                if (format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 && format != VK_FORMAT_R16G16B16A16_SFLOAT && format != VK_FORMAT_R32G32B32A32_SFLOAT && format != VK_FORMAT_R32G32_SFLOAT && format != VK_FORMAT_R32_SFLOAT && format != VK_FORMAT_R16G16_SFLOAT && format != VK_FORMAT_R16_SFLOAT) return false;
                zeroRecord(context, recorder, *table, *surface);
                recorder.Keep(surface);
                totals.floatsZeroed++;
                return true;
            });
            if (work.empty()) return;
        }
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        markHangPhase(context, recorder, 7u);
        if (hangMarking() && RouteMemory::UploadsPending()) {
            std::vector<std::shared_ptr<void>> kept;
            static_cast<void>(RouteMemory::RecordUploads(recorder.Commands(), kept));
            for (auto& object : kept) recorder.Keep(std::move(object));
            markHangPhase(context, recorder, 9u);
        }
        surfaceDetiler->Record(recorder, *table, work, [&](const std::string& why) {
            totals.surfaceFailures++;
            auto key = "surface: " + why.substr(0, 50);
            if (seen.insert(key).second) std::fprintf(stderr, "[recode-record] first surface failure: %s\n", why.c_str());
            if (totals.reasons.size() < 24u || totals.reasons.contains(key)) totals.reasons[key]++;
        });
        markHangPhase(context, recorder, 8u);
        if (hangMarking()) {
            std::uint64_t pixels = 0;
            for (const auto& surface : work) pixels += static_cast<std::uint64_t>(surface->key.width) * surface->key.height;
            noteDetileWork(work.size(), pixels, work.empty() ? 0u : work.front()->key.address);
            if (!work.empty()) {
                const auto& key = work.front()->key;
                char text[200];
                std::snprintf(text, sizeof(text), "+0x%llx %ux%ux%u format %u tile %u dimension %u mips %u pitch %u xor %u", static_cast<unsigned long long>(key.bytes), key.width, key.height, key.depth, key.format, key.tileMode, key.dimension, key.mips, key.pitch, key.pipeBankXor);
                noteDetileKey(text);
            }
        }
    }

    void scheduleLandings(const Context& context) {
        if (!landsInCompletions() || context.recorder == nullptr) return;
        auto& landings = batchLandings();
        {
            std::lock_guard lock(landings.retryMutex);
            for (auto& written : landings.retry) pendingDiffs.push_back(std::move(written));
            landings.retry.clear();
        }
        std::vector<KnownWrite> due;
        for (auto it = knownWrites.begin(); it != knownWrites.end();) {
            if (it->before == nullptr) {
                ++it;
                continue;
            }
            due.push_back(std::move(*it));
            it = knownWrites.erase(it);
        }
        static const bool perOperation = std::getenv("APS5_RECODE_LANDINGS_PER_OPERATION") != nullptr;
        auto& recorder = *context.recorder;
        if (due.empty()) {
            if (!inlineReadBackEnabled() || !MemoryCore::Get().HasHotPages()) return;
            if (!perOperation && openLanding != nullptr && openLandingRecorder == recorder.Id() && openLandingSerial != 0u && recorder.OpenBatchSerial() == openLandingSerial) return;
            auto held = std::make_shared<BatchedWrites>();
            landWritesAfterBatch(recorder, held);
            openLanding = std::move(held);
            openLandingRecorder = recorder.Id();
            openLandingSerial = recorder.OpenBatchSerial();
            return;
        }
        if (!perOperation && openLanding != nullptr && openLandingRecorder == recorder.Id() && openLandingSerial != 0u && recorder.OpenBatchSerial() == openLandingSerial) {
            std::lock_guard lock(openLanding->mutex);
            for (auto& written : due) openLanding->writes.push_back(std::move(written));
            totals.landingsJoined++;
            return;
        }
        auto held = std::make_shared<BatchedWrites>();
        held->writes = std::move(due);
        landWritesAfterBatch(recorder, held);
        openLanding = std::move(held);
        openLandingRecorder = recorder.Id();
        openLandingSerial = recorder.OpenBatchSerial();
    }

    void landWrites() {
        if (!pendingDiffs.empty()) {
            const auto diffs = std::move(pendingDiffs);
            pendingDiffs.clear();
            landDiffs(diffs);
        }
        if (landing.empty()) return;
        const auto written = std::move(landing);
        const auto serials = std::move(landingSerials);
        landing.clear();
        landingSerials.clear();
        if (Mirror::WritesEnabled()) {
            landOwned(written, serials);
        } else {
            for (const auto& [begin, size] : written) Downgrades::NoteGuestWrite("a landed GPU write", begin, size);
            RouteMemory::LandGpuWrites(written);
        }
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ends;
        ends.reserve(written.size());
        for (const auto& [begin, size] : written) ends.emplace_back(begin, begin + size);
        Events::NoteRanges(ends, 0, "landed writes");
    }

    void landOwned(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& written, const std::vector<std::uint64_t>& serials) {
        auto& core = MemoryCore::Get();
        std::vector<std::pair<std::uint64_t, std::uint64_t>> eager;
        std::vector<std::uint64_t> eagerSerials;
        for (std::size_t index = 0; index < written.size(); ++index) {
            const auto [begin, size] = written[index];
            const auto serial = index < serials.size() ? serials[index] : 0u;
            UploadClash::NoteTracked(begin, size);
            const auto mark = core.NoteGpuWrite(begin, size, serial, false);
            for (const auto& range : mark.owned) totals.ownedBytes += range.size;
            for (const auto& range : mark.open) {
                eager.emplace_back(range.address, range.size);
                eagerSerials.push_back(serial);
            }
        }
        if (eager.empty()) return;
        for (const auto& [begin, size] : eager) {
            Downgrades::NoteGuestWrite("a landed GPU write", begin, size);
            totals.openLandedBytes += size;
        }
        RouteMemory::LandGpuWrites(eager);
        for (std::size_t index = 0; index < eager.size(); ++index) core.NoteLandedGpuWrite(eager[index].first, eager[index].second, eagerSerials[index]);
    }

    void landWritten(std::uint64_t begin, std::uint64_t size, std::uint64_t serial) {
        for (auto at = begin; at < begin + size;) {
            const auto chunk = at & ~(ChunkBytes - 1u);
            const auto next = std::min(begin + size, chunk + ChunkBytes);
            landing.emplace_back(at, next - at);
            landingSerials.push_back(serial);
            totals.writtenLate++;
            at = next;
        }
    }

    void landKnownWrites(std::uint64_t completed) {
        while (!knownWrites.empty() && knownWrites.front().serial <= completed) {
            auto written = std::move(knownWrites.front());
            knownWrites.pop_front();
            if (written.before != nullptr) {
                pendingDiffs.push_back(std::move(written));
                continue;
            }
            landWritten(written.address, written.bytes, written.serial);
            totals.knownWriteBytes += written.bytes;
        }
    }

    void landDiffs(const std::vector<KnownWrite>& diffs) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
        ranges.reserve(diffs.size());
        for (const auto& written : diffs) ranges.emplace_back(written.address, written.bytes);
        std::vector<PendingUpload> pieces;
        {
            static const bool landingsLocked = std::getenv("APS5_RECODE_LANDINGS_LOCKED") != nullptr;
            std::unique_lock<Loop::RecordMutexType> recordLock(Loop::RecordMutex(), std::defer_lock);
            if (!GuestMemory::GpuMutex().HeldByThisThread() && !Loop::RecordMutex().HeldByThisThread() && (landingsLocked || !ResidencyService::Get().ReadsOffGpuMutex())) recordLock.lock();
            pieces = ResidencyService::Get().ReadBack(ranges);
        }
        auto& core = MemoryCore::Get();
        for (const auto& written : diffs) {
            std::vector<std::byte> after(static_cast<std::size_t>(written.bytes));
            std::uint64_t covered = 0;
            for (const auto& piece : pieces) {
                const auto begin = std::max(piece.guest, written.address);
                const auto end = std::min(piece.guest + piece.bytes.size(), written.address + written.bytes);
                if (begin >= end) continue;
                std::memcpy(after.data() + (begin - written.address), piece.bytes.data() + (begin - piece.guest), static_cast<std::size_t>(end - begin));
                covered += end - begin;
            }
            if (covered < written.bytes) {
                landWritten(written.address, written.bytes, written.serial);
                totals.knownWriteBytes += written.bytes;
                continue;
            }
            core.LandDiff(written.address, *written.before, after, written.serial);
            totals.edgeDiffBytes += written.bytes;
        }
    }

    std::uint64_t mirrorKnownWrite(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t noteAddress, std::uint64_t noteBytes) {
        if (bytes > KnownBufferLimitBytes) return 0u;
        if (noteAddress < address || noteAddress + noteBytes > address + bytes || noteBytes == 0u) {
            noteAddress = address;
            noteBytes = bytes;
        }
        auto& residency = ResidencyService::Get();
        const auto removals = residency.Removals();
        auto& spanEntry = mirrorSpanCache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 52u) & (mirrorSpanCache.size() - 1u)];
        std::uint64_t spanAddress = 0u;
        if (spanEntry.mapped != 0u && spanEntry.address == address && spanEntry.bytes == bytes && spanEntry.removals == removals) {
            spanAddress = spanEntry.mapped;
        } else {
            const auto span = residency.MirrorSpan(address, bytes);
            if (!span) return 0u;
            spanAddress = span->address;
            spanEntry = {address, bytes, removals, spanAddress};
        }
        static const bool notesEvery = std::getenv("APS5_RECODE_KNOWN_WRITE_NOTE_EVERY") != nullptr;
        auto& entry = notedWriteCache[static_cast<std::size_t>(((noteAddress * 11400714819323198485ull) ^ (noteBytes * 14029467366897019727ull)) >> 51u) & (notedWriteCache.size() - 1u)];
        if (!notesEvery && entry.address == noteAddress && entry.bytes == noteBytes) {
            const bool stillGpuOnly = entry.gpuOnly && entry.allocGen == GuestAllocations::GuestAllocationsGeneration_nid_postfix();
            const bool stillOwned = !entry.gpuOnly && entry.serial == serial && MemoryCore::Get().Pages().GpuOwnedQuiet(noteAddress, noteBytes);
            if (stillGpuOnly || stillOwned) {
                totals.knownWriteNotesSkipped++;
                totals.mirrorWriteBytes += noteBytes;
                return spanAddress;
            }
        }
        UploadClash::NoteTracked(noteAddress, noteBytes);
        const auto mark = MemoryCore::Get().NoteGpuWrite(noteAddress, noteBytes, serial);
        if (!notesEvery) {
            if (mark.upload.empty() && mark.open.empty() && mark.owned.empty()) {
                entry = {noteAddress, noteBytes, serial, GuestAllocations::GuestAllocationsGeneration_nid_postfix(), true};
            } else if (MemoryCore::Get().Pages().GpuOwnedQuiet(noteAddress, noteBytes)) {
                entry = {noteAddress, noteBytes, serial, 0u, false};
            }
        }
        if (Downgrades::Watching()) {
            for (const auto& range : mark.upload) Downgrades::WatchTouch("a range queued for upload before a known-buffer write", range.address, range.size);
        }
        if (!mark.upload.empty()) residency.NoteDirty(mark.upload);
        for (const auto& range : mark.owned) totals.ownedBytes += range.size;
        for (const auto& range : mark.open) {
            if (!knownWrites.empty() && knownWrites.back().serial == serial && knownWrites.back().address == range.address && knownWrites.back().bytes == range.size) continue;
            auto& openEntry = notedOpenWriteCache[static_cast<std::size_t>(((range.address * 11400714819323198485ull) ^ (range.size * 14029467366897019727ull)) >> 56u) & (notedOpenWriteCache.size() - 1u)];
            if (openEntry.serial == serial && openEntry.address == range.address && openEntry.bytes == range.size) continue;
            openEntry = {range.address, range.size, serial};
            std::shared_ptr<const std::vector<std::byte>> before;
            const auto* view = Mirror::PatientView(range.address, static_cast<std::size_t>(range.size));
            if (view != nullptr && range.size <= KnownBufferLimitBytes) {
                before = std::make_shared<const std::vector<std::byte>>(view, view + range.size);
                totals.edgeSnapshotBytes += range.size;
            }
            knownWrites.push_back({serial, range.address, range.size, std::move(before)});
        }
        totals.mirrorWriteBytes += noteBytes;
        return spanAddress;
    }

    static bool reportsTableStores() {
        static const bool enabled = [] {
            const char* text = std::getenv("APS5_RECODE_TABLE_STORE_REPORTS");
            return text != nullptr && *text != '\0' && *text != '0';
        }();
        return enabled;
    }

    static bool tableStoresReported(const Tables::Mirror& mirror) {
        namespace Abi = ShaderRecompiler::ImageTableAbi;
        const auto& map = mirror.source != nullptr ? mirror.source->map : mirror.map;
        return reportsTableStores() && map.size() > Abi::HeaderElementFaults && map[Abi::HeaderElementFaults] + map[Abi::HeaderElementCount] <= map.size();
    }

    static std::uint32_t rejectedStorageElement() {
        return ShaderRecompiler::ImageTableAbi::PoisonCode(static_cast<std::uint32_t>(ShaderRecompiler::ImageTableAbi::PoisonReason::DriverRejected));
    }

    void readFaults(Graphics::Buffer& buffer, std::uint64_t serial) {
        namespace Abi = ShaderRecompiler::BdaAbi;
        auto bytes = buffer.Bytes();
        auto* words = reinterpret_cast<std::uint32_t*>(bytes.data());
        totals.faultReads++;
        if (words[Abi::WrittenOverflowWord] != 0u) totals.writtenOverflows++;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> written;
        if (Abi::ForEachWrittenRange(words, [&](std::uint64_t begin, std::size_t size) { written.emplace_back(begin, size); })) {
            totals.writtenRanges += written.size();
            for (const auto& [begin, size] : written) {
                if (begin < ShaderRecompiler::ImageTableAbi::StoreNoteBase) {
                    landWritten(begin, size, serial);
                    continue;
                }
                for (std::uint64_t offset = 0; offset < size; offset += 1ull << ShaderRecompiler::ImageTableAbi::StoreNotePageShift) pendingTableStores.push_back(((begin - ShaderRecompiler::ImageTableAbi::StoreNoteBase + offset) >> ShaderRecompiler::ImageTableAbi::StoreNotePageShift) << ShaderRecompiler::ImageTableAbi::StoreNoteDescriptorShift);
            }
        }
        Abi::Fault report{};
        std::memcpy(&report, bytes.data(), sizeof(report));
        if (report.state == Abi::FaultState::Ready) {
            totals.faults++;
            const auto code = static_cast<std::uint32_t>(report.reason);
            faultReasons[code]++;
            if (report.reason == Abi::FaultReason::Unmapped) totals.unmappedFaults++;
            if (Downgrades::Active()) {
                char text[96];
                std::snprintf(text, sizeof(text), "pc 0x%x stage %u at 0x%llx+%u", report.instruction, report.stage, static_cast<unsigned long long>(report.address), report.bytes);
                Downgrades::NoteHashed(0u, Downgrades::Kind::PageFault, code, text);
            }
            if (seenFaults.insert(code).second) {
                std::fprintf(stderr, "[recode-record] first fault: reason %u at 0x%llx, %u bytes, stage %u, pc 0x%x\n", code, static_cast<unsigned long long>(report.address), report.bytes, report.stage, report.instruction);
                if (report.reason == Abi::FaultReason::ImageTable && GuestMemory::Accessible(reinterpret_cast<const std::byte*>(report.address), 32u, false)) {
                    std::uint32_t descriptor[8];
                    std::memcpy(descriptor, reinterpret_cast<const void*>(report.address), sizeof(descriptor));
                    std::fprintf(stderr, "[recode-record] image table fault selected the descriptor %08x %08x %08x %08x %08x %08x %08x %08x (poison record %u)\n", descriptor[0], descriptor[1], descriptor[2], descriptor[3], descriptor[4], descriptor[5], descriptor[6], descriptor[7], report.bytes);
                }
            }
            std::vector<std::uint64_t> pages;
            if (Abi::ForEachFaultPage(words, [&](std::uint64_t page) { pages.push_back(page); }) && !pages.empty()) {
                totals.faultPages += pages.size();
                if (servesFaultPages()) RouteMemory::ServeFaultPages(pages);
            }
        }
        if (const auto probed = words[Abi::ProbeCountWord]; probed != 0u) {
            static std::atomic<std::uint32_t> lines{0};
            for (std::uint32_t slot = 0; slot < std::min(probed, Abi::ProbeSlots) && lines.fetch_add(1, std::memory_order_relaxed) < 600u; ++slot) {
                const auto* entry = words + Abi::ProbeListWord + slot * Abi::ProbeSlotWords;
                float position[4];
                std::memcpy(position, entry + 3, sizeof(position));
                std::fprintf(stderr, "[recode-probe-position] batch %llu program %08x vertex %u instance %u position %g %g %g %g z bits %08x (%u probed)\n", static_cast<unsigned long long>(serial), entry[0], entry[1], entry[2], position[0], position[1], position[2], position[3], entry[5], probed);
            }
        }
        std::memset(bytes.data(), 0, bytes.size());
    }

    void landTableStores(Graphics::Recorder& recorder) {
        auto* table = Resolve::Surfaces();
        for (const auto descriptor : pendingTableStores) {
            std::array<std::uint32_t, 8> words{};
            std::uint64_t base = 0;
            if (GuestMemory::Accessible(reinterpret_cast<const std::byte*>(descriptor), sizeof(words), false)) {
                std::memcpy(words.data(), reinterpret_cast<const void*>(descriptor), sizeof(words));
                try {
                    base = Graphics::DecodeTextureResource(words).baseAddress;
                } catch (const std::exception&) {
                    base = 0;
                }
            }
            std::uint32_t marked = 0;
            if (table != nullptr && base != 0u) {
                for (const auto& record : table->Overlapping(base, 1u)) {
                    if (record->retired || record->key.address != base) continue;
                    const auto owner = Images::OwnerOf(*record);
                    static_cast<void>(Events::GpuWrites().Note(record->key.address, record->key.bytes, owner));
                    static_cast<void>(Events::Shared().Note(record->key.address, record->key.bytes, owner));
                    markRecordWritten(recorder, *table, *record);
                    totals.recordWrites++;
                    marked++;
                }
            }
            static std::uint32_t lines = 0;
            if (Downgrades::Active() && lines < 40u) {
                lines++;
                std::fprintf(stderr, "[recode-table-store] descriptor 0x%llx (image 0x%llx, words %08x %08x %08x %08x): %u records marked written\n", static_cast<unsigned long long>(descriptor), static_cast<unsigned long long>(base), words[0], words[1], words[2], words[3], marked);
            }
        }
        pendingTableStores.clear();
    }

    VkBuffer faultFor(const Context& context, std::uint64_t serial, std::uint64_t completed) {
        while (!faults.empty() && faults.front().serial <= completed && faults.front().serial != serial) {
            readFaults(*faults.front().buffer, faults.front().serial);
            spareFaults.push_back(std::move(faults.front().buffer));
            faults.pop_front();
        }
        if (!pendingTableStores.empty() && context.recorder != nullptr) landTableStores(*context.recorder);
        if (!faults.empty() && faults.back().serial == serial) return faults.back().buffer->Handle();
        std::shared_ptr<Graphics::Buffer> buffer;
        if (!spareFaults.empty()) {
            buffer = std::move(spareFaults.back());
            spareFaults.pop_back();
        } else {
            buffer = std::make_shared<Graphics::Buffer>(context, ShaderRecompiler::BdaAbi::FaultBufferBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            std::memset(buffer->Bytes().data(), 0, buffer->Bytes().size());
        }
        const auto handle = buffer->Handle();
        faults.push_back({std::move(buffer), serial});
        return handle;
    }

    void retireMapId(std::uint64_t id) {
        if (id == 0u) return;
        const auto found = maps.find(id);
        if (found == maps.end()) return;
        if (id == lastMapId) {
            lastMapId = 0;
            lastMapHandle = VK_NULL_HANDLE;
            lastMapEntry = nullptr;
        }
        mapBytes -= found->second.buffer->Bytes().size();
        retiredMaps.push_back(std::move(found->second));
        maps.erase(found);
        totals.mapRetired++;
    }

    VkBuffer mapBuffer(const Context& context, const Tables::Mirror& mirror, std::uint64_t serial, std::uint64_t completed) {
        if (tableMapDeltaEnabled() && mirror.lineage != 0u && context.recorder != nullptr && ring != nullptr && space.has_value()) {
            auto& lin = lineageMaps[mirror.lineage];
            if (lin.buffer != nullptr && mirror.id != 0u && lin.lastMirrorId == mirror.id) {
                lin.lastUse = ++mapUseClock;
                if (lin.keepSerial != serial) {
                    context.recorder->Keep(lin.buffer);
                    lin.keepSerial = serial;
                }
                totals.mapHits++;
                return lin.buffer->Handle();
            }
            if (!context.recorder->RenderPassOpen()) {
                const auto& words = mirror.source != nullptr ? mirror.source->map : mirror.map;
                const auto bytes = std::max<std::size_t>(words.size() * sizeof(std::uint32_t), 16u);
                mapUploadScratch.assign(words.begin(), words.end());
                for (const auto& [position, slot] : mirror.overrides) {
                    if (position < mapUploadScratch.size()) mapUploadScratch[position] = slot;
                }
                if (lin.buffer != nullptr && lin.buffer->Bytes().size() >= bytes && lin.shadow.size() == mapUploadScratch.size()) {
                    deltaRunsScratch.clear();
                    deltaWordsScratch.clear();
                    const std::size_t wordCount = mapUploadScratch.size();
                    const auto* desired = mapUploadScratch.data();
                    auto* shadow = lin.shadow.data();
                    std::size_t idx = 0;
                    while (idx < wordCount) {
                        while (idx + 2u <= wordCount) {
                            std::uint64_t a = 0;
                            std::uint64_t b = 0;
                            std::memcpy(&a, desired + idx, sizeof(a));
                            std::memcpy(&b, shadow + idx, sizeof(b));
                            if (a != b) break;
                            idx += 2u;
                        }
                        while (idx < wordCount && desired[idx] == shadow[idx]) ++idx;
                        if (idx >= wordCount) break;
                        const std::size_t runStart = idx;
                        while (idx < wordCount && desired[idx] != shadow[idx]) ++idx;
                        const std::size_t runLen = idx - runStart;
                        const std::size_t packedOff = deltaWordsScratch.size() * sizeof(std::uint32_t);
                        deltaWordsScratch.insert(deltaWordsScratch.end(), desired + runStart, desired + idx);
                        deltaRunsScratch.push_back(VkBufferCopy{packedOff, runStart * sizeof(std::uint32_t), runLen * sizeof(std::uint32_t)});
                    }
                    const std::size_t changedBytes = deltaWordsScratch.size() * sizeof(std::uint32_t);
                    if (changedBytes == 0u) {
                        lin.lastMirrorId = mirror.id;
                        lin.lastUse = ++mapUseClock;
                        if (lin.keepSerial != serial) {
                            context.recorder->Keep(lin.buffer);
                            lin.keepSerial = serial;
                        }
                        totals.mapHits++;
                        return lin.buffer->Handle();
                    }
                    if (changedBytes <= bytes / 4u) {
                        const auto ringSpan = std::as_bytes(std::span<const std::uint32_t>(deltaWordsScratch));
                        if (const auto ringOff = ringWrite(ringSpan, serial, completed); ringOff.has_value()) {
                            for (auto& region : deltaRunsScratch) region.srcOffset += *ringOff;
                            const auto copyCmd = context.recorder->Commands();
                            const auto copyFn = cmdCopyBufferFn != nullptr ? cmdCopyBufferFn : (cmdCopyBufferFn = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer"));
                            Graphics::RecordMemoryBarrier(context, copyCmd, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                            copyFn(copyCmd, ring->Handle(), lin.buffer->Handle(), static_cast<std::uint32_t>(deltaRunsScratch.size()), deltaRunsScratch.data());
                            Graphics::RecordMemoryBarrier(context, copyCmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
                            for (const auto& region : deltaRunsScratch) {
                                const std::size_t wStart = static_cast<std::size_t>(region.dstOffset / sizeof(std::uint32_t));
                                const std::size_t wLen = static_cast<std::size_t>(region.size / sizeof(std::uint32_t));
                                std::memcpy(shadow + wStart, desired + wStart, wLen * sizeof(std::uint32_t));
                            }
                            lin.lastMirrorId = mirror.id;
                            lin.lastUse = ++mapUseClock;
                            if (lin.keepSerial != serial) {
                                context.recorder->Keep(lin.buffer);
                                lin.keepSerial = serial;
                            }
                            totals.mapUploads++;
                            totals.mapUploadBytes += changedBytes;
                            return lin.buffer->Handle();
                        }
                    }
                }
                const auto allocBytes = std::bit_ceil(std::max<std::size_t>(bytes, std::size_t{4096}));
                if (lineageMaps.size() > 64u) {
                    auto oldest = lineageMaps.end();
                    for (auto it = lineageMaps.begin(); it != lineageMaps.end(); ++it) {
                        if (it->first == mirror.lineage || it->second.buffer == nullptr || it->second.keepSerial > completed) continue;
                        if (oldest == lineageMaps.end() || it->second.lastUse < oldest->second.lastUse) oldest = it;
                    }
                    if (oldest != lineageMaps.end()) {
                        retiredMaps.push_back({std::move(oldest->second.buffer), oldest->second.keepSerial, oldest->second.lastUse});
                        lineageMaps.erase(oldest);
                        mapRetireEpoch++;
                    }
                }
                if (lin.buffer != nullptr) {
                    retiredMaps.push_back({std::move(lin.buffer), serial, lin.lastUse});
                    mapRetireEpoch++;
                }
                std::shared_ptr<Graphics::Buffer> buffer;
                if (const auto bucket = spareMaps.find(allocBytes); bucket != spareMaps.end() && !bucket->second.empty()) {
                    buffer = std::move(bucket->second.back());
                    bucket->second.pop_back();
                    spareMapBytes -= allocBytes;
                } else {
                    buffer = std::make_shared<Graphics::Buffer>(context, allocBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, ResidencyService::ShaderReadMemory(context, allocBytes));
                }
                if (!mapUploadScratch.empty()) std::memcpy(buffer->Bytes().data(), mapUploadScratch.data(), mapUploadScratch.size() * sizeof(std::uint32_t));
                const auto handle = buffer->Handle();
                lin.buffer = std::move(buffer);
                lin.shadow = mapUploadScratch;
                lin.lastMirrorId = mirror.id;
                lin.lastUse = ++mapUseClock;
                lin.keepSerial = serial;
                context.recorder->Keep(lin.buffer);
                totals.mapUploads++;
                totals.mapUploadBytes += bytes;
                return handle;
            }
        }
        if (mirror.id != 0u && mirror.id == lastMapId && lastMapHandle != VK_NULL_HANDLE) {
            if (lastMapEntry != nullptr) {
                lastMapEntry->serial = serial;
                lastMapEntry->lastUse = ++mapUseClock;
            }
            totals.mapHits++;
            return lastMapHandle;
        }
        if (const auto found = maps.find(mirror.id); found != maps.end()) {
            found->second.serial = serial;
            found->second.lastUse = ++mapUseClock;
            totals.mapHits++;
            lastMapId = mirror.id;
            lastMapHandle = found->second.buffer->Handle();
            lastMapEntry = &found->second;
            return lastMapHandle;
        }
        bool destroyedAny = false;
        for (std::size_t index = 0; index < retiredMaps.size();) {
            if (retiredMaps[index].serial > completed) {
                ++index;
                continue;
            }
            auto retired = std::move(retiredMaps[index]);
            retiredMaps[index] = std::move(retiredMaps.back());
            retiredMaps.pop_back();
            const auto retiredBytes = retired.buffer->Bytes().size();
            if (spareMapBytes + retiredBytes <= SpareMapBudgetBytes) {
                spareMaps[retiredBytes].push_back(std::move(retired.buffer));
                spareMapBytes += retiredBytes;
            } else {
                destroyedAny = true;
            }
        }
        if (mapBytes > MapBudgetBytes) {
            const auto targetBytes = (MapBudgetBytes * 3u) / 4u;
            std::vector<std::pair<std::uint64_t, std::uint64_t>> evictable;
            evictable.reserve(maps.size());
            for (const auto& [id, entry] : maps) {
                if (entry.serial <= completed) evictable.emplace_back(entry.lastUse, id);
            }
            std::ranges::sort(evictable);
            for (const auto& [used, id] : evictable) {
                if (mapBytes <= targetBytes) break;
                const auto at = maps.find(id);
                if (at == maps.end()) continue;
                if (at->first == lastMapId) {
                    lastMapId = 0;
                    lastMapHandle = VK_NULL_HANDLE;
                    lastMapEntry = nullptr;
                }
                const auto retiredBytes = at->second.buffer->Bytes().size();
                mapBytes -= retiredBytes;
                if (spareMapBytes + retiredBytes <= SpareMapBudgetBytes) {
                    spareMaps[retiredBytes].push_back(std::move(at->second.buffer));
                    spareMapBytes += retiredBytes;
                } else {
                    destroyedAny = true;
                }
                maps.erase(at);
                totals.mapRetired++;
            }
        }
        if (destroyedAny) mapRetireEpoch++;
        const auto& words = mirror.source != nullptr ? mirror.source->map : mirror.map;
        const auto bytes = std::max<std::size_t>(words.size() * sizeof(std::uint32_t), 16u);
        const auto allocBytes = std::bit_ceil(std::max<std::size_t>(bytes, std::size_t{4096}));
        std::shared_ptr<Graphics::Buffer> buffer;
        if (const auto bucket = spareMaps.find(allocBytes); bucket != spareMaps.end() && !bucket->second.empty()) {
            buffer = std::move(bucket->second.back());
            bucket->second.pop_back();
            spareMapBytes -= allocBytes;
        } else {
            buffer = std::make_shared<Graphics::Buffer>(context, allocBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, ResidencyService::ShaderReadMemory(context, allocBytes));
        }
        if (mirror.overrides.empty()) {
            std::memcpy(buffer->Bytes().data(), words.data(), words.size() * sizeof(std::uint32_t));
        } else {
            mapUploadScratch.assign(words.begin(), words.end());
            for (const auto& [position, slot] : mirror.overrides) {
                if (position < mapUploadScratch.size()) mapUploadScratch[position] = slot;
            }
            std::memcpy(buffer->Bytes().data(), mapUploadScratch.data(), mapUploadScratch.size() * sizeof(std::uint32_t));
        }
        const auto handle = buffer->Handle();
        mapBytes += buffer->Bytes().size();
        auto& stored = maps[mirror.id];
        stored = {std::move(buffer), serial, ++mapUseClock};
        lastMapId = mirror.id;
        lastMapHandle = handle;
        lastMapEntry = &stored;
        totals.mapUploads++;
        totals.mapUploadBytes += bytes;
        return handle;
    }

    std::optional<std::uint64_t> ringWrite(std::span<const std::byte> bytes, std::uint64_t serial, std::uint64_t completed) {
        const auto offset = space->Allocate(bytes.size(), serial, completed);
        if (!offset.has_value()) return std::nullopt;
        std::memcpy(ring->Bytes().data() + *offset, bytes.data(), bytes.size());
        return offset;
    }

    static bool dynamicWordsEnabled() {
        static const bool enabled = std::getenv("APS5_RECODE_NO_DYNAMIC_WORDS") == nullptr;
        return enabled;
    }

    static bool isDynamicWordsBinding(const Bindings::Binding& binding) {
        return dynamicWordsEnabled() && binding.source == Bindings::Source::Words && binding.count == 1u;
    }

    static std::vector<std::uint32_t> layoutKeyFor(const Resolve::ResolvedDraw& draw, std::uint32_t set) {
        auto key = draw.layout.keys[set];
        if (!dynamicWordsEnabled()) return key;
        std::size_t pos = 0;
        for (const auto& binding : draw.layout.bindings) {
            if (binding.set != set) continue;
            if (isDynamicWordsBinding(binding) && pos + 2u < key.size()) key[pos + 2u] |= DynamicLayoutBit;
            pos += 3u;
        }
        return key;
    }

    VkDescriptorSetLayout setLayout(const Context& context, const Resolve::ResolvedDraw& draw, std::uint32_t set) {
        std::lock_guard layoutLock(layoutMutex);
        const auto key = layoutKeyFor(draw, set);
        if (const auto found = layouts.find(key); found != layouts.end()) return found->second;
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        for (const auto& binding : draw.layout.bindings) {
            if (binding.set != set) continue;
            VkShaderStageFlags stages = 0;
            for (const auto& stage : draw.stages) {
                if ((binding.stages & Bindings::StageBit(stage.program.stage)) != 0u) stages |= Graphics::VulkanStage(stage.program.stage);
            }
            const VkDescriptorType type = isDynamicWordsBinding(binding) ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings.push_back({binding.binding, type, binding.count, stages, nullptr});
        }
        VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        info.bindingCount = static_cast<std::uint32_t>(bindings.size());
        info.pBindings = bindings.data();
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        Graphics::Check(context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(context.device, &info, nullptr, &layout), "vkCreateDescriptorSetLayout recode draw");
        layouts.emplace(key, layout);
        return layout;
    }

    VkDescriptorPool createPool(const Context& context, std::uint32_t maxSets = PoolSets, std::uint32_t maxBuffers = PoolBuffers) {
        const std::array<VkDescriptorPoolSize, 2> sizes{{
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, maxBuffers},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, maxSets * 4u},
        }};
        VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        info.maxSets = maxSets;
        info.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
        info.pPoolSizes = sizes.data();
        VkDescriptorPool pool = VK_NULL_HANDLE;
        Graphics::Check(context.Function<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool")(context.device, &info, nullptr, &pool), "vkCreateDescriptorPool recode draw");
        totals.pools++;
        return pool;
    }

    VkDescriptorSet allocateStaticSet(const Context& context, VkDescriptorSetLayout layout) {
        const auto allocateFn = allocateDescriptorSetsFn != nullptr ? allocateDescriptorSetsFn : context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets");
        if (staticPools.empty()) staticPools.push_back(createPool(context, StaticPoolSets, StaticPoolBuffers));
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorSetCount = 1;
        info.pSetLayouts = &layout;
        info.descriptorPool = staticPools.back();
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkResult result = allocateFn(context.device, &info, &set);
        if (result != VK_SUCCESS) {
            staticPools.push_back(createPool(context, StaticPoolSets, StaticPoolBuffers));
            info.descriptorPool = staticPools.back();
            Graphics::Check(allocateFn(context.device, &info, &set), "vkAllocateDescriptorSets recode static");
        }
        return set;
    }

    VkDescriptorPool poolFor(const Context& context, std::uint64_t serial, std::uint64_t completed, bool fresh) {
        while (!pools.empty() && pools.front().second <= completed) {
            CommandEncoder::ResetCompletedDescriptorPool(context.device, pools.front().first, 0, context.Function<PFN_vkResetDescriptorPool>("vkResetDescriptorPool"));
            spare.push_back(pools.front().first);
            pools.pop_front();
        }
        if (!fresh && !pools.empty() && pools.back().second == serial) return pools.back().first;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (!spare.empty()) {
            pool = spare.back();
            spare.pop_back();
        } else {
            pool = createPool(context);
        }
        pools.emplace_back(pool, serial);
        return pool;
    }

    VkDescriptorSet allocateSet(const Context& context, VkDescriptorSetLayout layout, std::uint64_t serial, std::uint64_t completed) {
        if (cachedSetSerial != serial) {
            cachedSets.clear();
            cachedSetSerial = serial;
        }
        auto& bucket = cachedSets[layout];
        if (!bucket.empty()) {
            const auto set = bucket.back();
            bucket.pop_back();
            return set;
        }
        constexpr std::uint32_t Batch = 16u;
        std::array<VkDescriptorSetLayout, Batch> batchLayouts;
        batchLayouts.fill(layout);
        std::array<VkDescriptorSet, Batch> batchSets{};
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorSetCount = Batch;
        info.pSetLayouts = batchLayouts.data();
        const auto allocateFn = allocateDescriptorSetsFn != nullptr ? allocateDescriptorSetsFn : context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets");
        info.descriptorPool = poolFor(context, serial, completed, false);
        VkResult result = allocateFn(context.device, &info, batchSets.data());
        if (result != VK_SUCCESS) {
            info.descriptorPool = poolFor(context, serial, completed, true);
            result = allocateFn(context.device, &info, batchSets.data());
        }
        if (result == VK_SUCCESS) {
            bucket.insert(bucket.end(), batchSets.begin() + 1, batchSets.end());
            return batchSets[0];
        }
        VkDescriptorSet set = VK_NULL_HANDLE;
        info.descriptorSetCount = 1;
        info.pSetLayouts = &layout;
        info.descriptorPool = poolFor(context, serial, completed, true);
        Graphics::Check(allocateFn(context.device, &info, &set), "vkAllocateDescriptorSets recode draw");
        return set;
    }

    template<typename TPut>
    void serveKnownBuffers(const Context& context, const Resolve::ResolvedStage& stage, std::uint64_t serial, std::uint64_t completed, TPut&& put, std::uint64_t skipMask = 0u) {
        if (stage.program.variant == nullptr) return;
        const auto serveStart = TickClock::now();
        struct ServeTimer {
            std::uint64_t& out;
            TickClock::time_point start;
            ~ServeTimer() { out += elapsed(start); }
        } serveTimer{totals.knownSplit[1], serveStart};
        static const std::vector<ShaderRecompiler::DescriptorValue> none;
        const auto& layout = stage.program.variant->info.bindings;
        const auto& known = stage.program.capture != nullptr ? stage.program.capture->snapshot.knownBuffers : none;
        const auto& infos = stage.program.variant->info.info.knownBuffers;
        static const bool ownedGraphicsReads = std::getenv("APS5_RECODE_NO_OWNED_GRAPHICS_KNOWN") == nullptr;
        const bool preferOwnedReads = (ownedGraphicsReads || stage.program.stage == ShaderRecompiler::ShaderStage::Compute || stage.program.stage == ShaderRecompiler::ShaderStage::Mesh) &&
            RouteMemory::ServesOwned() && stage.program.result != nullptr &&
            std::ranges::any_of(stage.program.result->bindings, [](const auto& binding) { return binding.role == ShaderRecompiler::DescriptorRole::BdaPagetable; });
        landKnownWrites(completed);
        const char* const traced = tracedDrawState();
        if (traced != nullptr) {
            tracedKnownProgram = Downgrades::ListedHash(traced, Downgrades::ProgramHash(stage.program.codeAddress)) ? Downgrades::ProgramHash(stage.program.codeAddress) : 0u;
            tracedKnownSerial = serial;
        }
        struct TraceEnd {
            bool traced = false;
            ~TraceEnd() {
                if (traced) tracedKnownProgram = 0u;
            }
        } traceEnd{traced != nullptr};
        const auto currentFrame = ResidencyService::Get().Frame();
        auto currentRemovals = ResidencyService::Get().Removals();
        static const bool serveTimers = std::getenv("APS5_RECODE_SERVE_TIMERS") != nullptr;
        static const bool knownMemoEnabled = std::getenv("APS5_RECODE_NO_KNOWN_MEMO") == nullptr;
        const bool hasMemo = knownMemoEnabled && stage.knownBuffers.size() == layout.knownBufferCount;
        const bool anyStream = streamServes() && MemoryCore::Get().Pages().AnyStream();
        for (std::uint32_t index = 0; index < layout.knownBufferCount; ++index) {
            if (index < 64u && ((skipMask >> index) & 1u) != 0u) continue;
            const auto dword = layout.KnownBufferDword() + index * ShaderRecompiler::KnownBufferDwords;
            const auto write = [&](std::uint64_t device, std::uint64_t bytes, RecordPlans::KnownPath path) {
                if (planned.listing) planned.knownPaths.emplace_back(tapStage(stage) | index, path);
                if (planned.tapping) {
                    const auto& span = hasMemo ? stage.knownBuffers[index] : Resolve::KnownBufferMemo{};
                    const auto tapped = tapStage(stage) | index;
                    tapDecisions.Add(RecordPlans::Field::Known, tapped, RecordPlans::SpanValue(span.address, span.bytes));
                    if (hasMemo) tapCopy(tapped, span.address, device, bytes);
                }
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
                tallyKnownPath(stage, "zero-block");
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
                write(zero, 0u, RecordPlans::KnownPath::Zero);
                continue;
            }
            dumpKnownBuffer(stage, index, address, bytes, index < known.size() ? &known[index] : nullptr);
            if (isWritten && mirrorPart("writes")) {
                const auto subMark = TickClock::now();
                auto served = bytes;
                const auto [noteAddress, noteBytes] = index < known.size() && index < infos.size() ? Resolve::KnownWriteSpan(infos[index], known[index], address, bytes) : std::pair<std::uint64_t, std::uint64_t>{address, bytes};
                auto mapped = mirrorKnownWrite(address, bytes, serial, noteAddress, noteBytes);
                if (mapped == 0u) {
                    const auto committed = GuestMemory::CommittedRanges(address, static_cast<std::size_t>(bytes));
                    if (!committed.empty() && committed.front().first == address && committed.front().second > address && committed.front().second - address < bytes) {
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
                totals.serveSub[0] += elapsed(subMark);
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
            if (anyStream && MemoryCore::Get().Pages().StreamIn(address, bytes)) {
                const auto copied = ringAddress != 0u && bytes <= StreamMemory::CopyLimitBytes ? servedStream(address, bytes, serial, completed) : std::nullopt;
                if (copied.has_value()) {
                    totals.knownCopied++;
                    noteKnownPath("stream copy", address, bytes);
                    tallyKnownPath(stage, "stream copy");
                    write(ringAddress + *copied, bytes, RecordPlans::KnownPath::Stream);
                    continue;
                }
                StreamMemory::Demote(address, bytes, bytes <= StreamMemory::CopyLimitBytes ? StreamReason::CopyRefused : StreamReason::LargeCopy);
            }
            const bool preferOwned = preferOwnedReads && !isPointer;
            static const bool dirtyCopies = std::getenv("APS5_RECODE_NO_DIRTY_KNOWN_COPY") == nullptr;
            auto& pageState = MemoryCore::Get().Pages();
            const bool checkQuiet = preferOwned && dirtyCopies && bytes <= KnownCopyLimitBytes;
            const auto quietMark = serveTimers ? TickClock::now() : TickClock::time_point{};
            const bool quiet = checkQuiet ? pageState.QuietIn(address, bytes) : false;
            if (serveTimers && checkQuiet) totals.serveSub[1] += elapsed(quietMark);
            const bool cpuDirty = checkQuiet && !quiet;
            if (cpuDirty) totals.knownDirtyCopies++;
            const int quietHint = checkQuiet ? (quiet ? 1 : 0) : -1;
            const bool checkedPending = knownPendingFromGuest() && bytes <= KnownCopyLimitBytes;
            const bool pendingRead = checkedPending && gpuPending(address, bytes);
            const int pendingHint = checkedPending ? (pendingRead ? 1 : 0) : -1;
            bool copiedSawGpuWritten = false;
            const auto copyReadOnly = [&] {
                const auto copied = copyKnownBuffer(context, address, bytes, serial, completed, quietHint, &copiedSawGpuWritten, pendingHint);
                if (copied == 0u) return false;
                totals.knownCopied++;
                noteKnownPath("copied", address, bytes);
                tallyKnownPath(stage, "copied");
                write(copied, bytes, RecordPlans::KnownPath::Copied);
                return true;
            };
            if ((!preferOwned || cpuDirty || pendingRead) && copyReadOnly()) continue;
            if (bytes > KnownCopyLimitBytes) {
                const auto& mappedEntry = mappedKnownCache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 51u) & (mappedKnownCache.size() - 1u)];
                if (mappedEntry.mapped != 0u && mappedEntry.gpuWritten && mappedEntry.address == address && mappedEntry.bytes == bytes && mappedEntry.removals == currentRemovals) {
                    totals.knownMapped++;
                    noteKnownPath("mapped", address, bytes);
                    tallyKnownPath(stage, "mapped");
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
                    tallyKnownPath(stage, "mapped");
                    write(stage.knownBuffers[index].mapped, bytes, RecordPlans::KnownPath::Mapped);
                    continue;
                }
                if (const auto found = largeKnown.find(address); found != largeKnown.end() && found->second.bytes == bytes && found->second.removals == removals) {
                    totals.knownMapped++;
                    noteKnownPath("mapped", address, bytes);
                    tallyKnownPath(stage, "mapped");
                    write(found->second.mapped, bytes, RecordPlans::KnownPath::Mapped);
                    continue;
                }
            }
            const auto reach = std::max(bytes, KnownReadableBytes);
            const auto currentGpuWrittenEpoch = pageState.GpuWrittenEpoch();
            bool gpuWritten = copiedSawGpuWritten;
            OwnedKnownEntry* ownedSlot = nullptr;
            if (!gpuWritten && bytes <= KnownBufferLimitBytes) {
                ownedSlot = &ownedKnownCache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 51u) & (ownedKnownCache.size() - 1u)];
                if (ownedSlot->mapped != 0u && ownedSlot->address == address && ownedSlot->bytes == bytes && ownedSlot->removals == currentRemovals && ownedSlot->frame == currentFrame) {
                    if (ownedSlot->gpuWrittenEpoch == currentGpuWrittenEpoch) {
                        totals.knownServed++;
                        noteKnownPath("owned", address, bytes);
                        tallyKnownPath(stage, "owned");
                        write(ownedSlot->mapped, bytes, RecordPlans::KnownPath::Owned);
                        continue;
                    }
                    const auto gpuMark = serveTimers ? TickClock::now() : TickClock::time_point{};
                    gpuWritten = pageState.GpuWrittenIn(address, reach);
                    if (serveTimers) totals.serveSub[1] += elapsed(gpuMark);
                    if (!gpuWritten) {
                        ownedSlot->gpuWrittenEpoch = currentGpuWrittenEpoch;
                        totals.knownServed++;
                        noteKnownPath("owned", address, bytes);
                        tallyKnownPath(stage, "owned");
                        write(ownedSlot->mapped, bytes, RecordPlans::KnownPath::Owned);
                        continue;
                    }
                } else {
                    const auto gpuMark = serveTimers ? TickClock::now() : TickClock::time_point{};
                    gpuWritten = pageState.GpuWrittenIn(address, reach);
                    if (serveTimers) totals.serveSub[1] += elapsed(gpuMark);
                }
            }
            if (bytes <= KnownBufferLimitBytes && !gpuWritten) {
                const auto ownedMark = serveTimers ? TickClock::now() : TickClock::time_point{};
                auto& ownedEntry = *ownedSlot;
                RouteMemory::OwnedSpan span;
                if (((reach != bytes && RouteMemory::ServeOwned(context, address, reach, &span)) || RouteMemory::ServeOwned(context, address, bytes, &span)) && span.address != 0u) {
                    ownedEntry = {address, bytes, currentRemovals, currentFrame, span.address, currentGpuWrittenEpoch};
                    if (serveTimers) totals.serveSub[2] += elapsed(ownedMark);
                    totals.knownServed++;
                    noteKnownPath("owned", address, bytes);
                    tallyKnownPath(stage, "owned");
                    if (context.recorder != nullptr && span.handle != 0u) compareInput(context, *context.recorder, address, bytes, DrawInput{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), static_cast<VkDeviceSize>(address - span.origin)}, 2, stage.program.codeAddress);
                    write(span.address, bytes, RecordPlans::KnownPath::Owned);
                    continue;
                }
                if (serveTimers) totals.serveSub[2] += elapsed(ownedMark);
            }
            if (preferOwned && copyReadOnly()) continue;
            const auto mappedMark = serveTimers ? TickClock::now() : TickClock::time_point{};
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
                    if (mapped == 0u && bytes <= KnownBufferLimitBytes && servesFaultPages()) {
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
            if (serveTimers) totals.serveSub[3] += elapsed(mappedMark);
            if (mapped != 0u) {
                totals.knownMapped++;
                noteKnownPath("mapped", address, bytes);
                tallyKnownPath(stage, "mapped");
                static const bool comparesInputs = std::getenv("APS5_RECODE_INPUT_COMPARE") != nullptr;
                if (comparesInputs && context.recorder != nullptr) {
                    if (const auto located = ResidencyService::Get().Translate(address, bytes); located && located->handle != 0u) compareInput(context, *context.recorder, address, bytes, DrawInput{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(located->handle)), static_cast<VkDeviceSize>(located->offset)}, 2, stage.program.codeAddress);
                }
                if (large) largeKnown[address] = {bytes, mapped, removals};
                write(mapped, bytes, RecordPlans::KnownPath::Mapped);
                continue;
            }
            if (servesKnownPrefixes()) {
                if (const auto [device, length] = ResidencyService::Get().MappedPrefix(address, bytes); device != 0u) {
                    totals.knownPrefixes++;
                    noteKnown(stage, Downgrades::Kind::KnownPrefix, index, address, bytes, length);
                    write(device, length, RecordPlans::KnownPath::Mapped);
                    continue;
                }
            }
            totals.knownRefused++;
            tallyKnownPath(stage, "refused");
            noteKnown(stage, Downgrades::Kind::KnownRefused, index, address, bytes, 0u);
            write(zero, 0u, RecordPlans::KnownPath::Refused);
        }
    }

    struct GpuWatch {
        std::mutex mutex;
        std::vector<std::byte> last;
        std::uint32_t lines = 0;
        bool readSinceChange = false;
    };

    static GpuWatch& gpuWatch() {
        static GpuWatch watch;
        return watch;
    }

    static std::pair<std::uint64_t, std::uint64_t>& gpuWatchRange() {
        static std::pair<std::uint64_t, std::uint64_t> range = [] {
            const char* value = std::getenv("APS5_RECODE_GPU_WATCH");
            if (value == nullptr) return std::pair<std::uint64_t, std::uint64_t>{0u, 0u};
            const char* plus = std::strchr(value, '+');
            return std::pair<std::uint64_t, std::uint64_t>{std::strtoull(value, nullptr, 16), plus != nullptr ? std::min<std::uint64_t>(std::strtoull(plus + 1, nullptr, 16), 65536u) : 0u};
        }();
        return range;
    }

    static void watchWrittenBy(std::uint64_t codeAddress, std::uint64_t address, std::uint64_t bytes) {
        static const char* const listed = std::getenv("APS5_RECODE_GPU_WATCH_WRITTEN_BY");
        auto& range = gpuWatchRange();
        if (listed == nullptr || range.second != 0u || bytes == 0u || !Downgrades::ListedHash(listed, Downgrades::ProgramHash(codeAddress))) return;
        range = {address, std::min<std::uint64_t>(bytes, 256u)};
        std::fprintf(stderr, "[recode-gpu-watch] watching 0x%llx+0x%llx, the start of what %016llx writes\n", static_cast<unsigned long long>(range.first), static_cast<unsigned long long>(range.second), static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)));
    }

    static bool watchesReadsOf(std::uint64_t codeAddress) {
        static const char* const listed = std::getenv("APS5_RECODE_GPU_WATCH_READ_BY");
        return listed != nullptr && gpuWatchRange().second != 0u && Downgrades::ListedHash(listed, Downgrades::ProgramHash(codeAddress));
    }

    void watchOnGpu(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t program, std::uint32_t queue, std::uint64_t submission, bool reader = false) {
        const auto range = gpuWatchRange();
        constexpr std::uint32_t Slots = 4096;
        static const std::uint64_t startsAfter = [] {
            const char* value = std::getenv("APS5_RECODE_GPU_WATCH_AFTER");
            return value != nullptr ? std::strtoull(value, nullptr, 10) * 1'000'000'000ull : 0ull;
        }();
        if (range.second == 0u || elapsed(processStart()) < startsAfter) return;
        const auto span = ResidencyService::Get().Translate(range.first, range.second);
        if (!span || span->handle == 0u) return;
        if (gpuWatchBuffer == nullptr) gpuWatchBuffer = std::make_shared<Graphics::Buffer>(context, Slots * range.second, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const auto slot = nextGpuWatch++ % Slots;
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy region{span->offset, slot * range.second, range.second};
        context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span->handle)), gpuWatchBuffer->Handle(), 1, &region);
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
        recorder.Keep(gpuWatchBuffer);
        recorder.OnComplete([buffer = gpuWatchBuffer, slot, bytes = range.second, base = range.first, program, queue, submission, reader] {
            const auto* now = buffer->Bytes().data() + slot * bytes;
            auto& watch = gpuWatch();
            std::lock_guard lock(watch.mutex);
            static const std::uint64_t after = [] {
                const char* value = std::getenv("APS5_RECODE_GPU_WATCH_AFTER");
                return value != nullptr ? std::strtoull(value, nullptr, 10) * 1'000'000'000ull : 0ull;
            }();
            if (watch.last.size() != bytes || elapsed(processStart()) < after) {
                watch.last.assign(now, now + bytes);
                return;
            }
            if (reader) {
                if (watch.readSinceChange || watch.lines >= 400u) return;
                watch.readSinceChange = true;
                ++watch.lines;
                std::array<std::uint32_t, 4> words{};
                std::memcpy(words.data(), now, std::min<std::size_t>(sizeof(words), static_cast<std::size_t>(bytes)));
                std::fprintf(stderr, "[recode-gpu-watch] queue 0x%x submission %llu draw of %016llx reads %08x %08x %08x %08x (first read since the last change)\n", queue, static_cast<unsigned long long>(submission), static_cast<unsigned long long>(program), words[0], words[1], words[2], words[3]);
                return;
            }
            std::uint64_t first = bytes;
            std::uint64_t lastChanged = 0;
            std::uint64_t changed = 0;
            for (std::uint64_t index = 0; index < bytes; ++index) {
                if (now[index] == watch.last[index]) continue;
                if (first == bytes) first = index;
                lastChanged = index;
                ++changed;
            }
            if (changed != 0u) watch.readSinceChange = false;
            if (changed != 0u && watch.lines < 400u) {
                ++watch.lines;
                const auto at = first & ~std::uint64_t{3};
                std::uint32_t before = 0;
                std::uint32_t after = 0;
                std::memcpy(&before, watch.last.data() + at, 4u);
                std::memcpy(&after, now + at, 4u);
                std::fprintf(stderr, "[recode-gpu-watch] queue 0x%x submission %llu program %016llx changed %llu bytes, first at 0x%llx: %08x -> %08x, last at 0x%llx\n", queue, static_cast<unsigned long long>(submission), static_cast<unsigned long long>(program), static_cast<unsigned long long>(changed), static_cast<unsigned long long>(base + first), before, after, static_cast<unsigned long long>(base + lastChanged));
                static const bool dumps = std::getenv("APS5_RECODE_GPU_WATCH_DUMP") != nullptr;
                if (dumps) {
                    std::string text;
                    for (std::uint64_t offset = 0; offset + 4u <= bytes && offset < 256u; offset += 4u) {
                        std::uint32_t word = 0;
                        std::memcpy(&word, now + offset, 4u);
                        char part[16];
                        std::snprintf(part, sizeof(part), " %08x", word);
                        text += part;
                    }
                    std::fprintf(stderr, "[recode-gpu-watch] words from 0x%llx:%s\n", static_cast<unsigned long long>(base), text.c_str());
                }
            }
            watch.last.assign(now, now + bytes);
        });
    }

    struct InputCompareTotals {
        std::mutex mutex;
        std::map<std::pair<std::uint64_t, int>, std::pair<std::uint64_t, std::uint64_t>> counts;
        std::uint64_t compared = 0;
        std::uint32_t lines = 0;
        std::map<std::string, std::uint64_t> paths;
        std::uint64_t pathNotes = 0;
    };

    static InputCompareTotals& inputCompareTotals() {
        static InputCompareTotals totals;
        return totals;
    }

    void compareInput(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes, const DrawInput& input, int kind, std::uint64_t codeAddress) {
        static const std::uint64_t every = [] {
            const char* value = std::getenv("APS5_RECODE_INPUT_COMPARE");
            return value != nullptr ? std::max<std::uint64_t>(1u, std::strtoull(value, nullptr, 10)) : 0u;
        }();
        constexpr VkDeviceSize SlotBytes = 65536;
        static const std::uint64_t after = [] {
            const char* value = std::getenv("APS5_RECODE_INPUT_COMPARE_AFTER");
            return value != nullptr ? std::strtoull(value, nullptr, 10) * 1'000'000'000ull : 0ull;
        }();
        static const char* const listed = std::getenv("APS5_RECODE_INPUT_COMPARE_PROGRAMS");
        static_cast<void>(context);
        static_cast<void>(recorder);
        if (every == 0u || bytes == 0u || elapsed(processStart()) < after) return;
        if (listed != nullptr && !Downgrades::ListedHash(listed, Downgrades::ProgramHash(codeAddress))) return;
        if (++inputCompareTick % every != 0u) return;
        bytes = std::min<std::uint64_t>(bytes, SlotBytes);
        const auto* guest = reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(address));
        if (!GuestMemory::Accessible(guest, static_cast<std::size_t>(bytes), false)) return;
        auto& pages = MemoryCore::Get().Pages();
        const int state = gpuPending(address, bytes) ? 3 : !pages.GpuOwnedIn(address, bytes).empty() ? 2 : pages.GpuWrittenIn(address, bytes) ? 1 : pages.CleanIn(address, bytes) ? 0 : 4;
        pendingCompares.push_back({address, bytes, input, kind, codeAddress, state, std::vector<std::byte>(guest, guest + bytes)});
    }

    void dumpKnownBuffer(const Resolve::ResolvedStage& stage, std::uint32_t index, std::uint64_t address, std::uint64_t bytes, const ShaderRecompiler::DescriptorValue* descriptor) {
        static const char* const listed = std::getenv("APS5_RECODE_DUMP_KNOWN_BY");
        static const char* const directory = std::getenv("APS5_RECODE_DUMP_DIR");
        if (listed == nullptr || directory == nullptr) return;
        const auto wanted = Downgrades::ProgramHash(stage.program.codeAddress);
        if (!Downgrades::ListedHash(listed, wanted)) return;
        if (TickClock::now() - dumpClock < std::chrono::seconds(recordDumpRequest().seconds)) return;
        static const std::uint32_t repeats = std::max<std::uint32_t>(static_cast<std::uint32_t>(std::strtoul(std::getenv("APS5_RECODE_DUMP_KNOWN_REPEAT") != nullptr ? std::getenv("APS5_RECODE_DUMP_KNOWN_REPEAT") : "1", nullptr, 10)), 1u);
        if (knownDumps[{wanted, index}] >= repeats || bytes == 0u || bytes > (std::uint64_t{1} << 20u)) return;
        if (!GuestMemory::Accessible(reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(address)), static_cast<std::size_t>(bytes), false)) return;
        const auto repeat = knownDumps[{wanted, index}]++;
        char name[200];
        std::snprintf(name, sizeof(name), "%s/known-p%016llx-%u-%llx-%llx%s%s.bin", directory, static_cast<unsigned long long>(wanted), index, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), repeat == 0u ? "" : "-r", repeat == 0u ? "" : std::to_string(repeat).c_str());
        if (auto* out = std::fopen(name, "wb")) {
            std::fwrite(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), 1, static_cast<std::size_t>(bytes), out);
            std::fclose(out);
        }
        std::fprintf(stderr, "[recode-dump] known buffer %u of %016llx: 0x%llx+0x%llx descriptor %08x %08x %08x %08x\n", index, static_cast<unsigned long long>(wanted), static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), descriptor != nullptr ? descriptor->dwords[0] : 0u, descriptor != nullptr ? descriptor->dwords[1] : 0u, descriptor != nullptr ? descriptor->dwords[2] : 0u, descriptor != nullptr ? descriptor->dwords[3] : 0u);
    }

    static void tallyKnownPath(const Resolve::ResolvedStage& stage, const char* path) {
        static const char* const listed = std::getenv("APS5_RECODE_INPUT_COMPARE_PROGRAMS");
        if (listed == nullptr || !Downgrades::ListedHash(listed, Downgrades::ProgramHash(stage.program.codeAddress))) return;
        auto& totals = inputCompareTotals();
        std::lock_guard lock(totals.mutex);
        ++totals.paths[path];
        if (++totals.pathNotes % 2000u != 0u) return;
        std::string line;
        for (const auto& [name, count] : totals.paths) line += " " + name + " " + std::to_string(count);
        std::fprintf(stderr, "[recode-input-compare] known buffers of the listed programs by how they were served:%s\n", line.c_str());
    }

    void flushCompares(const Context& context, Graphics::Recorder& recorder) {
        constexpr std::uint32_t Slots = 512;
        constexpr VkDeviceSize SlotBytes = 65536;
        if (pendingCompares.empty()) return;
        if (inputCompares == nullptr) inputCompares = std::make_shared<Graphics::Buffer>(context, Slots * SlotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const auto commands = recorder.Commands();
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        for (auto& pending : pendingCompares) {
            const auto slot = nextInputCompare++ % Slots;
            const VkBufferCopy region{pending.input.offset, slot * SlotBytes, pending.bytes};
            context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(commands, pending.input.buffer, inputCompares->Handle(), 1, &region);
            recordCompare(recorder, slot, std::move(pending));
        }
        pendingCompares.clear();
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
        recorder.Keep(inputCompares);
    }

    struct PendingCompare {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        DrawInput input;
        int kind = 0;
        std::uint64_t codeAddress = 0;
        int state = 0;
        std::vector<std::byte> before;
    };

    void recordCompare(Graphics::Recorder& recorder, std::uint32_t slot, PendingCompare&& pending) {
        constexpr VkDeviceSize SlotBytes = 65536;
        static const bool listed = std::getenv("APS5_RECODE_INPUT_COMPARE_PROGRAMS") != nullptr;
        recorder.OnComplete([buffer = inputCompares, slot, address = pending.address, bytes = pending.bytes, state = pending.state, kind = pending.kind, codeAddress = pending.codeAddress, before = std::move(pending.before)] {
            const auto* mirrored = buffer->Bytes().data() + slot * SlotBytes;
            std::uint64_t differing = 0;
            std::uint64_t first = 0;
            for (std::uint64_t index = 0; index < bytes; ++index) {
                if (mirrored[index] == before[index]) continue;
                if (differing++ == 0u) first = index & ~std::uint64_t{3};
            }
            auto& totals = inputCompareTotals();
            std::lock_guard lock(totals.mutex);
            auto& entry = totals.counts[{address >> 28u, kind * 8 + state}];
            ++entry.first;
            if (differing != 0u) ++entry.second;
            static const char* const states[] = {"clean", "gpu-written", "gpu-owned", "gpu-pending", "cpu-dirty"};
            static const char* const kinds[] = {"vertex", "index", "known"};
            if (differing != 0u && (state == 0 || listed) && totals.lines < (listed ? 300u : 60u)) {
                ++totals.lines;
                std::uint32_t mirrorWord = 0;
                std::uint32_t guestWord = 0;
                const auto wordBytes = std::min<std::size_t>(4u, static_cast<std::size_t>(bytes - first));
                std::memcpy(&mirrorWord, mirrored + first, wordBytes);
                std::memcpy(&guestWord, before.data() + first, wordBytes);
                std::fprintf(stderr, "[recode-input-compare] %s 0x%llx+0x%llx %s of %016llx: %llu bytes differ, first at +0x%llx (mirror %08x, guest at record %08x)\n", kinds[kind], static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), states[state], static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), static_cast<unsigned long long>(differing), static_cast<unsigned long long>(first), mirrorWord, guestWord);
            }
            if (++totals.compared % (listed ? 500u : 5000u) == 0u) {
                std::string line;
                for (const auto& [key, value] : totals.counts) {
                    char region[32];
                    std::snprintf(region, sizeof(region), " 0x%llx", static_cast<unsigned long long>(key.first << 28u));
                    line += region + std::string("/") + kinds[key.second / 8] + "/" + states[key.second % 8] + " " + std::to_string(value.second) + "/" + std::to_string(value.first);
                }
                std::fprintf(stderr, "[recode-input-compare] %llu compared; differing/compared by 256 MiB region and page state:%s\n", static_cast<unsigned long long>(totals.compared), line.c_str());
            }
        });
    }

    void readIndirectGroups(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, VkBuffer arguments, VkDeviceSize offset, std::uint64_t codeAddress) {
        constexpr std::uint32_t Slots = 4096;
        constexpr VkDeviceSize SlotBytes = 16;
        static const bool readsGroups = std::getenv("APS5_RECODE_INDIRECT_GROUP_COUNTS") != nullptr;
        if ((!readsGroups && captureManifest == nullptr) || !Downgrades::Active()) return;
        if (groupReads == nullptr) groupReads = std::make_shared<Graphics::Buffer>(context, Slots * SlotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const auto slot = nextGroupRead++ % Slots;
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy region{offset, slot * SlotBytes, 3u * sizeof(std::uint32_t)};
        context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(commands, arguments, groupReads->Handle(), 1, &region);
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
        recorder.Keep(groupReads);
        const auto capturedOp = captureManifest != nullptr && captureOp < frameCapture().ops ? static_cast<std::int64_t>(captureOp) : std::int64_t{-1};
        recorder.OnComplete([buffer = groupReads, slot, codeAddress, capturedOp] {
            std::uint32_t counts[3] = {};
            std::memcpy(counts, buffer->Bytes().data() + slot * SlotBytes, sizeof(counts));
            Downgrades::NoteGroups(codeAddress, static_cast<std::uint64_t>(counts[0]) * counts[1] * counts[2]);
            if (capturedOp >= 0) NoteCaptureEvent("indirect groups of op " + std::to_string(capturedOp) + " program " + std::to_string(Downgrades::ProgramHash(codeAddress)) + ": " + std::to_string(counts[0]) + "x" + std::to_string(counts[1]) + "x" + std::to_string(counts[2]));
        });
    }

    static bool indirectPassContinueEnabled() {
        static const bool enabled = std::getenv("APS5_RECODE_NO_INDIRECT_PASS_CONTINUE") == nullptr;
        return enabled;
    }

    static bool indirectPrepatchEnabled() {
        static const bool enabled = [] {
            const char* value = std::getenv("APS5_RECODE_NO_INDIRECT_PREPATCH");
            return value == nullptr || std::strcmp(value, "0") == 0;
        }();
        return enabled;
    }

    bool willProbeDrawArguments(const Pm4::DrawParameters::IndirectDraw& args, std::uint64_t codeAddress) const {
        if (!Downgrades::Active() || args.count == 0u || args.recordBytes > 24u) return false;
        const auto found = argumentProbes.find(codeAddress);
        const auto seen = (found != argumentProbes.end() ? found->second : 0u) + 1u;
        return argumentCensusOn() || seen <= 2u || seen % 200u == 0u;
    }

    void probeDrawArguments(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, const Pm4::DrawParameters::IndirectDraw& args, bool indexed, const char* source, VkBuffer arguments, VkDeviceSize offset, const std::optional<DrawInput>& count, std::uint64_t codeAddress, VkBuffer original = VK_NULL_HANDLE, VkDeviceSize originalOffset = 0) {
        constexpr std::uint32_t Slots = 1024;
        constexpr VkDeviceSize SlotBytes = 64;
        constexpr VkDeviceSize CountOffset = 24;
        constexpr VkDeviceSize OriginalOffset = 32;
        if (!Downgrades::Active() || args.count == 0u || args.recordBytes > CountOffset) return;
        const auto seen = ++argumentProbes[codeAddress];
        const bool census = argumentCensusOn();
        if (!census && seen > 2u && seen % 200u != 0u) return;
        if (argumentReads == nullptr) argumentReads = std::make_shared<Graphics::Buffer>(context, Slots * SlotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const auto slot = nextArgumentRead++ % Slots;
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        Graphics::CopyBuffer(context, commands, arguments, offset, argumentReads->Handle(), slot * SlotBytes, args.recordBytes);
        if (count) Graphics::CopyBuffer(context, commands, count->buffer, count->offset, argumentReads->Handle(), slot * SlotBytes + CountOffset, sizeof(std::uint32_t));
        const bool copiesOriginal = original != VK_NULL_HANDLE;
        if (copiesOriginal) Graphics::CopyBuffer(context, commands, original, originalOffset, argumentReads->Handle(), slot * SlotBytes + OriginalOffset, args.recordBytes);
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
        recorder.Keep(argumentReads);
        recorder.OnComplete([buffer = argumentReads, slot, codeAddress, indexed, source, seen, records = args.count, guest = args.arguments, counted = count.has_value(), census, copiesOriginal] {
            std::uint32_t words[8] = {};
            std::memcpy(words, buffer->Bytes().data() + slot * SlotBytes, sizeof(words));
            std::uint32_t originalWords[2] = {};
            std::memcpy(originalWords, buffer->Bytes().data() + slot * SlotBytes + OriginalOffset, sizeof(originalWords));
            if (copiesOriginal && words[1] != originalWords[1]) std::fprintf(stderr, "[recode-arguments] %016llx indirect draw %u: the check changed the first record from %u elements x %u instances\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), seen, originalWords[0], originalWords[1]);
            if (census) noteArgumentCensus(codeAddress, words[0], words[1], counted ? words[6] : 1u);
            if (census && seen > 2u && seen % 200u != 0u) return;
            char counter[48] = "";
            if (counted) std::snprintf(counter, sizeof(counter), ", count buffer holds %u", words[6]);
            if (indexed) std::fprintf(stderr, "[recode-arguments] %016llx indirect draw %u (%s, %u records at 0x%llx%s): first record indices %u instances %u first index %u vertex offset %d first instance %u\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), seen, source, records, static_cast<unsigned long long>(guest), counter, words[0], words[1], words[2], static_cast<std::int32_t>(words[3]), words[4]);
            else std::fprintf(stderr, "[recode-arguments] %016llx indirect draw %u (%s, %u records at 0x%llx%s): first record vertices %u instances %u first vertex %u first instance %u\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), seen, source, records, static_cast<unsigned long long>(guest), counter, words[0], words[1], words[2], words[3]);
        });
    }

    static void noteImage(const Resolve::ResolvedStage& stage, Downgrades::Kind kind, std::uint32_t index, const Heap::SlotRequest& request, const char* what) {
        if (!Downgrades::Active()) return;
        char text[256];
        try {
            const auto resource = Graphics::DecodeTextureResource(request.words);
            std::snprintf(text, sizeof(text), "%s 0x%llx %ux%u fmt %u mips %u", what, static_cast<unsigned long long>(resource.baseAddress), resource.width, resource.height, resource.format, resource.mipCount);
        } catch (const std::exception&) {
            std::snprintf(text, sizeof(text), "%s (undecodable)", what);
        }
        Downgrades::Note(stage.program.codeAddress, kind, index, text);
    }

    static void noteKnown(const Resolve::ResolvedStage& stage, Downgrades::Kind kind, std::uint32_t index, std::uint64_t address, std::uint64_t bytes, std::uint64_t served) {
        if (!Downgrades::Active()) return;
        char text[96];
        std::snprintf(text, sizeof(text), "0x%llx+0x%llx served 0x%llx", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(served));
        if (kind == Downgrades::Kind::KnownPrefix && served * 2u < bytes) kind = Downgrades::Kind::KnownShort;
        Downgrades::Note(stage.program.codeAddress, kind, index, text);
    }

    bool rangeReadableCached(std::uint64_t address, std::uint64_t bytes) {
        if (knownCopyMemoEnabled()) {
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
        if (!GuestArena::GuestArenaContains_nid_postfix(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes))) return false;
        return GuestMemory::Accessible(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes), false);
    }

    std::optional<std::uint64_t> ringCopy(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed, bool skipPendingCheck = false, bool skipOwnedCheck = false, bool skipReadableCheck = false) {
        if (!skipReadableCheck && !rangeReadableCached(address, bytes)) return std::nullopt;
        if ((!skipOwnedCheck && !MemoryCore::Get().Pages().NoGpuOwnedIn(address, bytes)) || (!skipPendingCheck && gpuPending(address, bytes))) return std::nullopt;
        return ringWrite(std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(bytes)), serial, completed);
    }

    std::optional<std::uint64_t> streamCopy(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed) {
        const auto started = TickClock::now();
        const auto offset = ringCopy(address, bytes, serial, completed);
        if (offset.has_value()) {
            StreamMemory::NoteCopy(address, bytes, elapsed(started));
            if (planned.tapping) noteTapCopy(ringAddress + *offset, bytes, tapDigest(address, bytes));
        }
        return offset;
    }

    std::optional<std::uint64_t> servedStream(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed) {
        if (planned.active && planned.work != nullptr) {
            if (const auto batched = runStreamCopy(address, bytes, serial, completed); batched.has_value()) return batched;
        }
        return streamCopy(address, bytes, serial, completed);
    }

    std::optional<std::uint64_t> runStreamCopy(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed) {
        const auto run = planned.work->operation.structure.run;
        if (runStream.queue != planned.queue || runStream.run != run || runStream.serial != serial) buildRunStream(run, serial, completed);
        if (!runStream.built) return std::nullopt;
        const auto offset = RecordPlans::Locate(runStream.batch, address, bytes);
        if (!offset.has_value()) return std::nullopt;
        const auto device = ringAddress + runStream.base + *offset;
        if (device % alignment != 0u || !MemoryCore::Get().Pages().NoGpuOwnedIn(address, bytes) || gpuPending(address, bytes)) {
            RecordPlans::Note(RecordPlans::Count::PrologueRefused);
            return std::nullopt;
        }
        RecordPlans::Note(RecordPlans::Count::PrologueServed);
        StreamMemory::NoteCopy(address, bytes, 0u);
        return runStream.base + *offset;
    }

    void addRunStreams(const Resolve::ResolvedDraw& work) {
        auto& pages = MemoryCore::Get().Pages();
        for (const auto& stage : work.stages) {
            if (stage.program.variant == nullptr || stage.knownBuffers.size() != stage.program.variant->info.bindings.knownBufferCount) continue;
            for (const auto& known : stage.knownBuffers) {
                if (known.written || known.address == 0u || known.bytes == 0u || known.bytes > StreamMemory::CopyLimitBytes || !pages.StreamIn(known.address, known.bytes)) continue;
                runStream.ranges.push_back({known.address, known.bytes});
            }
        }
    }

    void buildRunStream(std::uint64_t run, std::uint64_t serial, std::uint64_t completed) {
        const auto started = TickClock::now();
        runStream.queue = planned.queue;
        runStream.run = run;
        runStream.serial = serial;
        runStream.built = false;
        runStream.base = 0;
        runStream.ranges.clear();
        addRunStreams(*planned.work);
        const auto queue = planned.queue;
        static_cast<void>(Loop::QueueFor(queue).TryForEachLeading([&](const Loop::Item& item) {
            if (item.operation.queue != queue || item.operation.structure.run != run || item.resolved == nullptr || !(IsDraw(item.operation.kind) || IsDispatch(item.operation.kind))) return false;
            addRunStreams(*item.resolved);
            return runStream.ranges.size() < RunStreamRanges;
        }));
        auto& pages = MemoryCore::Get().Pages();
        std::erase_if(runStream.ranges, [&](const RecordPlans::StreamRange& range) { return !rangeReadableCached(range.address, range.bytes) || !pages.NoGpuOwnedIn(range.address, range.bytes) || gpuPending(range.address, range.bytes); });
        runStream.batch = RecordPlans::PlanBatch(runStream.ranges);
        const auto& batch = runStream.batch;
        if (batch.ranges < 2u || batch.bytes == 0u || batch.bytes > RecordPlans::BatchLimitBytes) {
            StageCosts::Note(StageCosts::Stage::RunPrologue, elapsed(started), 1u);
            return;
        }
        const auto offset = space->Allocate(batch.bytes + RecordPlans::BatchAlignment, serial, completed);
        if (!offset.has_value()) {
            StageCosts::Note(StageCosts::Stage::RunPrologue, elapsed(started), 1u);
            return;
        }
        const auto phase = (ringAddress + *offset) % RecordPlans::BatchAlignment;
        runStream.base = *offset + (phase == 0u ? 0u : RecordPlans::BatchAlignment - phase);
        auto* bytes = ring->Bytes().data() + runStream.base;
        for (std::size_t index = 0; index < batch.spans.size(); ++index) {
            const auto& span = batch.spans[index];
            std::memcpy(bytes + batch.offsets[index], reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(span.address)), static_cast<std::size_t>(span.bytes));
        }
        runStream.built = true;
        RecordPlans::Note(RecordPlans::Count::Prologues);
        RecordPlans::Note(RecordPlans::Count::PrologueRanges, batch.ranges);
        RecordPlans::Note(RecordPlans::Count::PrologueSpans, batch.spans.size());
        RecordPlans::Note(RecordPlans::Count::PrologueBytes, batch.bytes);
        StageCosts::Note(StageCosts::Stage::RunPrologue, elapsed(started), 1u);
    }

    static bool sameVertexInput(const Graphics::VertexInputLayout& left, const Graphics::VertexInputLayout& right) {
        const auto sameBinding = [](const VkVertexInputBindingDescription& a, const VkVertexInputBindingDescription& b) { return a.binding == b.binding && a.stride == b.stride && a.inputRate == b.inputRate; };
        const auto sameAttribute = [](const VkVertexInputAttributeDescription& a, const VkVertexInputAttributeDescription& b) { return a.location == b.location && a.binding == b.binding && a.format == b.format && a.offset == b.offset; };
        return std::ranges::equal(left.bindings, right.bindings, sameBinding) && std::ranges::equal(left.attributes, right.attributes, sameAttribute) && left.zeroLayoutLocations == right.zeroLayoutLocations;
    }

    static std::uint64_t vertexInputHash(const Graphics::VertexInputLayout& input) {
        std::uint64_t hash = 0xcbf29ce484222325ull;
        const auto mix = [&](std::uint64_t value) { hash = (hash ^ value) * 0x100000001b3ull; };
        for (const auto& binding : input.bindings) mix((static_cast<std::uint64_t>(binding.binding) << 40u) ^ (static_cast<std::uint64_t>(binding.stride) << 8u) ^ binding.inputRate);
        for (const auto& attribute : input.attributes) mix((static_cast<std::uint64_t>(attribute.location) << 48u) ^ (static_cast<std::uint64_t>(attribute.binding) << 40u) ^ (static_cast<std::uint64_t>(attribute.format) << 20u) ^ attribute.offset);
        for (const auto location : input.zeroLayoutLocations) mix(location);
        return hash;
    }

    template <typename THandle>
    static std::uint64_t handleBits(THandle handle) {
        return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(handle));
    }

    template <typename THandle>
    static THandle handleFrom(std::uint64_t bits) {
        return reinterpret_cast<THandle>(static_cast<std::uintptr_t>(bits));
    }

    RecordPlans::Generations plannedGenerations() const {
        const auto* heap = Resolve::HeapDevice();
        const std::uint64_t wide = Graphics::RuntimeSwitches::Set(Graphics::RuntimeSwitch::WideLibraryKeys) ? 1u : 0u;
        const auto heapBits = heap != nullptr ? (handleBits(heap) * 0x9e3779b97f4a7c15ull) ^ handleBits(heap->Layout()) : 0u;
        return {(recordEpoch << 1u) | wide, heapBits};
    }

    bool plannedCaptures() const {
        return planned.active && (planned.learn || planned.verify);
    }

    void plannedEmit(RecordPlans::Step step, std::uint64_t handle, std::uint32_t first, std::uint32_t count) {
        plannedCapture.Emit({step, handle, first, count});
    }

    void plannedMiss(RecordPlans::Miss miss) {
        emitFallback(miss == RecordPlans::Miss::Targets ? RecordPlans::EmitMiss::Pass : miss == RecordPlans::Miss::Records ? RecordPlans::EmitMiss::Records : RecordPlans::EmitMiss::Objects);
        planned.replay = false;
        planned.plan = nullptr;
        planned.miss = miss;
        planned.learn = true;
    }

    void notePlannedDraw(const Graphics::PipelineSetLayouts& sets, const std::shared_ptr<Graphics::Pipeline>& pipeline, std::uint64_t storeHash, const Graphics::VertexInputLayout& vertexInput, const std::optional<Graphics::State>& masked, std::uint32_t outputMask) {
        planned.mainLayout = handleBits(sets.main);
        planned.fragmentLayout = sets.split ? handleBits(sets.fragment) : 0u;
        planned.drawPipeline = pipeline;
        planned.pipelineHash = storeHash;
        planned.vertexHash = vertexInputHash(vertexInput);
        if (planned.learn) {
            planned.vertexInput = std::make_shared<const Graphics::VertexInputLayout>(vertexInput);
            planned.masked = std::make_shared<const std::optional<Graphics::State>>(masked);
        }
        plannedEmit(RecordPlans::Step::Layout, planned.mainLayout, 0u, 0u);
        plannedEmit(RecordPlans::Step::Layout, planned.fragmentLayout, 1u, 0u);
        plannedEmit(RecordPlans::Step::Vertex, planned.vertexHash, static_cast<std::uint32_t>(vertexInput.bindings.size()), static_cast<std::uint32_t>(vertexInput.attributes.size()));
        plannedEmit(RecordPlans::Step::Pipeline, handleBits(pipeline.get()), 0u, 0u);
        plannedEmit(RecordPlans::Step::Masked, outputMask, masked.has_value() ? 1u : 0u, 0u);
    }

    void beginPlanned(const Resolve::ResolvedDraw& work, bool dispatch) {
        if (!RecordPlans::Enabled()) return;
        decidePlanned(work, dispatch);
        if (!RecordPlans::TapeEnabled()) return;
        if (planned.replay && planned.plan != nullptr) beginTape(work, *planned.plan);
        planned.tapping = (dispatch || drawTapes(work)) && (planned.learn || planned.verify) && !tapeDiagnostics();
        if (planned.tapping) {
            tapDecisions.Clear();
            predictedDecisions.Clear();
            tapCopyDigests.fill({});
        }
        beginEmit();
        if (!planned.tape) flushRunNotes(RecordPlans::Flush::Fallback);
    }

    static bool drawTapes(const Resolve::ResolvedDraw& work) {
        return work.state != nullptr && !work.state->stages.mesh.has_value();
    }

    static bool tapeDiagnostics() {
        static const bool fixed = frameCapture().ops != 0u || nanCensus().draws != 0u || dumpsRecords() || tracedDrawState() != nullptr || !targetTraceList().empty() || hangMarking() || watchesBatchPrograms() || Images::WatchesRecords() || sourcesOfProgram() != 0u || dumpsSampledEnabled() || [] {
            const char* value = std::getenv("APS5_RECODE_PROBE_OUTPUT");
            return value != nullptr && *value != '\0';
        }();
        return fixed || Downgrades::Watching();
    }

    RecordPlans::RunStamp tapeStamp() const {
        RecordPlans::RunStamp stamp;
        stamp.heap = reinterpret_cast<std::uintptr_t>(Resolve::HeapDevice());
        stamp.tapeEpoch = RecordPlans::TapeEpoch();
        stamp.mapRetireEpoch = mapRetireEpoch;
        stamp.depthGeneration = Images::DepthRecordsOn() ? Images::Depths().Generation() : 0u;
        const auto& residency = ResidencyService::Get();
        stamp.removals = residency.Removals();
        stamp.residencyFrame = residency.Frame();
        stamp.consumeEpoch = MemoryCore::Get().ConsumeEpoch();
        stamp.allocations = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        stamp.diagnostics = tapeDiagnostics();
        return stamp;
    }

    void flushRunNotes(RecordPlans::Flush cause) {
        if (!runNotes.Pending()) return;
        const auto started = TickClock::now();
        static_cast<void>(runNotes.Drain(cause, Events::Shared()));
        RecordPlans::Note(RecordPlans::Count::Epilogues);
        pendingRunNotes().store(false, std::memory_order_release);
        StageCosts::Note(StageCosts::Stage::RunEpilogue, elapsed(started), 1u);
    }

    void openTapeRun(std::uint32_t queue, std::uint64_t run) {
        if (tapeRun.open && tapeRun.queue == queue && tapeRun.run == run) {
            const auto consumeEpoch = MemoryCore::Get().ConsumeEpoch();
            const auto residencyFrame = ResidencyService::Get().Frame();
            if (consumeEpoch == tapeRun.stamp.consumeEpoch && residencyFrame == tapeRun.stamp.residencyFrame) return;
            flushRunNotes(RecordPlans::Flush::Frame);
            tapeRun.stamp = tapeStamp();
            return;
        }
        flushRunNotes(RecordPlans::Flush::RunEnd);
        tapeRun.open = true;
        tapeRun.queue = queue;
        tapeRun.run = run;
        tapeRun.stamp = tapeStamp();
        runNotes.Open(queue, run);
    }

    void beginTape(const Resolve::ResolvedDraw& work, RecordPlans::Plan& plan) {
        openTapeRun(planned.queue, work.operation.structure.run);
        if (!planned.dispatch && (!drawTapes(work) || (plan.taped && !RecordPlans::TapesIndirect(plan.pass.indirect)))) {
            planned.tapeMiss = RecordPlans::Miss::Ineligible;
            return;
        }
        if (!plan.taped) {
            plannedMiss(RecordPlans::Miss::NoRecordPlan);
            return;
        }
        const auto check = RecordPlans::CheckRun(plan.stamp, tapeRun.stamp);
        if (check != RecordPlans::RunCheck::None) RecordPlans::NoteRunCheck(check);
        if (check == RecordPlans::RunCheck::Diagnostics) {
            planned.tapeMiss = RecordPlans::Miss::RunCheck;
            return;
        }
        if (check != RecordPlans::RunCheck::None) {
            plannedMiss(RecordPlans::Miss::RunCheck);
            return;
        }
        if (!RecordPlans::RecordsCurrent(plan.records)) {
            if (RecordPlans::EmitEnabled()) RecordPlans::NoteEmitMiss(RecordPlans::EmitMiss::Records);
            plannedMiss(RecordPlans::Miss::Records);
            return;
        }
        if (runNotes.Operations() >= RecordPlans::RunNoteOperations) {
            flushRunNotes(RecordPlans::Flush::Limit);
            runNotes.Open(planned.queue, work.operation.structure.run);
        }
        runNotes.NoteOperation();
        planned.tape = true;
    }

    void tapeUseRanges(const Resolve::ResolvedDraw& work, bool all) {
        auto& readers = tapeReadersScratch;
        auto& writers = tapeWritersScratch;
        readers.clear();
        writers.clear();
        for (std::size_t index = 0; index < work.uses.size(); ++index) {
            const auto& use = work.uses[index];
            if (use.size == 0u) continue;
            if (!all && (index >= work.imageBegin || (index >= work.targetBegin && index < work.targetEnd))) continue;
            (use.write ? writers : readers).emplace_back(use.address, use.size);
        }
    }

    bool tapePreClear(const Context& context, const Resolve::ResolvedDraw& work) {
        auto* table = Resolve::Surfaces();
        if (table == nullptr || context.recorder == nullptr || !ownsImages()) return true;
        if (shadowsGhosts() && !shadowGhosts.empty()) return false;
        tapeUseRanges(work, false);
        if (!pendingGhosts.empty() && pendingGhostsOverlap(tapeReadersScratch, tapeWritersScratch)) return false;
        if (RecordPlans::PreciseTapeChecksEnabled()) std::erase_if(tapeWritersScratch, [](const auto& range) { return wideWrite(range.second); });
        if (!Images::DepthRecordsOn()) {
            if (tapeRun.depthGeneration != ~std::uint64_t{0}) {
                tapeRun.depthGeneration = ~std::uint64_t{0};
                tapeRun.depth.Assign({});
            }
        } else if (Images::Depths().Generation() != tapeRun.depthGeneration) {
            tapeRun.depthGeneration = Images::Depths().ExtentSpans(tapeDepthScratch);
            tapeRun.depth.Assign(tapeDepthScratch);
        }
        return RecordPlans::PreClear(*table, tapeRun.depth, tapeReadersScratch, tapeWritersScratch);
    }

    void tapPre(const Context& context, const Resolve::ResolvedDraw& work) {
        auto* table = Resolve::Surfaces();
        bool acted = shadowsGhosts() && !shadowGhosts.empty();
        if (table != nullptr && context.recorder != nullptr && ownsImages() && !acted) {
            tapeUseRanges(work, false);
            auto& writers = tapeWritersScratch;
            std::erase_if(writers, [](const auto& range) { return wideWrite(range.second); });
            acted = !table->StaleOverlappingIn(tapeReadersScratch).empty() || (handsOverForWriters() && !table->GpuNewerOverlappingIn(writers).empty());
            if (!acted && !pendingGhosts.empty()) acted = pendingGhostsOverlap(tapeReadersScratch, writers);
            if (!acted && Images::DepthRecordsOn()) acted = !Images::Depths().OverlappingIn(tapeReadersScratch).empty() || (handsOverForWriters() && !Images::Depths().OverlappingAspectsIn(writers).empty());
        }
        tapDecisions.Add(RecordPlans::Field::Pre, 0u, acted ? 1u : 0u);
    }

    bool tapeReadsPending(const Resolve::ResolvedDraw& work, const Pm4::DrawParameters* parameters) {
        if (!runNotes.Pending()) return false;
        tapeUseRanges(work, true);
        auto& known = tapeKnownScratch;
        auto& inputs = tapeInputsScratch;
        known.clear();
        inputs.clear();
        for (const auto& stage : work.stages) {
            for (const auto& buffer : stage.knownBuffers) known.emplace_back(buffer.address, buffer.bytes);
        }
        if (parameters == nullptr) {
            if (work.operation.dispatch.indirect) inputs.emplace_back(work.operation.dispatch.indirectAddress, 3u * sizeof(std::uint32_t));
        } else {
            if (!work.stages.empty()) {
                for (const auto& attribute : work.stages.front().program.vertexAttributes) {
                    if (const auto address = vertexAddress(attribute); address != 0u) inputs.emplace_back(address, Graphics::VertexBufferExtent(attribute));
                }
            }
            if (parameters->indexed && parameters->indexAddress != 0u) inputs.emplace_back(parameters->indexAddress, static_cast<std::uint64_t>(parameters->indexCount) * parameters->indexSize);
            if (parameters->indirect.has_value()) {
                inputs.emplace_back(parameters->indirect->arguments, parameters->indirect->RangeBytes());
                if (parameters->indirect->countIndirect) inputs.emplace_back(parameters->indirect->countAddress, sizeof(std::uint32_t));
            }
        }
        const RecordPlans::OperationReads reads{tapeReadersScratch, tapeWritersScratch, work.decodeReads, known, inputs};
        if (RecordPlans::ReadsPending(runNotes, reads)) return true;
        if (auto* table = Resolve::Surfaces(); table != nullptr && table->HasWork()) return true;
        return false;
    }

    void deferRunNotes(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const char* source) {
        for (const auto& [begin, end] : ranges) runNotes.Add(begin, end, 0u, source);
        RouteMemory::NoteGpuWrites(ranges);
        if (runNotes.Pending()) pendingRunNotes().store(true, std::memory_order_release);
    }

    std::uint32_t tapStage(const Resolve::ResolvedStage& stage) const {
        if (planned.work == nullptr) return 0u;
        const auto& stages = planned.work->stages;
        if (stages.empty() || &stage < stages.data() || &stage >= stages.data() + stages.size()) return 0u;
        return static_cast<std::uint32_t>(&stage - stages.data()) << 16u;
    }

    static std::uint64_t slotsValue(std::span<const std::uint32_t> slots) {
        return RecordPlans::BytesValue(std::as_bytes(slots));
    }

    static std::size_t tapCopySlot(std::uint64_t device) {
        return static_cast<std::size_t>(((device >> 4u) * 11400714819323198485ull) >> 58u);
    }

    void noteTapCopy(std::uint64_t device, std::uint64_t bytes, std::pair<std::uint64_t, std::uint64_t> digest) {
        if (!planned.tapping) return;
        tapCopyDigests[tapCopySlot(device)] = {device, std::min<std::uint64_t>(bytes, RecordPlans::CopyHashBytes), digest};
    }

    std::pair<std::uint64_t, std::uint64_t> tapDigest(std::uint64_t address, std::uint64_t bytes) const {
        return digestKnownBytes(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), static_cast<std::size_t>(std::min<std::uint64_t>(bytes, RecordPlans::CopyHashBytes)));
    }

    void tapCopy(std::uint32_t index, std::uint64_t address, std::uint64_t device, std::uint64_t bytes) {
        if (ringAddress == 0u || device < ringAddress || device >= ringAddress + RingBytes || bytes == 0u) return;
        const auto length = std::min<std::uint64_t>(bytes, RecordPlans::CopyHashBytes);
        const auto& copied = tapCopyDigests[tapCopySlot(device)];
        if (copied.device != device || copied.length != length) return;
        if (!GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), static_cast<std::size_t>(length), false)) return;
        if (tapDigest(address, bytes) != copied.digest) tapDecisions.Add(RecordPlans::Field::Copies, index, RecordPlans::SpanValue(address, bytes));
    }

    static bool insideRecords(const std::vector<RecordPlans::LearnedRecord>& records, std::uint64_t address, std::uint64_t bytes) {
        return std::ranges::any_of(records, [&](const RecordPlans::LearnedRecord& learned) {
            const auto record = learned.record.lock();
            return record != nullptr && record->key.address <= address && address + bytes <= record->key.address + record->key.bytes;
        });
    }

    void predictDispatch(const Context& context, const Resolve::ResolvedDraw& dispatch, const std::array<std::uint32_t, 3>& groups, const RecordPlans::Plan& plan) {
        const auto& stage = dispatch.stages.front();
        auto& known = tapeKnownScratch;
        known.clear();
        RecordPlans::DispatchPatch patch;
        patch.preClear = tapePreClear(context, dispatch);
        patch.dispatch = RecordPlans::DispatchValue(dispatch.operation.dispatch.indirect, groups);
        patch.knownPredicted = stage.program.variant != nullptr && stage.knownBuffers.size() == stage.program.variant->info.bindings.knownBufferCount;
        if (patch.knownPredicted) {
            for (const auto& buffer : stage.knownBuffers) known.emplace_back(buffer.address, buffer.bytes);
        }
        patch.known = known;
        patch.keeps = plan.fixedKeeps + static_cast<std::uint32_t>(stage.owners.size());
        patch.records = plan.records.size();
        std::vector<RecordPlans::NoteRange> notes;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
        for (const auto& use : dispatch.uses) {
            if (!use.write || insideRecords(plan.records, use.address, use.size)) continue;
            ranges.emplace_back(use.address, use.address + use.size);
        }
        keepNarrowRanges(ranges);
        for (const auto& [begin, end] : ranges) notes.push_back({begin, end, 0u, nullptr});
        patch.notes = RecordPlans::NotesValue(std::move(notes));
        RecordPlans::PredictDispatch(plan.decisions, patch, predictedDecisions);
        planned.predicted = true;
    }

    static RecordPlans::PassId tapePassId(Graphics::Recorder& recorder) {
        const auto* table = Resolve::Surfaces();
        return {recorder.Id(), recorder.RenderPassGeneration(), recorder.OpenBatchSerial(), table != nullptr ? table->Retirements() : 0u, Images::DepthRecordsOn() ? Images::Depths().Generation() : 0u, Graphics::DepthSurfacesReleased()};
    }

    static bool tracksPass() {
        return recordsTargets() && memoizesTargets();
    }

    bool passMemoCurrent(Graphics::Recorder& recorder, const Graphics::State& state) {
        const auto& memo = recordTargetMemo;
        if (!memo.valid || !tracksPass() || !tapePass.Current(tapePassId(recorder))) return false;
        if (state.colors.size() != memo.colors.size() || !std::equal(state.colors.begin(), state.colors.end(), memo.colors.begin())) return false;
        if (state.depth.has_value() != memo.depth.has_value() || (state.depth && !(*state.depth == *memo.depth))) return false;
        return std::ranges::none_of(memo.targetRecords, [](const std::shared_ptr<Images::Surface>& record) { return record == nullptr || record->retired; });
    }

    bool tapeTargetsClear(const Context& context, const Resolve::ResolvedDraw& draw) {
        auto* table = Resolve::Surfaces();
        if (table == nullptr || context.recorder == nullptr || !ownsImages() || draw.state == nullptr) return true;
        auto& targets = tapeTargetsScratch;
        targets.clear();
        for (std::size_t index = draw.targetBegin; index < draw.targetEnd && index < draw.uses.size(); ++index) {
            const auto& use = draw.uses[index];
            if (use.size != 0u) targets.emplace_back(use.address, use.size);
        }
        if (targets.empty()) return true;
        if (!pendingGhosts.empty() && pendingGhostsOverlap(targets)) return false;
        if (!passMemoCurrent(*context.recorder, *draw.state)) return RecordPlans::TargetsClear(*table, targets, {});
        auto& own = tapeOwnScratch;
        own.clear();
        for (const auto& record : recordTargetMemo.targetRecords) own.push_back(record.get());
        return tapePass.TargetsClearFor(*table, targets, own);
    }

    static void passFactsOf(const Graphics::State& state, std::span<const std::shared_ptr<Images::Surface>> targetRecords, const std::shared_ptr<Images::DepthRecord>& depthRecord, RecordPlans::PassFacts& out) {
        out.colors.clear();
        for (std::size_t index = 0; index < state.colors.size(); ++index) {
            const auto& color = state.colors[index];
            const auto* record = index < targetRecords.size() ? targetRecords[index].get() : nullptr;
            RecordPlans::TargetFact fact;
            fact.format = static_cast<std::uint32_t>(color.format);
            fact.samples = color.samples;
            fact.viewClass = record != nullptr ? record->key.format | (record->key.dimension << 16u) | (color.layers > 1u ? 1u << 24u : 0u) | (color.volume ? 1u << 25u : 0u) : ~std::uint32_t{0};
            fact.metadata = color.dccAddress != 0u || color.cmaskAddress != 0u || color.fmaskAddress != 0u;
            out.colors.push_back(fact);
        }
        out.hasDepth = state.depth.has_value();
        out.depth = {};
        if (state.depth) {
            out.depth.format = static_cast<std::uint32_t>(state.depth->format);
            out.depth.samples = state.depth->samples;
            out.depth.viewClass = (state.depth->stencilAddress != 0u ? 1u : 0u) | (state.depth->htileStencil ? 2u : 0u) | (state.depth->lastSlice != state.depth->firstSlice ? 4u : 0u) | (depthRecord != nullptr ? 8u : 0u);
            out.depth.metadata = state.depth->htileAddress != 0u;
        }
        out.shape = (static_cast<std::uint64_t>(state.colors.size()) << 8u) | (state.depth ? 1u : 0u);
        for (const auto& color : state.colors) out.shape = out.shape * 0x100000001b3ull ^ (static_cast<std::uint64_t>(color.exportIndex) | (static_cast<std::uint64_t>(color.slot) << 8u));
    }

    void drawStorageRanges(const Resolve::ResolvedDraw& draw, std::vector<std::pair<std::uint64_t, std::uint64_t>>& out) const {
        out.clear();
        constexpr auto storageWrite = Heap::RequestFlag::Storage | Heap::RequestFlag::Written;
        for (const auto& stage : draw.stages) {
            for (const auto& deferred : stage.deferredImages) {
                if ((deferred.request.flags & storageWrite) != storageWrite) continue;
                try {
                    const auto resource = Graphics::DecodeTextureResource(deferred.request.words);
                    out.emplace_back(resource.baseAddress, resource.baseAddress + Graphics::SurfaceGuestBytes(resource));
                } catch (const std::exception&) {
                }
            }
        }
    }

    static std::uint64_t drawValueOf(const Pm4::DrawParameters& parameters) {
        if (parameters.indirect.has_value()) return RecordPlans::DrawValue(parameters.indexed, true, parameters.indexSize, parameters.indirect->count, parameters.indirect->stride, 0u, 0u);
        return RecordPlans::DrawValue(parameters.indexed, false, parameters.indexSize, parameters.indexCount, parameters.instanceCount, parameters.firstVertex, parameters.firstInstance);
    }

    static RecordPlans::IndirectRules indirectRulesOf(const Pm4::DrawParameters& parameters, RecordPlans::Indirect indirect, bool checked) {
        RecordPlans::IndirectRules rules;
        rules.indirect = indirect;
        if (!parameters.indirect.has_value()) return rules;
        using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
        const auto& args = *parameters.indirect;
        rules.indexed = parameters.indexed;
        rules.checked = checked;
        rules.recordBytes = args.recordBytes;
        rules.stride = args.stride;
        rules.vertexConstant = args.vertexRule == Rule::Constant;
        rules.instanceConstant = args.instanceRule == Rule::Constant;
        return rules;
    }

    void predictDraw(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, const RecordPlans::Plan& plan) {
        auto& known = tapeKnownSpans;
        known.clear();
        RecordPlans::DrawPatch patch;
        patch.preClear = tapePreClear(context, draw) && tapeTargetsClear(context, draw);
        patch.draw = drawValueOf(parameters);
        patch.knownPredicted = true;
        std::uint32_t owners = 0;
        for (std::size_t index = 0; index < draw.stages.size(); ++index) {
            const auto& stage = draw.stages[index];
            owners += static_cast<std::uint32_t>(stage.owners.size());
            if (stage.program.variant == nullptr) continue;
            if (stage.knownBuffers.size() != stage.program.variant->info.bindings.knownBufferCount) patch.knownPredicted = false;
            for (std::size_t buffer = 0; buffer < stage.knownBuffers.size(); ++buffer) known.push_back({static_cast<std::uint32_t>(index << 16u) | static_cast<std::uint32_t>(buffer), stage.knownBuffers[buffer].address, stage.knownBuffers[buffer].bytes});
        }
        patch.known = known;
        patch.keeps = plan.fixedKeeps + owners;
        patch.records = plan.records.size();
        auto& ranges = tapeInputsScratch;
        drawStorageRanges(draw, ranges);
        keepNarrowRanges(ranges);
        std::vector<RecordPlans::NoteRange> notes;
        for (const auto& [begin, end] : ranges) notes.push_back({begin, end, 0u, nullptr});
        patch.notes = RecordPlans::NotesValue(std::move(notes));
        RecordPlans::PredictDraw(plan.decisions, patch, predictedDecisions);
        planned.predicted = true;
    }

    void tapDrawWrites(std::span<const std::pair<std::uint64_t, std::uint64_t>> writtenRanges, const std::vector<std::shared_ptr<Images::Surface>>& ownRecords) {
        if (!planned.tapping) return;
        std::vector<RecordPlans::NoteRange> notes;
        notes.reserve(writtenRanges.size());
        for (const auto& [begin, end] : writtenRanges) notes.push_back({begin, end, 0u, nullptr});
        tapDecisions.Add(RecordPlans::Field::Notes, 0u, RecordPlans::NotesValue(std::move(notes)));
        planned.records.clear();
        for (const auto& record : ownRecords) {
            if (record != nullptr) planned.records.push_back({record, record->generation});
        }
        tapDecisions.Add(RecordPlans::Field::Records, 0u, planned.records.size());
    }

    void endTape(const Resolve::ResolvedDraw& work, bool recorded) {
        const auto kind = planned.dispatch ? RecordPlans::Kind::Dispatch : RecordPlans::Kind::Draw;
        const auto indirect = planned.dispatch ? RecordPlans::Indirect::None : planned.indirect.indirect;
        if (planned.tape && recorded && planned.tapeMiss == RecordPlans::Miss::None) {
            const auto hit = planned.partial ? RecordPlans::Hit::Partial : RecordPlans::Hit::Full;
            RecordPlans::NoteHit(kind, hit);
            if (indirect != RecordPlans::Indirect::None) RecordPlans::NoteIndirect(indirect, hit);
            return;
        }
        if (planned.tape) flushRunNotes(RecordPlans::Flush::Fallback);
        auto miss = planned.tapeMiss != RecordPlans::Miss::None ? planned.tapeMiss : planned.miss;
        if (miss == RecordPlans::Miss::None) miss = RecordPlans::Miss::Ineligible;
        RecordPlans::NoteHit(kind, RecordPlans::Hit::Miss, miss);
        if (indirect != RecordPlans::Indirect::None) RecordPlans::NoteIndirect(indirect, RecordPlans::Hit::Miss, miss);
        static_cast<void>(work);
    }

    void decidePlanned(const Resolve::ResolvedDraw& work, bool dispatch) {
        planned = {};
        plannedCapture.Clear();
        RecordPlans::Note(RecordPlans::Count::Operations);
        const auto& facts = work.operation.structure;
        planned.active = true;
        planned.dispatch = dispatch;
        planned.work = &work;
        planned.queue = work.operation.queue;
        const auto opKey = facts.Present() ? facts.key : reinterpret_cast<std::uintptr_t>(work.lanePlan.get());
        const auto place = RecordPlans::SharedRuns().Note(planned.queue, facts.run, facts.ordinal, facts.position, opKey);
        planned.key = {reinterpret_cast<std::uintptr_t>(work.lanePlan.get()), work.operation.queue, place.prefix, facts.position};
        const auto frame = RecordPlans::Frame();
        auto& store = RecordPlans::Shared();
        if (work.lanePlan == nullptr) {
            planned.miss = RecordPlans::Miss::NoLanePlan;
            return;
        }
        if (!facts.Present()) {
            planned.miss = RecordPlans::Miss::Ineligible;
            return;
        }
        if (store.Poisoned(planned.key, frame)) {
            planned.miss = RecordPlans::Miss::Poisoned;
            return;
        }
        planned.generations = plannedGenerations();
        auto* plan = store.Find(planned.key, frame);
        auto miss = RecordPlans::Miss::None;
        if (plan == nullptr) miss = RecordPlans::Miss::NoRecordPlan;
        else if (!place.matches) miss = RecordPlans::Miss::RunChanged;
        else if (plan->dispatch != dispatch) miss = RecordPlans::Miss::Ineligible;
        else miss = RecordPlans::Check(*plan, planned.generations);
        if (miss != RecordPlans::Miss::None) {
            planned.miss = miss;
            planned.learn = true;
            return;
        }
        planned.plan = plan;
        if (RecordPlans::VerifyFrame(frame)) {
            planned.verify = true;
            planned.miss = RecordPlans::Miss::Verify;
            return;
        }
        planned.replay = true;
    }

    void endPlanned(const Resolve::ResolvedDraw& work, bool recorded, std::uint64_t spent) {
        if (!planned.active) return;
        auto& runs = RecordPlans::SharedRuns();
        const auto frame = RecordPlans::Frame();
        if (RecordPlans::TapeEnabled()) endTape(work, recorded);
        if (recorded && planned.replay) {
            RecordPlans::Note(RecordPlans::Count::Replayed);
            runs.Outcome(planned.queue, RecordPlans::Miss::None);
            StageCosts::Note(StageCosts::Stage::RecordReplay, spent, 1u);
            if (planned.emitted && planned.emitting) {
                RecordPlans::NoteEmit(planned.dispatch ? RecordPlans::Kind::Dispatch : RecordPlans::Kind::Draw);
                StageCosts::Note(StageCosts::Stage::RecordEmit, spent, 1u);
            } else if (planned.relearnList && planned.listing && planned.plan != nullptr && !emitList.Empty()) {
                planned.plan->list = std::move(emitList);
                emitList.Clear();
                planned.plan->emitShape = planned.emitShape;
                mergeKnownPaths(*planned.plan);
            }
            planned = {};
            return;
        }
        auto miss = planned.miss == RecordPlans::Miss::None ? RecordPlans::Miss::Ineligible : planned.miss;
        if (recorded && planned.verify && planned.plan != nullptr) {
            RecordPlans::Note(RecordPlans::Count::VerifyCompared);
            const auto* differs = RecordPlans::Difference(planned.plan->commands, plannedCapture.commands);
            const bool checked = differs != nullptr && !planned.dispatch && (std::string_view(differs) == "vertex input" || std::string_view(differs) == "pipeline");
            if (differs == nullptr && planned.predicted) differs = RecordPlans::Compare(predictedDecisions, tapDecisions);
            if (differs == nullptr && RecordPlans::EmitEnabled()) {
                if (const auto* emitted = verifyEmit(); emitted != nullptr) {
                    thread_local std::string named;
                    named = std::string("record emit: ") + emitted;
                    differs = named.c_str();
                }
            }
            if (checked) {
                miss = std::string_view(differs) == "pipeline" ? RecordPlans::Miss::Pipeline : RecordPlans::Miss::Vertex;
                planned.learn = true;
            } else if (differs != nullptr) {
                RecordPlans::Note(RecordPlans::Count::VerifyMismatches);
                RecordPlans::Shared().Poison(planned.key, frame);
                const auto code = work.stages.empty() ? 0u : (planned.dispatch ? work.stages.front().program.codeAddress : work.stages.back().program.codeAddress);
                Downgrades::Note(code, Downgrades::Kind::RecordReplayMismatch, planned.dispatch ? 1u : 0u, differs);
                planned.learn = false;
            }
        }
        RecordPlans::NoteMiss(miss);
        runs.Outcome(planned.queue, miss);
        if (recorded && planned.learn) learnPlanned(work, frame);
        planned = {};
    }

    void emitFallback(RecordPlans::EmitMiss miss) {
        if (!planned.emitting) return;
        planned.emitting = false;
        planned.relearnList = true;
        RecordPlans::NoteEmitMiss(miss);
    }

    void emitDerived(RecordPlans::Piece piece) const {
        if (planned.emitting) RecordPlans::NoteDerived(piece);
    }

    void beginEmit() {
        planned.listing = RecordPlans::EmitEnabled() && (planned.tape || planned.tapping);
        planned.emitting = false;
        emitList.Clear();
        emitRingNormals.fill(0u);
        emitDryNormals.fill(0u);
        emitBatch.fill(0u);
        emitPatch.fill(0u);
        if (!RecordPlans::EmitEnabled() || !planned.tape || !planned.replay || planned.plan == nullptr) return;
        planned.emitting = true;
        RecordPlans::EmitState state;
        state.listLearned = !planned.plan->list.Empty();
        state.objectsLive = planned.dispatch ? planned.plan->pipeline != nullptr : !planned.plan->drawPipeline.expired();
        const auto miss = RecordPlans::CheckEmit(state);
        if (miss != RecordPlans::EmitMiss::None) emitFallback(miss);
    }

    static std::uint8_t staticSetFlags(const Resolve::ResolvedDraw& draw, std::uint32_t set) {
        std::uint8_t flags = 0;
        for (const auto& binding : draw.layout.bindings) {
            if (binding.set != set) continue;
            if (binding.source == Bindings::Source::PageTable) flags |= RecordPlans::SetPageTable;
            else if (binding.source == Bindings::Source::Fault) flags |= RecordPlans::SetFault;
            else if (binding.source == Bindings::Source::TableMap) flags |= RecordPlans::SetTableMap;
        }
        return flags;
    }

    VkBuffer staticSetTableMapHandle(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed) {
        VkBuffer found = VK_NULL_HANDLE;
        for (const auto& binding : work.layout.bindings) {
            if (binding.set != set || binding.source != Bindings::Source::TableMap) continue;
            if (found != VK_NULL_HANDLE || binding.stage >= stages.size()) return VK_NULL_HANDLE;
            const auto& mirror = stageTableMap(binding.stage, stages[binding.stage]);
            if (mirror == nullptr) return VK_NULL_HANDLE;
            found = mapBuffer(context, *mirror, serial, completed);
        }
        return found;
    }

    RecordPlans::LearnedSet staticSetNow(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint8_t flags, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle) {
        RecordPlans::LearnedSet now;
        now.flags = flags;
        now.ring = ring != nullptr ? handleBits(ring->Handle()) : 0u;
        now.epoch = ResidencyService::Get().Detaches();
        if ((flags & RecordPlans::SetPageTable) != 0u) {
            if (pageTableHandle == VK_NULL_HANDLE) pageTableHandle = mirrorTableHandle();
            now.pageTable = handleBits(pageTableHandle);
        }
        if ((flags & RecordPlans::SetFault) != 0u) now.fault = handleBits(faultFor(context, serial, completed));
        if ((flags & RecordPlans::SetTableMap) != 0u) {
            const auto buf = staticSetTableMapHandle(context, work, stages, set, serial, completed);
            now.tableMapBuffer = handleBits(buf);
            now.tableMapEpoch = mapRetireEpoch;
        }
        return now;
    }

    bool emitStaticSet(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, VkDescriptorSet& out) {
        if (!planned.emitting || planned.plan == nullptr || set >= planned.plan->learnedSets.size()) return false;
        const auto& learned = planned.plan->learnedSets[set];
        if (learned.set == 0u || (learned.flags & RecordPlans::SetTableMap) != 0u) return false;
        if (!RecordPlans::LearnedSetCurrent(learned, staticSetNow(context, work, stages, set, learned.flags, serial, completed, pageTableHandle))) return false;
        out = handleFrom<VkDescriptorSet>(learned.set);
        return true;
    }

    void rememberStaticSet(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, VkDescriptorSet value, bool isStatic) {
        if (planned.plan == nullptr || !planned.tape || set >= planned.plan->learnedSets.size()) return;
        auto& learned = planned.plan->learnedSets[set];
        const auto flags = staticSetFlags(work, set);
        if (!isStatic || value == VK_NULL_HANDLE || (flags & RecordPlans::SetTableMap) != 0u) {
            if (learned.set != 0u) emitFallback(RecordPlans::EmitMiss::StaticSet);
            learned = {};
            return;
        }
        learned = staticSetNow(context, work, stages, set, flags, serial, completed, pageTableHandle);
        learned.set = handleBits(value);
    }

    enum class KnownEmit : std::uint8_t { Replayed, Derive, Failed };

    template <typename TPut>
    KnownEmit replayKnownBuffers(const Context& context, const Resolve::ResolvedStage& stage, std::uint64_t serial, std::uint64_t completed, TPut&& put, std::uint64_t& replayedMask) {
        replayedMask = 0u;
        if (stage.program.variant == nullptr) return KnownEmit::Replayed;
        const auto& layout = stage.program.variant->info.bindings;
        if (planned.plan == nullptr || stage.knownBuffers.size() != layout.knownBufferCount) return KnownEmit::Failed;
        const auto base = tapStage(stage);
        std::array<RecordPlans::KnownPath, 32> learnedPaths{};
        bool anyDerived = false;
        for (std::uint32_t index = 0; index < layout.knownBufferCount; ++index) {
            const auto path = RecordPlans::LearnedKnownPath(*planned.plan, base | index);
            if (!path.has_value()) return KnownEmit::Failed;
            if (index < learnedPaths.size()) learnedPaths[index] = *path;
        }
        auto& core = MemoryCore::Get();
        auto& pages = core.Pages();
        const bool anyStream = streamServes() && pages.AnyStream();
        const auto zero = ringAddress != 0u ? ringAddress + RingBytes : 0u;
        const auto currentRemovals = ResidencyService::Get().Removals();
        const auto currentFrame = ResidencyService::Get().Frame();
        const auto currentGpuWrittenEpoch = pages.GpuWrittenEpoch();
        const auto currentAllocGen = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        static const bool notesEveryWrite = std::getenv("APS5_RECODE_KNOWN_WRITE_NOTE_EVERY") != nullptr;
        const auto markReplayed = [&](std::uint32_t index) {
            if (index < 64u) replayedMask |= std::uint64_t{1} << index;
        };
        for (std::uint32_t index = 0; index < layout.knownBufferCount; ++index) {
            const auto path = index < learnedPaths.size() ? learnedPaths[index] : *RecordPlans::LearnedKnownPath(*planned.plan, base | index);
            if (path != RecordPlans::KnownPath::Zero && path != RecordPlans::KnownPath::Copied && path != RecordPlans::KnownPath::Stream && path != RecordPlans::KnownPath::Mapped && path != RecordPlans::KnownPath::Owned && path != RecordPlans::KnownPath::WriteMirror) return KnownEmit::Derive;
            const auto& span = stage.knownBuffers[index];
            const auto dword = layout.KnownBufferDword() + index * ShaderRecompiler::KnownBufferDwords;
            if (path == RecordPlans::KnownPath::WriteMirror) {
                if (notesEveryWrite || !span.written || span.address == 0u || span.bytes == 0u || span.bytes > KnownBufferLimitBytes || !mirrorPart("writes")) return KnownEmit::Derive;
                const auto& spanEntry = mirrorSpanCache[static_cast<std::size_t>(((span.address * 11400714819323198485ull) ^ (span.bytes * 14029467366897019727ull)) >> 52u) & (mirrorSpanCache.size() - 1u)];
                if (spanEntry.mapped == 0u || spanEntry.address != span.address || spanEntry.bytes != span.bytes || spanEntry.removals != currentRemovals) return KnownEmit::Derive;
                const auto& writeEntry = notedWriteCache[static_cast<std::size_t>(((span.address * 11400714819323198485ull) ^ (span.bytes * 14029467366897019727ull)) >> 51u) & (notedWriteCache.size() - 1u)];
                if (writeEntry.address != span.address || writeEntry.bytes != span.bytes) return KnownEmit::Derive;
                const bool stillGpuOnly = writeEntry.gpuOnly && writeEntry.allocGen == currentAllocGen;
                const bool stillOwned = !writeEntry.gpuOnly && writeEntry.serial == serial && pages.GpuOwnedQuiet(span.address, span.bytes);
                if (!stillGpuOnly && !stillOwned) return KnownEmit::Derive;
                totals.knownWriteNotesSkipped++;
                totals.mirrorWriteBytes += span.bytes;
                totals.knownWritten++;
                put(dword, static_cast<std::uint32_t>(spanEntry.mapped));
                put(dword + 1u, static_cast<std::uint32_t>(spanEntry.mapped >> 32u));
                put(dword + 2u, static_cast<std::uint32_t>(std::min<std::uint64_t>(span.bytes, 0xffffffffu)));
                continue;
            }
            if (path == RecordPlans::KnownPath::Mapped) {
                if (span.address == 0u || span.bytes <= KnownCopyLimitBytes || span.written) return KnownEmit::Derive;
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
                continue;
            }
            if (path == RecordPlans::KnownPath::Owned) {
                if (span.address == 0u || span.bytes == 0u || span.written || span.bytes > KnownBufferLimitBytes) return KnownEmit::Derive;
                auto& ownedEntry = ownedKnownCache[static_cast<std::size_t>(((span.address * 11400714819323198485ull) ^ (span.bytes * 14029467366897019727ull)) >> 51u) & (ownedKnownCache.size() - 1u)];
                if (ownedEntry.mapped == 0u || ownedEntry.address != span.address || ownedEntry.bytes != span.bytes || ownedEntry.removals != currentRemovals || ownedEntry.frame != currentFrame) return KnownEmit::Derive;
                if (span.bytes <= KnownCopyLimitBytes && !pages.QuietIn(span.address, span.bytes)) return KnownEmit::Derive;
                if (ownedEntry.gpuWrittenEpoch != currentGpuWrittenEpoch) {
                    if (pages.GpuWrittenIn(span.address, std::max(span.bytes, KnownReadableBytes))) return KnownEmit::Derive;
                    ownedEntry.gpuWrittenEpoch = currentGpuWrittenEpoch;
                }
                put(dword, static_cast<std::uint32_t>(ownedEntry.mapped));
                put(dword + 1u, static_cast<std::uint32_t>(ownedEntry.mapped >> 32u));
                put(dword + 2u, static_cast<std::uint32_t>(std::min<std::uint64_t>(span.bytes, 0xffffffffu)));
                continue;
            }
            RecordPlans::KnownNow now;
            now.address = span.address;
            now.bytes = span.bytes;
            now.written = span.written;
            now.copyLimit = KnownCopyLimitBytes;
            now.streamLimit = StreamMemory::CopyLimitBytes;
            if (span.address != 0u && span.bytes != 0u && !span.written) {
                now.stream = anyStream && pages.StreamIn(span.address, span.bytes);
                now.noGpuOwned = pages.NoGpuOwnedIn(span.address, span.bytes);
                now.gpuPending = gpuPending(span.address, span.bytes);
            }
            const auto replay = RecordPlans::ReplayKnown(path, now);
            std::uint64_t device = 0;
            std::uint64_t bytes = 0;
            if (replay == RecordPlans::KnownReplay::Zero) {
                device = zero;
            } else if (replay == RecordPlans::KnownReplay::Stream && ringAddress != 0u) {
                const auto copied = servedStream(span.address, span.bytes, serial, completed);
                if (!copied.has_value()) return KnownEmit::Failed;
                device = ringAddress + *copied;
                bytes = span.bytes;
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
        }
        static_cast<void>(anyDerived);
        static_cast<void>(markReplayed);
        return KnownEmit::Replayed;
    }

    template <typename TPut>
    void serveOrReplayKnown(const Context& context, const Resolve::ResolvedStage& stage, std::uint64_t serial, std::uint64_t completed, TPut&& put) {
        std::uint64_t replayedMask = 0u;
        if (planned.emitting) {
            const auto replayed = replayKnownBuffers(context, stage, serial, completed, put, replayedMask);
            if (replayed == KnownEmit::Replayed) return;
            if (replayed == KnownEmit::Derive) emitDerived(RecordPlans::Piece::Known);
            else emitFallback(RecordPlans::EmitMiss::KnownPath);
        }
        serveKnownBuffers(context, stage, serial, completed, put, 0u);
    }

    static std::optional<std::uint64_t> learnedDecision(const RecordPlans::Plan& plan, RecordPlans::Field field, std::uint32_t index) {
        for (const auto& item : plan.decisions.items) {
            if (item.field == field && item.index == index) return item.value;
        }
        return std::nullopt;
    }

    bool replaysInput(const Context& context, RecordPlans::Field field, std::uint32_t index, std::uint64_t address, std::uint64_t bytes, std::uint64_t submission, InputSource& outSource, std::optional<DrawInput>& outInput) {
        if (!planned.emitting || planned.plan == nullptr) return false;
        const auto learned = learnedDecision(*planned.plan, field, index);
        if (!learned.has_value()) {
            emitFallback(RecordPlans::EmitMiss::InputClass);
            return false;
        }
        if (*learned == static_cast<std::uint64_t>(InputSource::Mirrored)) {
            InputSource resolved = InputSource::Refused;
            auto candidate = drawInput(context, address, bytes, resolved, submission);
            if (candidate && resolved == InputSource::Mirrored) {
                outSource = InputSource::Mirrored;
                outInput = std::move(candidate);
                return true;
            }
            emitFallback(RecordPlans::EmitMiss::InputClass);
            return false;
        }
        if (*learned != static_cast<std::uint64_t>(InputSource::Written)) {
            emitDerived(RecordPlans::Piece::Input);
            return false;
        }
        auto& pages = MemoryCore::Get().Pages();
        RecordPlans::InputNow now;
        now.bytes = bytes;
        now.copyLimit = copiesInputs() ? writtenCopyLimit() : 0u;
        if (bytes != 0u && now.copyLimit != 0u) {
            now.stream = streamServes() && pages.StreamIn(address, bytes);
            now.noGpuOwned = pages.NoGpuOwnedIn(address, bytes);
            now.gpuPending = gpuPending(address, bytes);
            now.gpuWritten = !now.stream && pages.GpuWrittenIn(address, bytes);
        }
        if (RecordPlans::ReplaysInput(*learned, static_cast<std::uint64_t>(InputSource::Written), now)) {
            outSource = InputSource::Written;
            outInput = DrawInput{};
            return true;
        }
        emitFallback(RecordPlans::EmitMiss::InputClass);
        return false;
    }

    static RecordPlans::Operand fixedOperand(std::uint64_t value) {
        return {RecordPlans::Source::Plan, 0u, value};
    }

    static RecordPlans::Operand batchOperand(std::uint16_t slot, std::uint64_t value) {
        return {RecordPlans::Source::Batch, slot, value};
    }

    static RecordPlans::Operand patchOperand(std::uint16_t slot, std::uint64_t value) {
        return {RecordPlans::Source::Patched, slot, value};
    }

    void listCommand(RecordPlans::Op op, std::span<const RecordPlans::Operand> operands) {
        if (planned.listing && !emitList.Add(op, operands)) planned.listing = false;
    }

    template <typename TIssue>
    bool issueCommand(TIssue& issue, RecordPlans::Op op, std::span<const RecordPlans::Operand> operands, std::span<const std::byte> bytes = {}) {
        if (operands.size() > emitValues.size()) return false;
        if (planned.listing && !emitList.Add(op, operands)) planned.listing = false;
        for (std::size_t index = 0; index < operands.size(); ++index) emitValues[index] = operands[index].value;
        return issue(RecordPlans::Issued{op, std::span<const std::uint64_t>(emitValues.data(), operands.size()), bytes});
    }

    void setsOperands(VkPipelineBindPoint point, VkPipelineLayout layout, std::uint32_t first, std::uint16_t batchSlot, VkDescriptorSet set, std::span<const std::uint32_t> offsets, std::uint16_t patchSlot) {
        emitOperands.clear();
        emitOperands.push_back(fixedOperand(static_cast<std::uint64_t>(point)));
        emitOperands.push_back(fixedOperand(handleBits(layout)));
        emitOperands.push_back(fixedOperand(first));
        emitOperands.push_back(batchOperand(batchSlot, handleBits(set)));
        emitOperands.push_back(fixedOperand(offsets.size()));
        for (std::size_t index = 0; index < offsets.size(); ++index) emitOperands.push_back(patchOperand(static_cast<std::uint16_t>(patchSlot + index), offsets[index]));
        emitBatch[batchSlot] = handleBits(set);
        for (std::size_t index = 0; index < offsets.size(); ++index) emitPatch[patchSlot + index] = offsets[index];
    }

    bool bindSets(PFN_vkCmdBindDescriptorSets bind, VkCommandBuffer commands, std::uint64_t serial, bool passOpen, std::span<const std::uint64_t> values) {
        if (values.size() < 5u || values.size() != 5u + values[4] || values[4] > 16u) return false;
        const auto point = static_cast<VkPipelineBindPoint>(values[0]);
        const auto layout = handleFrom<VkPipelineLayout>(values[1]);
        const auto first = static_cast<std::uint32_t>(values[2]);
        const auto set = handleFrom<VkDescriptorSet>(values[3]);
        const auto count = static_cast<std::uint32_t>(values[4]);
        if (point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
            if (!passOpen || commands != lastGraphicsHeapCmd || serial != lastGraphicsHeapSerial || layout != lastGraphicsHeapLayout) {
                lastGraphicsHeapCmd = commands;
                lastGraphicsHeapSerial = serial;
                lastGraphicsHeapLayout = VK_NULL_HANDLE;
                lastGraphicsHeapSet = VK_NULL_HANDLE;
            }
            if (first == ShaderRecompiler::RuntimeAbi::DirectHeapSet && count == 0u) {
                if (passOpen && layout == lastGraphicsHeapLayout && set == lastGraphicsHeapSet) return true;
                lastGraphicsHeapLayout = layout;
                lastGraphicsHeapSet = set;
            }
        }
        std::array<std::uint32_t, 16> offsets{};
        for (std::uint32_t index = 0; index < count; ++index) offsets[index] = static_cast<std::uint32_t>(values[5u + index]);
        bind(commands, point, layout, first, 1, &set, count, count != 0u ? offsets.data() : nullptr);
        return true;
    }

    std::uint64_t normalBlock(const Resolve::ResolvedStage& stage, std::size_t stageIndex, std::uint32_t binding, bool dry) {
        auto& block = emitScratch;
        block.assign(writeSetBytes.size(), std::byte{0});
        if (dry) {
            const auto words = wordsOf(stageWords(stageIndex, stage), stage.program, binding);
            std::memcpy(block.data(), words.data(), std::min<std::size_t>(words.size_bytes(), block.size()));
        } else {
            std::memcpy(block.data(), writeSetBytes.data(), block.size());
        }
        if (shaderDataBinding(stage, binding) && stage.program.variant != nullptr) {
            const auto& layout = stage.program.variant->info.bindings;
            if (stage.knownBuffers.size() != layout.knownBufferCount) return 0u;
            std::array<RecordPlans::KnownWord, 1> known{};
            for (std::uint32_t index = 0; index < layout.knownBufferCount; ++index) {
                const auto& span = stage.knownBuffers[index];
                known[0] = {layout.KnownBufferDword() + index * ShaderRecompiler::KnownBufferDwords, RecordPlans::SpanValue(span.address, span.bytes), span.bytes};
                RecordPlans::PatchKnownWords(block, known);
            }
        }
        return RecordPlans::BytesValue(block);
    }

    void noteEmitBlock(std::span<const Resolve::ResolvedStage> stages, const Bindings::Binding& binding, std::uint32_t slot) {
        if (!planned.verify || !planned.listing || slot >= emitRingNormals.size() || binding.stage >= stages.size()) return;
        emitRingNormals[slot] = normalBlock(stages[binding.stage], binding.stage, binding.index, false);
        emitDryNormals[slot] = normalBlock(stages[binding.stage], binding.stage, binding.index, true);
    }

    const char* verifyEmit() {
        if (planned.plan == nullptr || planned.plan->list.Empty() || emitList.Empty() || !planned.listing) return nullptr;
        if (planned.plan->emitShape != planned.emitShape) return "command list shape";
        emitDry = emitPatch;
        emitVerifyPatch = emitPatch;
        for (std::size_t index = 0; index < emitRingNormals.size(); ++index) {
            emitDry[PatchDynamic + index] = emitDryNormals[index];
            emitVerifyPatch[PatchDynamic + index] = emitRingNormals[index];
        }
        emitExpected.Clear();
        emitActual.Clear();
        const auto expected = RecordPlans::EmitList(planned.plan->list, {emitBatch, emitDry, {}}, emitExpected);
        const auto actual = RecordPlans::EmitList(emitList, {emitBatch, emitVerifyPatch, {}}, emitActual);
        if (expected != RecordPlans::EmitStop::None || actual != RecordPlans::EmitStop::None) return "command list slots";
        return RecordPlans::DifferenceIn(emitExpected, emitActual);
    }

    void mergeKnownPaths(RecordPlans::Plan& plan) const {
        for (const auto& [index, path] : planned.knownPaths) {
            const auto found = std::ranges::find_if(plan.knownPaths, [&](const auto& entry) { return entry.first == index; });
            if (found != plan.knownPaths.end()) found->second = path;
            else plan.knownPaths.emplace_back(index, path);
        }
    }

    void learnPlanned(const Resolve::ResolvedDraw& work, std::uint64_t frame) {
        const bool complete = planned.dispatch ? planned.pipeline != nullptr : planned.pipelineHash != 0u && !planned.drawPipeline.expired() && planned.vertexInput != nullptr && planned.masked != nullptr;
        if (!complete || work.lanePlan == nullptr) return;
        RecordPlans::Plan plan;
        plan.key = planned.key;
        plan.lanePlan = work.lanePlan;
        plan.dispatch = planned.dispatch;
        plan.commands = std::move(plannedCapture.commands);
        plannedCapture.Clear();
        plan.generations = planned.generations;
        plan.pipeline = std::move(planned.pipeline);
        plan.drawPipeline = planned.drawPipeline;
        plan.vertexInput = std::move(planned.vertexInput);
        plan.vertexAlignments = planned.vertexAlignments;
        plan.vertexAlignmentCount = planned.vertexAlignmentCount;
        plan.vertexAlignmentsValid = planned.vertexAlignmentsValid;
        plan.vertexZeroNullMask = planned.vertexZeroNullMask;
        plan.vertexFormatKey = planned.vertexFormatKey;
        plan.pipelineHash = planned.pipelineHash;
        plan.mainLayout = planned.mainLayout;
        plan.fragmentLayout = planned.fragmentLayout;
        plan.vertexHash = planned.vertexHash;
        plan.masked = std::move(planned.masked);
        plan.indirect = planned.indirect;
        if (planned.listing && !emitList.Empty()) {
            plan.list = std::move(emitList);
            emitList.Clear();
            plan.emitShape = planned.emitShape;
            plan.knownPaths = planned.knownPaths;
        }
        if (planned.tapping) {
            plan.taped = true;
            plan.stamp = tapeStamp();
            plan.records = std::move(planned.records);
            plan.decisions = tapDecisions;
            plan.fixedKeeps = planned.keeps >= planned.owners ? planned.keeps - planned.owners : 0u;
            if (!planned.dispatch) {
                if (planned.facts == nullptr) return;
                plan.targets = *planned.facts;
                plan.targetsValue = planned.factsValue;
                plan.keyShape = planned.keyShape;
                plan.passInputs = planned.passInputs;
                plan.pass = planned.pass;
            }
        }
        static_cast<void>(RecordPlans::Shared().Learn(std::move(plan), frame));
    }

    std::uint64_t copyKnownBuffer(const Context& context, std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed, int quietHint = -1, bool* outGpuWritten = nullptr, int pendingHint = -1, bool knownNotOwned = false) {
        if (runNotes.Pending() && runNotes.Touches(address, bytes)) flushRunNotes(RecordPlans::Flush::Reader);
        if (ringAddress == 0u || bytes > KnownCopyLimitBytes) return 0u;
        static const bool serveTimers = std::getenv("APS5_RECODE_SERVE_TIMERS") != nullptr;
        const auto copyStart = serveTimers ? TickClock::now() : TickClock::time_point{};
        struct CopyTimer {
            std::uint64_t& out;
            TickClock::time_point start;
            bool active;
            ~CopyTimer() { if (active) out += elapsed(start); }
        } copyTimer{totals.knownSplit[2], copyStart, serveTimers};
        static const bool overlays = std::getenv("APS5_RECODE_KNOWN_PENDING_OVERLAY") != nullptr || knownPendingFromGuest();
        const bool pending = pendingHint >= 0 ? (pendingHint != 0) : gpuPending(address, bytes);
        const std::size_t cacheSlot = static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 51u) & (copiedKnownCache.size() - 1u);
        const auto& events = Events::Shared();
        const auto currentShared = events.Serial();
        const bool isQuiet = !pending && (quietHint >= 0 ? (quietHint != 0) : MemoryCore::Get().Pages().QuietIn(address, bytes));
        if (!pending && isQuiet) {
            auto& cached = copiedKnownCache[cacheSlot];
            if (cached.serial == serial && cached.address == address && cached.bytes == bytes && cached.deviceAddress != 0u &&
                (cached.sharedStamp == currentShared || (cached.sharedStamp != 0u && !events.ChangedSince(address, bytes, cached.sharedStamp)))) {
                cached.sharedStamp = currentShared;
                if (cached.hasDigest) noteTapCopy(cached.deviceAddress, bytes, {cached.digestLo, cached.digestHi});
                return cached.deviceAddress;
            }
        }
        std::pair<std::uint64_t, std::uint64_t> dirtyDigest{};
        bool hasDirtyDigest = false;
        bool checkedReadable = false;
        bool checkedNotOwned = knownNotOwned;
        if (!pending && !isQuiet && knownCopyMemoEnabled() && bytes <= 4096u) {
            auto& cached = copiedKnownCache[cacheSlot];
            if (cached.serial == serial && cached.address == address && cached.bytes == bytes && cached.deviceAddress != 0u && cached.hasDigest &&
                rangeReadableCached(address, bytes) && (checkedReadable = true) && (checkedNotOwned || (MemoryCore::Get().Pages().NoGpuOwnedIn(address, bytes) && (checkedNotOwned = true)))) {
                dirtyDigest = digestKnownBytes(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes));
                hasDirtyDigest = true;
                if (dirtyDigest.first == cached.digestLo && dirtyDigest.second == cached.digestHi) {
                    noteTapCopy(cached.deviceAddress, bytes, dirtyDigest);
                    return cached.deviceAddress;
                }
            }
        }
        const bool fromGuest = pending && knownPendingFromGuest();
        if (!fromGuest && refusesGpuWrittenCopies() && MemoryCore::Get().Pages().GpuWrittenIn(address, bytes)) {
            if (outGpuWritten != nullptr) *outGpuWritten = true;
            totals.knownGpuWritten++;
            return 0u;
        }
        if (pending && (!overlays || context.recorder == nullptr || ring == nullptr)) {
            totals.knownGpuWritten++;
            return 0u;
        }
        const auto offset = pending ? ringCopyOverPending(address, bytes, serial, completed) : ringCopy(address, bytes, serial, completed, true, isQuiet || checkedNotOwned, checkedReadable);
        if (!offset.has_value()) {
            if (fromGuest) totals.knownPendingCopyRefused++;
            return 0u;
        }
        if (pending && knownPendingFromGuest()) {
            totals.knownPendingFromGuest++;
        } else if (pending) {
            if (!overlayPendingWrites(context, address, bytes, *offset)) {
                totals.knownGpuWritten++;
                return 0u;
            }
            totals.knownPendingOverlays++;
        } else if (isQuiet) {
            copiedKnownCache[cacheSlot] = {serial, currentShared, address, bytes, ringAddress + *offset, 0u, 0u, false};
        } else if (knownCopyMemoEnabled() && bytes <= 4096u) {
            if (!hasDirtyDigest) dirtyDigest = digestKnownBytes(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes));
            hasDirtyDigest = true;
            copiedKnownCache[cacheSlot] = {serial, 0u, address, bytes, ringAddress + *offset, dirtyDigest.first, dirtyDigest.second, true};
        }
        if (planned.tapping) noteTapCopy(ringAddress + *offset, bytes, hasDirtyDigest && bytes <= RecordPlans::CopyHashBytes ? dirtyDigest : tapDigest(address, bytes));
        return ringAddress + *offset;
    }

    static bool knownPendingFromGuest() {
        static const bool fromGuest = std::getenv("APS5_RECODE_KNOWN_PENDING_FROM_GUEST") != nullptr;
        return fromGuest;
    }

    std::optional<std::uint64_t> ringCopyOverPending(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed) {
        if (!GuestArena::GuestArenaContains_nid_postfix(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes))) return std::nullopt;
        if (!GuestMemory::Accessible(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes), false)) return std::nullopt;
        if (!MemoryCore::Get().Pages().GpuOwnedIn(address, bytes).empty()) return std::nullopt;
        return ringWrite(std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(bytes)), serial, completed);
    }

    bool overlayPendingWrites(const Context& context, std::uint64_t address, std::uint64_t bytes, std::uint64_t ringOffset) {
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

    struct InputCopy {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::size_t merged = 0;
    };

    struct CopiedSpan {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        VkDeviceSize offset = 0;
    };

    struct ArgumentPatch {
        VkBuffer source = VK_NULL_HANDLE;
        VkDeviceSize sourceOffset = 0;
        VkDeviceSize ringOffset = 0;
        VkDeviceAddress sourceDevice = 0;
    };

    std::optional<DrawInput> copiedInput(std::vector<CopiedSpan>& done, std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t completed) {
        for (const auto& copy : done) {
            if (copy.address <= address && address + bytes <= copy.address + copy.bytes) return DrawInput{ring->Handle(), copy.offset + (address - copy.address)};
        }
        const auto offset = streamServes() && MemoryCore::Get().Pages().AnyStream() && MemoryCore::Get().Pages().StreamIn(address, bytes) ? streamCopy(address, bytes, serial, completed) : ringCopy(address, bytes, serial, completed);
        if (!offset.has_value()) return std::nullopt;
        done.push_back({address, bytes, *offset});
        return DrawInput{ring->Handle(), *offset};
    }

    void servePushKnownBuffers(const Context& context, const Resolve::ResolvedStage& stage, std::span<std::byte> block, std::uint64_t serial, std::uint64_t completed) {
        if (stage.program.variant == nullptr || !stage.program.variant->info.bindings.UsesPushData()) return;
        serveOrReplayKnown(context, stage, serial, completed, [&](std::uint32_t dword, std::uint32_t value) {
            const auto offset = static_cast<std::size_t>(dword) * sizeof(std::uint32_t);
            if (offset + sizeof(value) <= block.size()) std::memcpy(block.data() + offset, &value, sizeof(value));
        });
    }

    struct StaticSetEntry {
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        std::uint32_t count = 0;
        std::array<VkBuffer, 8> buffers{};
        std::uint64_t mapRetireEpoch = 0;
        bool hasTableMap = false;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };

    bool writeWordsToRing(const Context& context, std::span<const Resolve::ResolvedStage> stages, const Bindings::Binding& binding, std::uint64_t serial, std::uint64_t completed, std::uint32_t& outOffset, std::string& reason) {
        const auto& stage = stages[binding.stage];
        const auto words = wordsOf(stageWords(binding.stage, stage), stage.program, binding.index);
        const bool shaderData = shaderDataBinding(stage, binding.index) && stage.program.variant != nullptr;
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
                outOffset = ringSlot->offset;
                return true;
            }
        }
        const auto offset = ringWrite(bytes, serial, completed);
        if (!offset.has_value()) {
            reason = "ring full";
            return false;
        }
        outOffset = static_cast<std::uint32_t>(*offset);
        if (ringSlot != nullptr) {
            ringSlot->serial = serial;
            ringSlot->hash = ringHash;
            ringSlot->offset = outOffset;
            ringSlot->size = static_cast<std::uint32_t>(bytes.size());
            std::memcpy(ringSlot->data.data(), bytes.data(), bytes.size());
        }
        return true;
    }

    bool tryReuseStaticSet(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, VkDescriptorSetLayout layout, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, VkBuffer& faultHandle, VkDescriptorSet& outSet, StaticSetEntry*& outSlot, StaticSetEntry& outKey, std::array<const Bindings::Binding*, 8>* outDynamic = nullptr, std::uint32_t* outDynamicCount = nullptr) {
        outSlot = nullptr;
        if (outDynamicCount != nullptr) *outDynamicCount = 0u;
        std::uint32_t count = 0;
        std::array<VkBuffer, 8> buffers{};
        bool hasTableMap = false;
        for (const auto& binding : draw.layout.bindings) {
            if (binding.set != set) continue;
            if (count >= buffers.size()) return false;
            VkBuffer buffer = VK_NULL_HANDLE;
            switch (binding.source) {
                case Bindings::Source::Words:
                    if (!isDynamicWordsBinding(binding)) return false;
                    if (outDynamic != nullptr && outDynamicCount != nullptr && *outDynamicCount < outDynamic->size()) (*outDynamic)[(*outDynamicCount)++] = &binding;
                    buffer = ring->Handle();
                    break;
                case Bindings::Source::PageTable:
                    if (pageTableHandle == VK_NULL_HANDLE) pageTableHandle = mirrorTableHandle();
                    if (pageTableHandle == VK_NULL_HANDLE) return false;
                    buffer = pageTableHandle;
                    break;
                case Bindings::Source::Fault:
                    if (faultHandle == VK_NULL_HANDLE) faultHandle = faultFor(context, serial, completed);
                    buffer = faultHandle;
                    break;
                case Bindings::Source::TableMap: {
                    const auto& mirror = stageTableMap(binding.stage, stages[binding.stage]);
                    if (mirror == nullptr) return false;
                    buffer = mapBuffer(context, *mirror, serial, completed);
                    hasTableMap = true;
                    break;
                }
                default: return false;
            }
            buffers[count++] = buffer;
        }
        if (count == 0u) return false;
        std::uint64_t hash = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(layout));
        for (std::uint32_t index = 0; index < count; ++index) {
            hash ^= static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(buffers[index])) * 0x9e3779b97f4a7c15ull;
            hash *= 0x100000001b3ull;
        }
        auto& slot = staticSetCache[(hash ^ (hash >> 16u)) & (staticSetCache.size() - 1u)];
        if (slot.layout == layout && slot.count == count && slot.buffers == buffers && slot.set != VK_NULL_HANDLE && (!hasTableMap || slot.mapRetireEpoch == mapRetireEpoch)) {
            outSet = slot.set;
            return true;
        }
        outKey = {layout, count, buffers, hasTableMap ? mapRetireEpoch : 0u, hasTableMap, VK_NULL_HANDLE};
        outSlot = &slot;
        return false;
    }

    bool writeSet(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, VkDescriptorSet target, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, std::string& reason, bool clear = true, bool flush = true, VkBuffer* faultHandle = nullptr) {
        auto& infos = writeSetInfos;
        auto& writes = writeSetWrites;
        if (clear) {
            infos.clear();
            writes.clear();
            infos.reserve(draw.layout.bindings.size());
        }
        for (const auto& binding : draw.layout.bindings) {
            if (binding.set != set) continue;
            VkDescriptorBufferInfo info{};
            VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            switch (binding.source) {
                case Bindings::Source::Words: {
                    if (isDynamicWordsBinding(binding)) {
                        info = {ring->Handle(), 0, DynamicWordsRange};
                        type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
                    } else {
                        std::uint32_t offset = 0;
                        if (!writeWordsToRing(context, stages, binding, serial, completed, offset, reason)) return false;
                        info = {ring->Handle(), offset, writeSetBytes.size()};
                    }
                    break;
                }
                case Bindings::Source::PageTable:
                    if (pageTableHandle == VK_NULL_HANDLE) pageTableHandle = mirrorTableHandle();
                    if (pageTableHandle == VK_NULL_HANDLE) {
                        reason = "no GPU page table";
                        return false;
                    }
                    info = {pageTableHandle, 0, VK_WHOLE_SIZE};
                    break;
                case Bindings::Source::Fault: {
                    const auto faultBuffer = (faultHandle != nullptr && *faultHandle != VK_NULL_HANDLE) ? *faultHandle : faultFor(context, serial, completed);
                    if (faultHandle != nullptr && *faultHandle == VK_NULL_HANDLE) *faultHandle = faultBuffer;
                    info = {faultBuffer, 0, VK_WHOLE_SIZE};
                    break;
                }
                case Bindings::Source::TableMap: {
                    const auto& mirror = stageTableMap(binding.stage, stages[binding.stage]);
                    if (mirror == nullptr) {
                        reason = "table map without a mirror";
                        return false;
                    }
                    info = {mapBuffer(context, *mirror, serial, completed), 0, VK_WHOLE_SIZE};
                    break;
                }
                case Bindings::Source::Gds: {
                    const auto gds = Pm4::GdsAddress();
                    MemoryCore::Get().Protection().NeverArm(gds, Pm4::GdsBytes);
                    static_cast<void>(MemoryCore::Get().OpenCleanForImport(gds, Pm4::GdsBytes));
                    const auto* import = Graphics::HostImportFor(context, gds, Pm4::GdsBytes);
                    if (import == nullptr) {
                        reason = "GDS not imported";
                        return false;
                    }
                    info = {import->buffer, Graphics::HostImportOffset(*import, gds), Pm4::GdsBytes};
                    const std::array written{std::pair{gds, gds + Pm4::GdsBytes}};
                    Events::NoteRanges(written, 0, "descriptor-set writes");
                    if (context.recorder != nullptr) context.recorder->NotePendingWrite(gds, Pm4::GdsBytes);
                    totals.gdsBindings++;
                    break;
                }
                default: reason = "guest buffer binding"; return false;
            }
            infos.push_back(info);
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = target;
            write.dstBinding = binding.binding;
            write.descriptorCount = 1;
            write.descriptorType = type;
            write.pBufferInfo = &infos.back();
            writes.push_back(write);
        }
        if (flush && !writes.empty()) {
            const auto updateFn = updateDescriptorSetsFn != nullptr ? updateDescriptorSetsFn : context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets");
            updateFn(context.device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0u, nullptr);
        }
        return true;
    }

    struct WorkgroupMemoryBuffer {
        VkDevice device = VK_NULL_HANDLE;
        PFN_vkDestroyDescriptorPool destroyPool = nullptr;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        std::unique_ptr<Graphics::DeviceBuffer> buffer;
        ~WorkgroupMemoryBuffer() {
            if (pool != VK_NULL_HANDLE && destroyPool != nullptr) destroyPool(device, pool, nullptr);
        }
    };

    VkDescriptorSetLayout emptySetLayout(const Context& context) {
        std::lock_guard layoutLock(layoutMutex);
        if (emptyLayout != VK_NULL_HANDLE) return emptyLayout;
        VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        Graphics::Check(context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(context.device, &info, nullptr, &emptyLayout), "vkCreateDescriptorSetLayout recode dispatch");
        return emptyLayout;
    }

    VkDescriptorSetLayout workgroupSetLayout(const Context& context) {
        std::lock_guard layoutLock(layoutMutex);
        if (workgroupLayout != VK_NULL_HANDLE) return workgroupLayout;
        const VkDescriptorSetLayoutBinding binding{0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        info.bindingCount = 1u;
        info.pBindings = &binding;
        Graphics::Check(context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(context.device, &info, nullptr, &workgroupLayout), "vkCreateDescriptorSetLayout recode workgroup memory");
        return workgroupLayout;
    }

    std::shared_ptr<WorkgroupMemoryBuffer> workgroupMemoryFor(const Context& context, std::uint64_t neededBytes, std::string& reason) {
        const std::uint64_t maxRange = context.limits.maxStorageBufferRange;
        if (neededBytes > maxRange) {
            reason = "workgroup memory buffer exceeds device limit";
            return nullptr;
        }
        const auto minimum = std::max<std::uint64_t>(neededBytes, 4u);
        if (workgroupMemory != nullptr && workgroupMemory->buffer != nullptr && workgroupMemory->buffer->Size() >= minimum) return workgroupMemory;
        constexpr std::uint64_t Granule = 1ull << 20u;
        const auto size = std::min<std::uint64_t>((minimum + Granule - 1u) / Granule * Granule, maxRange);
        const auto layout = workgroupSetLayout(context);
        auto made = std::make_shared<WorkgroupMemoryBuffer>();
        made->device = context.device;
        made->destroyPool = context.Function<PFN_vkDestroyDescriptorPool>("vkDestroyDescriptorPool");
        made->buffer = std::make_unique<Graphics::DeviceBuffer>(context, static_cast<std::size_t>(size), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        const VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = 1u;
        poolInfo.poolSizeCount = 1u;
        poolInfo.pPoolSizes = &poolSize;
        Graphics::Check(context.Function<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool")(context.device, &poolInfo, nullptr, &made->pool), "vkCreateDescriptorPool recode workgroup memory");
        VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocation.descriptorPool = made->pool;
        allocation.descriptorSetCount = 1u;
        allocation.pSetLayouts = &layout;
        Graphics::Check(context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets")(context.device, &allocation, &made->set), "vkAllocateDescriptorSets recode workgroup memory");
        const VkDescriptorBufferInfo described{made->buffer->Handle(), 0u, size};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = made->set;
        write.dstBinding = 0u;
        write.descriptorCount = 1u;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &described;
        const auto updateFn = updateDescriptorSetsFn != nullptr ? updateDescriptorSetsFn : context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets");
        updateFn(context.device, 1u, &write, 0u, nullptr);
        workgroupMemory = made;
        return made;
    }

    static std::vector<std::uint64_t> pipelineKey(const Resolve::ResolvedDraw& dispatch) {
        const auto hash = dispatch.stages.front().program.result->spirv.ContentHash();
        std::vector<std::uint64_t> key{hash.low, hash.high};
        const auto layoutKey = layoutKeyFor(dispatch, 0);
        key.insert(key.end(), layoutKey.begin(), layoutKey.end());
        return key;
    }

    static std::shared_ptr<ComputePipeline> buildComputePipeline(const PipelineJob& job) {
        const auto& context = job.context;
        const auto& result = *job.result;
        auto made = std::make_shared<ComputePipeline>();
        made->device = context.device;
        made->destroyPipeline = context.Function<PFN_vkDestroyPipeline>("vkDestroyPipeline");
        made->destroyLayout = context.Function<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout");
        const std::array<VkDescriptorSetLayout, ShaderRecompiler::RuntimeAbi::DirectHeapSet + 1u> setLayouts{job.main, job.workgroup != VK_NULL_HANDLE ? job.workgroup : job.empty, job.empty, job.empty, job.heap};
        const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, Graphics::ComputePushConstantBytes};
        VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layoutInfo.setLayoutCount = static_cast<std::uint32_t>(setLayouts.size());
        layoutInfo.pSetLayouts = setLayouts.data();
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &push;
        Graphics::Check(context.Function<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(context.device, &layoutInfo, nullptr, &made->layout), "vkCreatePipelineLayout recode dispatch");
        const Graphics::PipelineSpecialization specialization(result, context.atomicLockTable);
        const auto module = Graphics::CreateShaderModule(context, result.spirv.data(), result.spirv.size() * sizeof(std::uint32_t), "vkCreateShaderModule recode dispatch");
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.flags = job.flags;
        info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        info.stage.flags = job.stageFlags;
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = module;
        info.stage.pName = "main";
        info.stage.pSpecializationInfo = specialization.Info();
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroup{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT};
        subgroup.requiredSubgroupSize = job.subgroupSize;
        if (job.subgroupSize != 0u) info.stage.pNext = &subgroup;
        info.layout = made->layout;
        VkPipelineCreationFeedback whole{};
        VkPipelineCreationFeedback stage{};
        VkPipelineCreationFeedbackCreateInfo feedback{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
        feedback.pPipelineCreationFeedback = &whole;
        feedback.pipelineStageCreationFeedbackCount = 1;
        feedback.pPipelineStageCreationFeedbacks = &stage;
        if (Downgrades::Active()) info.pNext = &feedback;
        VkResult created = VK_SUCCESS;
        const auto lockStarted = TickClock::now();
        const auto cacheDir = job.owner != nullptr ? job.owner->ComputePipelineCacheDirectory() : std::filesystem::path{};
        if (!cacheDir.empty()) {
            std::uint64_t variantHash = 14695981039346656037ULL;
            const auto mix = [&](std::uint64_t value) {
                variantHash ^= value;
                variantHash *= 1099511628211ULL;
            };
            for (const auto word : job.key) mix(word);
            mix(job.flags);
            mix(job.stageFlags);
            mix(job.subgroupSize);
            for (const auto& constant : result.specialization) {
                mix(constant.id);
                mix(constant.value);
            }
            char fileName[48];
            std::snprintf(fileName, sizeof(fileName), "%016llx-%016llx.bin", static_cast<unsigned long long>(result.spirv.ContentHash().low), static_cast<unsigned long long>(variantHash));
            const auto filePath = cacheDir / fileName;
            std::vector<std::byte> diskBytes;
            const bool hadDisk = ShaderRecompiler::ReadWholeFile(filePath, diskBytes) && !diskBytes.empty();
            if (hadDisk && Graphics::StripNvidiaPipelineCacheDict(diskBytes)) {
                ShaderRecompiler::WriteFileAtomically(filePath, diskBytes);
            }
            const bool useDisk = hadDisk;
            const auto createCache = context.Function<PFN_vkCreatePipelineCache>("vkCreatePipelineCache");
            const auto destroyCache = context.Function<PFN_vkDestroyPipelineCache>("vkDestroyPipelineCache");
            VkPipelineCache localCache = VK_NULL_HANDLE;
            VkPipelineCacheCreateInfo cacheInfo{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            cacheInfo.initialDataSize = useDisk ? diskBytes.size() : 0;
            cacheInfo.pInitialData = useDisk ? diskBytes.data() : nullptr;
            VkResult cacheResult = createCache(context.device, &cacheInfo, nullptr, &localCache);
            bool loadedFromDisk = useDisk && cacheResult == VK_SUCCESS;
            if (cacheResult != VK_SUCCESS) {
                cacheInfo.initialDataSize = 0;
                cacheInfo.pInitialData = nullptr;
                cacheResult = createCache(context.device, &cacheInfo, nullptr, &localCache);
            }
            Graphics::Check(cacheResult, "vkCreatePipelineCache recode compute");
            made->lockNanoseconds = elapsed(lockStarted);
            created = context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, localCache, 1, &info, nullptr, &made->pipeline);
            made->feedback = whole.flags;
            if (created == VK_SUCCESS && (!loadedFromDisk || (Downgrades::Active() && (whole.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) != 0u && (whole.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) == 0u))) {
                const auto getData = context.Function<PFN_vkGetPipelineCacheData>("vkGetPipelineCacheData");
                std::size_t outBytes = 0;
                if (getData(context.device, localCache, &outBytes, nullptr) == VK_SUCCESS && outBytes > 0) {
                    std::vector<std::byte> out(outBytes);
                    const auto readRes = getData(context.device, localCache, &outBytes, out.data());
                    if ((readRes == VK_SUCCESS || readRes == VK_INCOMPLETE) && outBytes > 0) {
                        out.resize(outBytes);
                        static_cast<void>(Graphics::StripNvidiaPipelineCacheDict(out));
                        std::error_code ec;
                        std::filesystem::create_directories(cacheDir, ec);
                        ShaderRecompiler::WriteFileAtomically(filePath, out);
                    }
                }
            }
            destroyCache(context.device, localCache, nullptr);
        } else {
            const auto cacheLock = context.LockPipelineCacheForUse();
            made->lockNanoseconds = elapsed(lockStarted);
            created = context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, context.pipelineCache, 1, &info, nullptr, &made->pipeline);
            made->feedback = whole.flags;
        }
        context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, module, nullptr);
        Graphics::Check(created, "vkCreateComputePipelines recode dispatch");
        return made;
    }

public:
    void Prebuild(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch) {
        std::string reason;
        if (attachedDevice.load(std::memory_order_acquire) != context.device || dispatch.stages.size() != 1u || dispatch.stages.front().program.result == nullptr || !dispatchPrecheck(dispatch, reason)) return;
        attachedOwner.store(&owner, std::memory_order_release);
        const auto key = pipelineKey(dispatch);
        startListReplay(context, owner);
        std::lock_guard pipelineLock(pipelineMutex);
        if (computePipelines.contains(key) || buildingPipelines.contains(key) || failedPipelines.contains(key)) return;
        if (queuePipeline(context, owner, dispatch, key, reason)) pipelinesPrebuilt.fetch_add(1, std::memory_order_relaxed);
    }

private:

    bool pipelineReady(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::unique_lock<std::mutex>& lock, std::string& reason) {
        const auto key = pipelineKey(dispatch);
        startListReplay(context, owner);
        std::unique_lock pipelineLock(pipelineMutex);
        if (computePipelines.contains(key)) return true;
        if (!queuePipeline(context, owner, dispatch, key, reason)) return false;
        if (buildsPipelinesAhead()) return false;
        const auto queued = std::ranges::find_if(pipelineJobs, [&](const PipelineJob& job) { return job.key == key; });
        if (queued != pipelineJobs.end() && queued != pipelineJobs.begin()) {
            const auto ahead = std::distance(pipelineJobs.begin(), queued);
            std::rotate(pipelineJobs.begin(), queued, std::next(queued));
            if (Downgrades::Active()) std::fprintf(stderr, "[recode-pipeline-priority] requested compute pipeline moved ahead of %lld queued builds\n", static_cast<long long>(ahead));
        }
        const auto started = TickClock::now();
        lock.unlock();
        ++framesWaiting;
        jobsReady.notify_all();
        pipelinesDone.wait(pipelineLock, [&] { return !buildingPipelines.contains(key); });
        --framesWaiting;
        pipelineLock.unlock();
        lock.lock();
        pipelineLock.lock();
        totals.pipelineWaits++;
        const auto waited = elapsed(started);
        totals.pipelineWaitNanoseconds += waited;
        if (Downgrades::Active() && !dispatch.stages.empty()) Downgrades::NoteCompile(dispatch.stages.front().program.codeAddress, waited);
        if (computePipelines.contains(key)) return true;
        if (const auto failed = failedPipelines.find(key); failed != failedPipelines.end()) reason = "compute pipeline failed: " + failed->second;
        return false;
    }

    static const std::filesystem::path& pipelineListDirectory() {
        static const std::filesystem::path directory = PipelineList::Directory();
        return directory;
    }

    static void listPipeline(const PipelineJob& job) {
        const auto& directory = pipelineListDirectory();
        if (directory.empty() || PipelineList::Listed(directory, job.key)) return;
        PipelineList::Entry entry{job.key, {}};
        ShaderRecompiler::ShaderDiskCache::EncodeResult(*job.result, entry.result);
        PipelineList::Store(directory, entry);
    }

    void startListReplay(const Context& context, VulkanDevice& owner) {
        if (listReplayStarted.load(std::memory_order_acquire) || pipelineListDirectory().empty() || Resolve::HeapDevice() == nullptr || attachedDevice.load(std::memory_order_acquire) != context.device) return;
        if (listReplayStarted.exchange(true, std::memory_order_acq_rel)) return;
        listReplaying.store(true, std::memory_order_release);
        if (std::getenv("APS5_RECODE_REPLAY_SYNC") != nullptr) {
            replayList(context, owner);
            listReplaying.store(false, std::memory_order_release);
            for (;;) {
                std::size_t pending = 0;
                {
                    std::lock_guard lock(pipelineMutex);
                    pending = listedJobs;
                }
                if (pending == 0u) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            return;
        }
        std::thread([this, context, &owner] {
            AgcDriver::DriverDetail::NameDriverThread("rc replay");
            replayList(context, owner);
            listReplaying.store(false, std::memory_order_release);
        }).detach();
    }

    VkDescriptorSetLayout listedSetLayout(const Context& context, std::span<const std::uint64_t> triplets) {
        std::vector<std::uint32_t> key(triplets.begin(), triplets.end());
        std::lock_guard layoutLock(layoutMutex);
        if (const auto found = layouts.find(key); found != layouts.end()) return found->second;
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        for (std::size_t index = 0; index + 3u <= key.size(); index += 3u) {
            const bool dynamic = (key[index + 2u] & DynamicLayoutBit) != 0u;
            const VkDescriptorType type = dynamic ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            const VkShaderStageFlags stages = (key[index + 2u] & Bindings::StageBit(ShaderRecompiler::ShaderStage::Compute)) != 0u ? VK_SHADER_STAGE_COMPUTE_BIT : 0u;
            bindings.push_back({key[index], type, key[index + 1u], stages, nullptr});
        }
        VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        info.bindingCount = static_cast<std::uint32_t>(bindings.size());
        info.pBindings = bindings.data();
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        Graphics::Check(context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(context.device, &info, nullptr, &layout), "vkCreateDescriptorSetLayout recode pipeline list");
        layouts.emplace(std::move(key), layout);
        return layout;
    }

    void replayList(const Context& context, VulkanDevice& owner) {
        const auto started = TickClock::now();
        const auto files = PipelineList::Newest(pipelineListDirectory());
        std::uint32_t queued = 0;
        const char* stopped = "";
        for (const auto& file : files) {
            auto loaded = PipelineList::Load(file);
            if (!loaded.has_value() || loaded->key.size() < 2u || (loaded->key.size() - 2u) % 3u != 0u) continue;
            {
                std::lock_guard lock(pipelineMutex);
                if (computePipelines.contains(loaded->key) || buildingPipelines.contains(loaded->key) || failedPipelines.contains(loaded->key)) continue;
            }
            const auto held = std::make_shared<const PipelineList::Entry>(std::move(*loaded));
            auto result = std::make_shared<ShaderRecompiler::RecompileResult>();
            if (!ShaderRecompiler::ShaderDiskCache::DecodeResult(held->result, *result, held)) continue;
            const auto hash = result->spirv.ContentHash();
            if (hash.low != held->key[0] || hash.high != held->key[1]) continue;
            const auto* heap = Resolve::HeapDevice();
            if (heap == nullptr || attachedDevice.load(std::memory_order_acquire) != context.device || listReplayStops.load(std::memory_order_acquire)) {
                stopped = heap == nullptr ? "; stopped: no heap" : listReplayStops.load(std::memory_order_acquire) ? "; stopped: the device is being replaced" : "; stopped: another device is attached";
                break;
            }
            try {
                const auto main = listedSetLayout(context, std::span(held->key).subspan(2));
                std::lock_guard lock(pipelineMutex);
                if (computePipelines.contains(held->key) || buildingPipelines.contains(held->key) || failedPipelines.contains(held->key)) continue;
                const auto workgroup = result->workgroupMemoryDwords != 0u ? workgroupSetLayout(context) : VK_NULL_HANDLE;
                PipelineJob job{held->key, context, result, main, heap->Layout(), emptySetLayout(context), workgroup, owner.computePipelineFlags(), owner.computeStageFlags(*result), owner.computeSubgroupSize(*result), &owner, 0u};
                job.spirvBytes = result->spirv.size() * sizeof(std::uint32_t);
                job.listed = true;
                buildingPipelines.insert(job.key);
                pipelineJobs.push_back(std::move(job));
                listedJobs++;
                queued++;
                const std::size_t wanted = std::min<std::size_t>(BuildBudget::Threads(BuildBudget::Host()), pipelineJobs.size() + runningBuilds.builds);
                while (builders.size() < wanted) builders.emplace_back([this] { buildPipelines(); });
                jobsReady.notify_all();
            } catch (const std::exception&) {
                continue;
            }
        }
        std::fprintf(stderr, "[recode-pipeline-list] %u of %zu listed compute pipelines queued in %.0f ms%s\n", queued, files.size(), static_cast<double>(elapsed(started)) / 1e6, stopped);
    }

    struct PipelineCounts {
        std::size_t held = 0;
        std::size_t building = 0;
        std::size_t failed = 0;
        std::uint64_t built = 0;
        std::uint64_t nanoseconds = 0;
        std::uint32_t builders = 0;
        std::uint32_t mostAtOnce = 0;
    };

    PipelineCounts takePipelineCounts() {
        std::lock_guard pipelineLock(pipelineMutex);
        PipelineCounts counts{computePipelines.size(), buildingPipelines.size(), failedPipelines.size(), builtPipelines, buildNanoseconds, static_cast<std::uint32_t>(builders.size()), mostBuildsAtOnce};
        builtPipelines = 0;
        buildNanoseconds = 0;
        mostBuildsAtOnce = runningBuilds.builds;
        return counts;
    }

    std::shared_ptr<ComputePipeline> builtPipeline(const std::vector<std::uint64_t>& key) {
        std::lock_guard pipelineLock(pipelineMutex);
        const auto found = computePipelines.find(key);
        return found != computePipelines.end() ? found->second : nullptr;
    }

    bool queuePipeline(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::vector<std::uint64_t> key, std::string& reason) {
        if (const auto failed = failedPipelines.find(key); failed != failedPipelines.end()) {
            reason = "compute pipeline failed: " + failed->second;
            return false;
        }
        reason = "compute pipeline building";
        if (buildingPipelines.contains(key)) return true;
        const auto* heap = Resolve::HeapDevice();
        if (heap == nullptr) {
            reason = "no heap";
            return false;
        }
        const auto& result = dispatch.stages.front().program.result;
        const auto workgroup = result->workgroupMemoryDwords != 0u ? workgroupSetLayout(context) : VK_NULL_HANDLE;
        PipelineJob job{key, context, result, setLayout(context, dispatch, 0), heap->Layout(), emptySetLayout(context), workgroup, owner.computePipelineFlags(), 0u, owner.computeSubgroupSize(*result), &owner, dispatch.stages.front().program.codeAddress};
        try {
            job.stageFlags = owner.computeStageFlags(*result);
        } catch (const std::exception& error) {
            failedPipelines.emplace(std::move(key), error.what());
            reason = std::string("compute pipeline failed: ") + error.what();
            return false;
        }
        job.spirvBytes = result->spirv.size() * sizeof(std::uint32_t);
        buildingPipelines.insert(key);
        pipelineJobs.push_back(std::move(job));
        pipelinesQueued.fetch_add(1, std::memory_order_relaxed);
        const std::size_t wanted = std::min<std::size_t>(BuildBudget::Threads(BuildBudget::Host()), pipelineJobs.size() + runningBuilds.builds);
        while (builders.size() < wanted) builders.emplace_back([this] { buildPipelines(); });
        jobsReady.notify_all();
        return true;
    }

    void buildPipelines() {
        for (;;) {
            std::optional<PipelineJob> job;
            {
                std::unique_lock lock(pipelineMutex);
                jobsReady.wait(lock, [&] { return !pipelineJobs.empty() && BuildBudget::Admits(BuildBudget::Host(), framesWaiting != 0u || listedJobs != 0u, runningBuilds, pipelineJobs.front().spirvBytes); });
                job.emplace(std::move(pipelineJobs.front()));
                pipelineJobs.pop_front();
                runningBuilds.builds++;
                runningBuilds.memoryBytes += BuildBudget::MemoryBytes(job->spirvBytes);
                mostBuildsAtOnce = std::max(mostBuildsAtOnce, runningBuilds.builds);
            }
            const auto started = TickClock::now();
            std::shared_ptr<ComputePipeline> made;
            std::string failure;
            try {
                made = buildComputePipeline(*job);
            } catch (const std::exception& error) {
                failure = error.what();
            }
            const auto built = elapsed(started);
            if (made != nullptr && Downgrades::Active() && job->result != nullptr) std::fprintf(stderr, "[recode-build] %016llx module %016llx %s %.0f ms (cache lock %.0f ms)\n", static_cast<unsigned long long>(Downgrades::ProgramHash(job->codeAddress)), static_cast<unsigned long long>(job->result->spirv.ContentHash().low), (made->feedback & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) == 0u ? "no-feedback" : (made->feedback & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) != 0u ? "cache-hit" : "cache-miss", static_cast<double>(built) / 1e6, static_cast<double>(made->lockNanoseconds) / 1e6);
            if (job->result != nullptr) Downgrades::DumpModule(job->codeAddress, job->result->spirv.ContentHash().low, std::span<const std::uint32_t>(job->result->spirv.data(), job->result->spirv.size()));
            if (made != nullptr && !job->listed && job->result != nullptr) listPipeline(*job);
            Downgrades::NoteBuild(job->codeAddress, built, job->result != nullptr ? job->result->spirv.size() * sizeof(std::uint32_t) : 0u, job->result != nullptr ? job->result->spirv.ContentHash().low : 0u, job->key.size() > 2u ? Downgrades::HashCode(std::as_bytes(std::span(job->key).subspan(2))) : 0u);
            {
                std::lock_guard lock(pipelineMutex);
                runningBuilds.builds--;
                runningBuilds.memoryBytes -= BuildBudget::MemoryBytes(job->spirvBytes);
                if (job->listed) {
                    listedJobs--;
                    if (made != nullptr) pipelinesReplayed.fetch_add(1, std::memory_order_relaxed);
                }
                buildingPipelines.erase(job->key);
                buildNanoseconds += built;
                unsavedBuildNanoseconds += made != nullptr ? built : 0u;
                if (unsavedBuildNanoseconds >= UnsavedBuildNanoseconds && job->owner != nullptr) {
                    job->owner->RequestPipelineCacheSave();
                    unsavedBuildNanoseconds = 0;
                }
                if (made != nullptr) {
                    computePipelines.emplace(std::move(job->key), std::move(made));
                    builtPipelines++;
                } else {
                    if (pipelineFailuresSeen.insert(failure.substr(0, 50)).second) std::fprintf(stderr, "[recode-record] first compute pipeline failure: %s\n", failure.c_str());
                    failedPipelines.emplace(std::move(job->key), std::move(failure));
                }
                pipelinesDone.notify_all();
                jobsReady.notify_all();
            }
            if (Waits::Enabled()) Loop::Wake();
        }
    }

    static void traceSourceWrites(const Resolve::ResolvedDraw& work) {
        if (sourcesOfProgram() == 0 || work.stages.empty()) return;
        static const long long after = [] {
            const char* value = std::getenv("APS5_RECODE_TRACE_SOURCES_AFTER");
            return value == nullptr ? 0ll : std::strtoll(value, nullptr, 10);
        }();
        if (TickClock::now() - processStart() < std::chrono::seconds(after)) return;
        const auto program = Downgrades::ProgramHash(work.stages.back().program.codeAddress);
        for (std::size_t index = 0; index < work.uses.size(); ++index) {
            const auto& use = work.uses[index];
            static std::atomic<std::uint32_t> lines{0};
            if (!use.write || !sourceTarget(use.address, use.size) || lines.fetch_add(1, std::memory_order_relaxed) >= 3000u) continue;
            const char* kind = index >= work.imageBegin ? "image" : index >= work.targetBegin && index < work.targetEnd ? "target" : "memory";
            std::fprintf(stderr, "[recode-source-write] %lld s: program %016llx writes %s 0x%llx+0x%llx\n", static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(TickClock::now() - processStart()).count()), static_cast<unsigned long long>(program), kind, static_cast<unsigned long long>(use.address), static_cast<unsigned long long>(use.size));
        }
    }

    void dumpImageReads(const Context& context, const Resolve::ResolvedDraw& work) {
        static const bool on = std::getenv("APS5_RECODE_DUMP_SAMPLED_BY") != nullptr;
        auto* table = Resolve::Surfaces();
        if (!on || table == nullptr || context.recorder == nullptr || work.stages.empty()) return;
        const auto program = Downgrades::ProgramHash(work.stages.back().program.codeAddress);
        std::size_t reads = 0;
        std::size_t matched = 0;
        for (std::size_t index = work.imageBegin; index < work.uses.size(); ++index) {
            const auto& use = work.uses[index];
            if (use.write) continue;
            ++reads;
            for (const auto& record : table->Overlapping(use.address, use.size)) {
                if (record->key.address != use.address) continue;
                ++matched;
                maybeDumpSampled(context, *context.recorder, record, program);
            }
        }
        if (seen.insert("image reads " + std::to_string(program)).second && program == std::strtoull(std::getenv("APS5_RECODE_DUMP_SAMPLED_BY"), nullptr, 16)) std::fprintf(stderr, "[recode-dump] dispatch %016llx: %zu image reads, %zu with a record at their address\n", static_cast<unsigned long long>(program), reads, matched);
    }

    static void streamKnownReads(const Resolve::ResolvedStage& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& allowed) {
        if (stage.program.variant == nullptr) return;
        const auto& layout = stage.program.variant->info.bindings;
        const auto& infos = stage.program.variant->info.info.knownBuffers;
        const bool hasMemo = stage.knownBuffers.size() == layout.knownBufferCount;
        for (std::uint32_t index = 0; index < layout.knownBufferCount; ++index) {
            std::pair<std::uint64_t, std::uint64_t> span{};
            bool written = false;
            if (hasMemo) {
                span = {stage.knownBuffers[index].address, stage.knownBuffers[index].bytes};
                written = stage.knownBuffers[index].written;
            } else if (stage.program.capture != nullptr && index < stage.program.capture->snapshot.knownBuffers.size()) {
                span = Resolve::KnownBufferSpan(index < infos.size() ? infos[index] : ShaderRecompiler::KnownBuffer{}, stage.program.capture->snapshot.knownBuffers[index]);
                written = index < infos.size() && infos[index].written;
            }
            if (!written && span.first != 0u && span.second != 0u && span.second <= StreamMemory::CopyLimitBytes) allowed.push_back(span);
        }
    }

    void scanStreamPointers(const PageTable& pages, std::span<const std::pair<std::uint64_t, std::uint64_t>> reads, std::vector<std::uint64_t>& pointed, std::uint64_t submission = 0u) {
        auto budget = StreamMemory::ScanLimitBytes;
        const auto stamp = Events::Shared().Serial();
        const auto generation = pages.StreamGeneration();
        for (const auto& [address, size] : reads) {
            if (address == 0u || size == 0u || budget == 0u) continue;
            const auto bytes = std::min(size, budget);
            auto& memo = streamScans[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 55u) & (streamScans.size() - 1u)];
            if (memo.address == address && memo.bytes == bytes && memo.generation == generation && (pages.QuietIn(address, bytes) || (submission != 0u && memo.submission == submission && pages.NoFaultsIn(address, bytes, 32768u))) && !Events::Shared().ChangedSince(address, bytes, memo.stamp)) continue;
            if (!rangeReadableCached(address, bytes) || !pages.NoGpuOwnedIn(address, bytes)) continue;
            budget -= bytes;
            const auto before = pointed.size();
            StreamMemory::PointedRegions(pages, std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(bytes)), pointed);
            if (pointed.size() == before) memo = {address, bytes, stamp, generation, submission};
        }
    }

    void guardStream(const Resolve::ResolvedDraw& operation, bool dispatch) {
        static const bool classifying = StreamMemory::Classifying();
        if (!classifying) return;
        auto& pages = MemoryCore::Get().Pages();
        if (!pages.AnyStreamOrCandidate()) return;
        const auto [windowLow, windowHigh] = pages.StreamWindow();
        if (windowLow >= windowHigh) return;
        StreamMemory::NoteGatePassed();
        const StreamMemory::ProgramScope scope(operation.stages.empty() ? 0u : operation.stages.back().program.codeAddress);
        auto& allowed = streamAllowedScratch;
        auto& pointed = streamPointedScratch;
        allowed.clear();
        pointed.clear();
        const bool pageTable = std::ranges::any_of(operation.layout.bindings, [](const auto& binding) { return binding.source == Bindings::Source::PageTable; });
        bool meshComputed = false;
        bool mesh = false;
        const auto isMesh = [&] {
            if (!meshComputed) {
                meshComputed = true;
                mesh = std::ranges::any_of(operation.stages, [](const Resolve::ResolvedStage& stage) { return stage.program.stage == ShaderRecompiler::ShaderStage::Mesh; });
            }
            return mesh;
        };
        if (pageTable) {
            for (const auto& stage : operation.stages) {
                if (stage.program.capture == nullptr) continue;
                StreamMemory::PointedRegions(pages, std::span<const std::uint32_t>(stage.program.capture->snapshot.userData), pointed);
                StreamMemory::PointedRegions(pages, std::span<const std::uint32_t>(stage.program.capture->snapshot.flattenedSrt), pointed);
            }
        }
        bool allowedBuilt = false;
        const auto ensureAllowed = [&] {
            if (allowedBuilt) return;
            allowedBuilt = true;
            for (const auto& stage : operation.stages) streamKnownReads(stage, allowed);
            if (!dispatch && !isMesh() && !operation.stages.empty()) {
                for (const auto& attribute : operation.stages.front().program.vertexAttributes) {
                    if (const auto address = vertexAddress(attribute); address != 0u) allowed.emplace_back(address, Graphics::VertexBufferExtent(attribute));
                }
            }
        };
        constexpr auto None = std::numeric_limits<std::size_t>::max();
        std::size_t fixed = 0;
        std::size_t indexAt = None;
        std::size_t indirectAt = None;
        if (dispatch) {
            if (operation.operation.dispatch.indirect && operation.operation.dispatch.indirectAddress != 0u) indirectAt = fixed++;
        } else {
            const auto& facts = operation.operation.draw;
            if (facts.indexed && facts.indexAddress != 0u) indexAt = fixed++;
            if (facts.indirect && facts.indirectAddress != 0u && facts.indirectBytes != 0u) ++fixed;
            if (facts.indirect && facts.countAddress != 0u) ++fixed;
        }
        bool decodeEndComputed = false;
        std::size_t decodeEnd = 0;
        const auto getDecodeEnd = [&] {
            if (!decodeEndComputed) {
                decodeEndComputed = true;
                decodeEnd = fixed + static_cast<std::size_t>(std::ranges::count_if(operation.decodeReads, [](const auto& read) { return read.first != 0u && read.second != 0u; }));
            }
            return decodeEnd;
        };
        for (std::size_t index = 0; index < operation.uses.size(); ++index) {
            const auto& use = operation.uses[index];
            if (use.size == 0u || use.address >= windowHigh || use.address + use.size <= windowLow || !pages.StreamOrCandidateIn(use.address, use.size)) continue;
            auto reason = StreamReason::Count;
            if (use.write || (index >= operation.targetBegin && index < operation.targetEnd)) {
                reason = StreamReason::GpuWrite;
            } else if (index < fixed) {
                if (index == indexAt) reason = isMesh() ? StreamReason::MirrorRead : StreamReason::Count;
                else if (index != indirectAt) reason = StreamReason::MirrorArguments;
            } else if (index >= operation.imageBegin) {
                reason = StreamReason::TableRead;
            } else if (index < getDecodeEnd()) {
                if (pageTable) reason = StreamReason::MirrorRead;
            } else {
                ensureAllowed();
                if (!StreamMemory::Covered(allowed, use.address, use.size)) reason = StreamReason::BufferRead;
            }
            if (reason != StreamReason::Count) StreamMemory::Demote(use.address, use.size, reason);
        }
        if (pageTable) scanStreamPointers(pages, operation.decodeReads, pointed, operation.operation.submission);
        for (const auto base : pointed) StreamMemory::Demote(base, StreamRegionBytes, StreamReason::ComputedAddress);
        StreamMemory::ConsumeDemoted();
    }

    static void consumeForUses(const Resolve::ResolvedDraw& operation) {
        static const char* const mode = std::getenv("APS5_RECODE_CONSUME_USES");
        static const bool global = mode != nullptr && std::string_view(mode) == "global";
        static const bool quick = mode != nullptr && std::string_view(mode) == "quick";
        static const bool every = mode != nullptr && std::string_view(mode) == "every";
        if (mode == nullptr || std::string_view(mode) == "0") return;
        if (every) {
            if (RouteMemory::ConsumeIn({}) != 0u) inputConsumes().fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (quick) {
            for (const auto& use : operation.uses) {
                if (use.size == 0u || use.write || MemoryCore::Get().Pages().CleanIn(use.address, use.size)) continue;
                static_cast<void>(RouteMemory::ConsumeIn({}));
                inputConsumes().fetch_add(1, std::memory_order_relaxed);
                return;
            }
            return;
        }
        auto& pages = MemoryCore::Get().Pages();
        thread_local std::vector<std::pair<std::uint64_t, std::uint64_t>> dirty;
        dirty.clear();
        for (const auto& use : operation.uses) {
            if (use.size == 0u || use.write || pages.CleanIn(use.address, use.size)) continue;
            if (global) {
                RouteMemory::ConsumeNow();
                inputConsumes().fetch_add(1, std::memory_order_relaxed);
                return;
            }
            dirty.emplace_back(use.address, use.size);
        }
        if (dirty.empty()) return;
        static_cast<void>(RouteMemory::ConsumeIn(dirty));
        inputConsumes().fetch_add(1, std::memory_order_relaxed);
    }

    struct StageOverride {
        std::shared_ptr<const Tables::Mirror> tableMap;
        bool hasWords = false;
        decltype(Resolve::StageProgram::words) words;
        std::vector<std::uint32_t> slots;
    };

    bool recordDispatch(const Context& context, const Resolve::ResolvedDraw& dispatch, const std::array<std::uint32_t, 3>& groups, std::string& reason) {
        recordingProgram = dispatch.stages.empty() ? 0u : dispatch.stages.back().program.codeAddress;
        traceQueue("dispatch", recordingProgram, static_cast<std::uint32_t>(dispatch.operation.queue), dispatch.operation.submission);
        drawTargets.clear();
        dumpImageReads(context, dispatch);
        writtenRecords.clear();
        stageStorageImages.clear();
        const bool splitTimers = splitTimersEnabled();
        auto dMark = splitTimers ? TickClock::now() : TickClock::time_point{};
        if (planned.active && planned.verify && planned.tapping && planned.plan != nullptr && planned.plan->taped && !dispatch.stages.empty() && RecordPlans::RecordsCurrent(planned.plan->records)) predictDispatch(context, dispatch, groups, *planned.plan);
        if (planned.tape) {
            if (tapeReadsPending(dispatch, nullptr)) flushRunNotes(RecordPlans::Flush::Reader);
            else if (std::ranges::any_of(dispatch.stages, [](const Resolve::ResolvedStage& stage) { return !stage.deferredImages.empty() || tableImagesDeferred(stage); })) flushRunNotes(RecordPlans::Flush::Images);
        }
        auto preSubMark = splitTimers ? TickClock::now() : TickClock::time_point{};
        guardStream(dispatch, true);
        consumeForUses(dispatch);
        if (splitTimers) {
            totals.dispatchPreSplit[0] += elapsed(preSubMark);
            preSubMark = TickClock::now();
        }
        if (planned.tape && tapePreClear(context, dispatch)) {
            noteClashWrites(dispatch);
            noteMetadataWrites(dispatch);
            if (splitTimers) totals.dispatchPreSplit[1] += elapsed(preSubMark);
        } else {
            if (planned.tape) {
                planned.partial = true;
                planned.emitting = false;
                flushRunNotes(RecordPlans::Flush::Partial);
            }
            if (planned.tapping) tapPre(context, dispatch);
            if (splitTimers) {
                totals.dispatchPreSplit[1] += elapsed(preSubMark);
                preSubMark = TickClock::now();
            }
            writeBackForReaders(context, dispatch);
            if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 5u);
            if (splitTimers) {
                totals.dispatchPreSplit[2] += elapsed(preSubMark);
                preSubMark = TickClock::now();
            }
            handOverForWriters(context, dispatch);
            if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 6u);
            if (splitTimers) totals.dispatchPreSplit[3] += elapsed(preSubMark);
        }
        if (splitTimers) totals.dispatchSplit[0] += elapsed(dMark);
        if (dispatch.stages.size() != 1u || (dispatch.stages.front().deferredImages.empty() && !tableImagesDeferred(dispatch.stages.front()))) {
            if (!prepareGpuImages(context, dispatch, true, reason)) return false;
            return recordBound(context, dispatch, dispatch.stages, groups, {}, reason);
        }
        if (splitTimers) dMark = TickClock::now();
        if (stageOverridesScratch.size() < 1u) stageOverridesScratch.resize(1u);
        stageOverridesScratch[0].tableMap.reset();
        stageOverridesScratch[0].hasWords = false;
        hasStageOverrides = true;
        struct ClearStageOverrides {
            bool& active;
            std::vector<StageOverride>& overrides;
            ~ClearStageOverrides() {
                active = false;
                if (!overrides.empty()) {
                    overrides[0].tableMap.reset();
                    overrides[0].hasWords = false;
                }
            }
        } clearOverrides{hasStageOverrides, stageOverridesScratch};
        if (splitTimers) totals.hotSplit[4] += elapsed(dMark);
        auto& written = writtenTexturesScratch;
        written.clear();
        struct ClearWrittenTextures {
            std::vector<std::shared_ptr<Graphics::StorageTexture>>& written;
            ~ClearWrittenTextures() { written.clear(); }
        } clearWritten{written};
        const auto& stage = dispatch.stages.front();
        emitDerived(RecordPlans::Piece::Images);
        if (!stage.deferredImages.empty() && !bindDeferredImages(context, stage, stageOverridesScratch[0], written, reason)) return false;
        auto hMark = splitTimers ? TickClock::now() : TickClock::time_point{};
        if (!bindTableImages(context, stage, stageOverridesScratch[0].tableMap, reason)) return false;
        if (splitTimers) totals.hotSplit[5] += elapsed(hMark);
        const auto promotionsBeforeGpu = totals.surfacesPromoted;
        if (!prepareGpuImages(context, dispatch, true, reason)) return false;
        if (totals.surfacesPromoted != promotionsBeforeGpu && tableImagesDeferred(stage)) {
            if (!bindTableImages(context, stage, stageOverridesScratch[0].tableMap, reason)) return false;
        }
        if (splitTimers) totals.dispatchSplit[1] += elapsed(dMark);
        return recordBound(context, dispatch, dispatch.stages, groups, written, reason);
    }

    static void copyTemplateWordsReuse(ShaderRecompiler::TemplateWords& dst, const ShaderRecompiler::TemplateWords& src) {
        dst.pushConstants.assign(src.pushConstants.begin(), src.pushConstants.end());
        dst.poisonedSrtReads = src.poisonedSrtReads;
        dst.bindings.resize(src.bindings.size());
        for (std::size_t index = 0; index < src.bindings.size(); ++index) {
            dst.bindings[index].first = src.bindings[index].first;
            dst.bindings[index].second.assign(src.bindings[index].second.begin(), src.bindings[index].second.end());
        }
    }

    bool bindDeferredImages(const Context& context, const Resolve::ResolvedStage& stage, StageOverride& out, std::vector<std::shared_ptr<Graphics::StorageTexture>>& written, std::string& reason, std::uint64_t feedbackDepthAddress = 0, std::uint64_t feedbackStencilAddress = 0) {
        out.slots.assign(stage.slots.begin(), stage.slots.end());
        copyTemplateWordsReuse(out.words, stage.program.words);
        written.reserve(written.size() + stage.deferredImages.size());
        auto& sampled = sampledDeferredScratch;
        sampled.clear();
        SampledHoist hoist;
        const bool hasHoist = !stage.deferredImages.empty() && ownsImages();
        if (hasHoist) {
            hoist.table = Resolve::Surfaces();
            hoist.memoizes = memoizesSampled() && targetTraceList().empty() && !Downgrades::Watching();
            hoist.refreshes = refreshesRecords();
            hoist.hasSampledHooks = sourcesOfProgram() != 0u || dumpsSampledEnabled() || nanCensus().draws != 0u || frameCapture().ops != 0u;
            hoist.anyMetadataClears = metadataClears != nullptr && metadataClears->AnyPending();
            hoist.depthGeneration = Images::DepthRecordsOn() ? Images::Depths().Generation() : std::uint64_t{0};
            hoist.currentFrame = ResidencyService::Get().Frame();
            hoist.currentShared = Events::Shared().Serial();
            hoist.currentHeap = Resolve::HeapDevice();
            hoist.batchSerial = context.recorder != nullptr ? context.recorder->OpenBatchSerial() : 0u;
        }
        const bool splitTimers = splitTimersEnabled();
        auto hMark = splitTimers ? TickClock::now() : TickClock::time_point{};
        for (const auto& deferred : stage.deferredImages) {
            std::uint32_t slot = 0;
            if ((deferred.request.flags & Heap::RequestFlag::Storage) == 0u) {
                sampled.push_back(&deferred);
                continue;
            }
            VkImage storageImage = VK_NULL_HANDLE;
            bool storageKept = false;
            auto record = ownsImages() ? ownedStorage(context, deferred.request, slot, stage.program.codeAddress, &storageImage, &storageKept, hasHoist ? &hoist : nullptr) : Resolve::BindDeferredRecord(deferred.request, slot);
            if (record == nullptr && Downgrades::Active() && Resolve::StorageRecordShape(deferred.request)) Downgrades::Note(stage.program.codeAddress, Downgrades::Kind::StorageRecordMissing, deferred.index, "bound from the existing cache");
            const bool storageWritten = (deferred.request.flags & Heap::RequestFlag::Written) != 0u;
            if (record != nullptr && storageWritten && sourceTarget(record->key.address, record->key.bytes)) std::fprintf(stderr, "[recode-target] program %016llx storage -> record 0x%llx+0x%llx %ux%u mips %u dimension %u\n", static_cast<unsigned long long>(Downgrades::ProgramHash(stage.program.codeAddress)), static_cast<unsigned long long>(record->key.address), static_cast<unsigned long long>(record->key.bytes), record->key.width, record->key.height, record->key.mips, record->key.dimension);
            if (record != nullptr) {
                out.slots[deferred.index] = slot;
                if (context.recorder != nullptr && !storageKept && record->device != nullptr) context.recorder->Keep(record->device);
                if (context.recorder != nullptr && nanCensus().draws != 0u && censusReadsOf(Downgrades::ProgramHash(stage.program.codeAddress))) censusRecord(context, *context.recorder, record, Downgrades::ProgramHash(stage.program.codeAddress), true);
                if (context.recorder != nullptr && frameCapture().ops != 0u) captureRecord(context, *context.recorder, record, Downgrades::ProgramHash(stage.program.codeAddress), true);
                if (storageImage != VK_NULL_HANDLE) stageStorageImages.emplace_back(storageImage, storageWritten);
                else if (record->device != nullptr) {
                    if (const auto handle = record->device->NativeImageHandle(); handle != 0u) stageStorageImages.emplace_back(reinterpret_cast<VkImage>(handle), storageWritten);
                }
                if (storageWritten) writtenRecords.push_back(std::move(record));
                continue;
            }
            noteImage(stage, Downgrades::Kind::UpstreamStorage, deferred.index, deferred.request, storageWritten ? "written storage image without a record" : "storage image without a record");
            reason = "storage image without a record";
            return false;
        }
        if (splitTimers) {
            totals.hotSplit[6] += elapsed(hMark);
            hMark = TickClock::now();
        }
        const Downgrades::ProgramScope programScope(stage.program.codeAddress);
        auto& refusedImage = lastRefusedImage();
        for (const auto* deferred : sampled) {
            if (!refusedImage.empty()) refusedImage.clear();
            if (ownsImages() && bindOwnedSampled(context, stage, out.slots, *deferred, hasHoist ? &hoist : nullptr, feedbackDepthAddress, feedbackStencilAddress)) continue;
            if (Downgrades::Active()) noteStaleRecordRead(stage, *deferred);
            const auto why = "sampled image without a record (" + (refusedImage.empty() ? std::string(Resolve::Surfaces() == nullptr ? "no surface table" : "not held") : refusedImage) + ")";
            noteImage(stage, Downgrades::Kind::UpstreamSampled, deferred->index, deferred->request, why.c_str());
            reason = "sampled image without a record";
            return false;
        }
        if (splitTimers) totals.hotSplit[7] += elapsed(hMark);
        if (!Resolve::PatchSlots(*stage.program.result, out.slots, out.words, reason)) return false;
        out.hasWords = true;
        return true;
    }

    static bool tableImagesDeferred(const Resolve::ResolvedStage& stage) {
        return stage.tableMap != nullptr && !stage.tableMap->deferred.empty();
    }

    bool bindTableImages(const Context& context, const Resolve::ResolvedStage& stage, std::shared_ptr<const Tables::Mirror>& outTableMap, std::string& reason, std::uint64_t feedbackDepthAddress = 0, std::uint64_t feedbackStencilAddress = 0) {
        const auto base = stage.tableMap;
        if (base == nullptr || base->deferred.empty()) return true;
        const bool splitTimers = splitTimersEnabled();
        auto tMark = splitTimers ? TickClock::now() : TickClock::time_point{};
        const auto sharedStamp = Events::Shared().Serial();
        const auto imagesStamp = Events::Images().Serial();
        const auto depthGeneration = Images::DepthRecordsOn() ? Images::Depths().Generation() : std::uint64_t{0};
        if (tableImages.size() >= tableImagesSweepAt) {
            TableReaper::RetiredBatch batch;
            for (auto it = tableImages.begin(); it != tableImages.end();) {
                const auto lin = it->second.lineage != 0u ? lineageLastId.find(it->second.lineage) : lineageLastId.end();
                const bool isLatestLineage = lin != lineageLastId.end() && lin->second == it->first;
                if (it->second.base.expired() && !isLatestLineage) {
                    if (it->second.bound != nullptr) retireMapId(it->second.bound->id);
                    batch.tables.push_back(std::move(it->second));
                    it = tableImages.erase(it);
                } else {
                    ++it;
                }
            }
            if (tableImages.size() >= TableImagesBound) {
                std::vector<std::pair<std::uint64_t, std::uint64_t>> ages;
                ages.reserve(tableImages.size());
                for (const auto& [k, v] : tableImages) ages.emplace_back(v.lastUse, k);
                const std::size_t evictCount = tableImages.size() - TableImagesBound / 2u;
                std::nth_element(ages.begin(), ages.begin() + static_cast<std::ptrdiff_t>(evictCount), ages.end());
                for (std::size_t i = 0; i < evictCount; ++i) {
                    if (const auto it = tableImages.find(ages[i].second); it != tableImages.end()) {
                        if (it->second.bound != nullptr) retireMapId(it->second.bound->id);
                        if (it->second.lineage != 0u) {
                            if (const auto lin = lineageLastId.find(it->second.lineage); lin != lineageLastId.end() && lin->second == it->first) lineageLastId.erase(lin);
                        }
                        batch.tables.push_back(std::move(it->second));
                        tableImages.erase(it);
                    }
                }
            }
            if (!batch.tables.empty()) {
                lastTableLineage = 0;
                lastTableEntry = nullptr;
                tableReaper().Enqueue(std::move(batch));
            }
            tableImagesSweepAt = std::max<std::size_t>(TableImagesBound, tableImages.size() + 128u);
        }
        const auto* surfaces = Resolve::Surfaces();
        const auto retirements = surfaces != nullptr ? surfaces->Retirements() : std::uint64_t{0};
        TableReaper::RetiredBatch retiredBatch;
        const auto releaseRetired = [&](TableImages& held) {
            held.retirements = retirements;
            bool released = false;
            for (std::size_t position = 0; position < held.records.size(); ++position) {
                if (held.records[position] == nullptr || !held.records[position]->retired) continue;
                if (keepsOverwrittenTableImages() && held.records[position]->handedToWrite) markOverwritten(held, position);
                retiredBatch.records.push_back(std::move(held.records[position]));
                if (position < held.owners.size() && held.owners[position] != nullptr) retiredBatch.owners.push_back(std::move(held.owners[position]));
                const auto block = position / TableImages::OwnerBlockSize;
                if (block < held.ownerBlocks.size() && held.ownerBlocks[block] != nullptr) retiredBatch.owners.push_back(std::move(held.ownerBlocks[block]));
                if (position < held.indexedRecords.size()) held.indexedRecords[position] = nullptr;
                released = true;
            }
            if (!released) return;
            held.retiredPositions.clear();
            held.retiredScanAll = true;
            if (held.bound != nullptr) {
                retireMapId(held.bound->id);
                retiredBatch.bounds.push_back(std::move(held.bound));
            }
            totals.tableImageEntriesDropped++;
        };
        const auto releaseRetiredAt = [&](TableImages& held, const Images::Surface* surface, std::size_t position) {
            held.retirements = retirements;
            if (position < held.records.size() && held.records[position].get() == surface) {
                if (keepsOverwrittenTableImages() && surface->handedToWrite) markOverwritten(held, position);
                retiredBatch.records.push_back(std::move(held.records[position]));
                if (position < held.owners.size() && held.owners[position] != nullptr) retiredBatch.owners.push_back(std::move(held.owners[position]));
                const auto block = position / TableImages::OwnerBlockSize;
                if (block < held.ownerBlocks.size() && held.ownerBlocks[block] != nullptr) retiredBatch.owners.push_back(std::move(held.ownerBlocks[block]));
                if (position < held.indexedRecords.size()) held.indexedRecords[position] = nullptr;
                if (!held.retiredScanAll) held.retiredPositions.push_back(position);
                if (held.bound != nullptr) {
                    retireMapId(held.bound->id);
                    retiredBatch.bounds.push_back(std::move(held.bound));
                }
                totals.tableImageEntriesDropped++;
            }
        };
        static const bool sweepsEveryChange = std::getenv("APS5_RECODE_TABLE_RETIREMENTS_EVERY_DRAW") != nullptr;
        static const bool sweepsAll = sweepsEveryChange || std::getenv("APS5_RECODE_TABLE_RETIREMENTS_SWEEP") != nullptr;
        if (!sweepsAll && surfaces != nullptr) {
            if (retirements != retiredCursor) {
                retiredScratch.clear();
                if (!surfaces->RetiredSince(retiredCursor, retiredScratch)) {
                    for (auto& [lineage, held] : tableImages) releaseRetired(held);
                    totals.tableRetirementFullSweeps++;
                } else {
                    for (const auto* surface : retiredScratch) {
                        const auto found = recordTables.find(surface);
                        if (found == recordTables.end()) continue;
                        for (const auto& [lineage, position] : found->second) {
                            if (const auto held = tableImages.find(lineage); held != tableImages.end()) releaseRetiredAt(held->second, surface, position);
                        }
                        recordTables.erase(found);
                    }
                }
            }
        } else if (const auto now = TickClock::now(); retirements != tableRetirements && (sweepsEveryChange || now - tableRetirementSweep >= TableRetirementSweepInterval)) {
            tableRetirements = retirements;
            tableRetirementSweep = now;
            for (auto& [lineage, held] : tableImages) {
                if (held.retirements != retirements) releaseRetired(held);
            }
        }
        if (keepsOverwrittenTableImages() && surfaces != nullptr && !overwrittenWaiting.empty() && surfaces->Creations() != createdCursor) {
            createdScratch.clear();
            const auto wake = [&](TableImages& held) {
                if (held.bound != nullptr) {
                    retireMapId(held.bound->id);
                    retiredBatch.bounds.push_back(std::move(held.bound));
                }
            };
            if (!surfaces->CreatedSince(createdCursor, createdScratch)) {
                for (auto& [lineage, held] : tableImages) {
                    if (held.overwritten.empty()) continue;
                    held.retiredScanAll = true;
                    held.retiredPositions.clear();
                    wake(held);
                }
                overwrittenWaiting.clear();
            } else {
                for (const auto address : createdScratch) {
                    const auto found = overwrittenWaiting.find(address);
                    if (found == overwrittenWaiting.end()) continue;
                    for (const auto& [lineage, position] : found->second) {
                        const auto held = tableImages.find(lineage);
                        if (held == tableImages.end() || position >= held->second.overwritten.size() || held->second.overwritten[position] == 0u) continue;
                        if (!held->second.retiredScanAll) held->second.retiredPositions.push_back(position);
                        wake(held->second);
                        totals.tableOverwrittenWoken++;
                    }
                    overwrittenWaiting.erase(found);
                }
            }
        }
        const std::uint64_t tableKey = base->id != 0u ? base->id : base->lineage;
        TableImages* entryPtr = (tableKey != 0u && tableKey == lastTableLineage) ? lastTableEntry : nullptr;
        bool seededFromPred = false;
        if (entryPtr == nullptr) {
            auto found = tableImages.find(tableKey);
            if (found == tableImages.end() && base->lineage != 0u) {
                if (const auto linIt = lineageLastId.find(base->lineage); linIt != lineageLastId.end() && linIt->second != tableKey) {
                    const auto predKey = linIt->second;
                    if (const auto predIt = tableImages.find(predKey); predIt != tableImages.end() && !predIt->second.elements.empty()) {
                        if (predIt->second.base.expired()) {
                            TableImages stolen = std::move(predIt->second);
                            if (stolen.bound != nullptr) {
                                retireMapId(stolen.bound->id);
                                retiredBatch.bounds.push_back(std::move(stolen.bound));
                            }
                            if (!sweepsAll) {
                                for (std::size_t pos = 0; pos < stolen.indexedRecords.size(); ++pos) {
                                    const auto* surface = stolen.indexedRecords[pos];
                                    if (surface == nullptr) continue;
                                    if (const auto rt = recordTables.find(surface); rt != recordTables.end()) {
                                        for (auto& [k, p] : rt->second) {
                                            if (k == predKey && p == pos) k = tableKey;
                                        }
                                    }
                                }
                            }
                            stolen.overwritten.clear();
                            tableImages.erase(predIt);
                            found = tableImages.emplace(tableKey, std::move(stolen)).first;
                        } else {
                            auto& pred = predIt->second;
                            if (pred.retirements != retirements) releaseRetired(pred);
                            TableImages seeded;
                            seeded.lineage = base->lineage;
                            seeded.depths = pred.depths;
                            seeded.sharedStamp = pred.sharedStamp;
                            seeded.imagesStamp = pred.imagesStamp;
                            seeded.retirements = pred.retirements;
                            seeded.index = pred.index;
                            seeded.elements = pred.elements;
                            seeded.slots = pred.slots;
                            seeded.memory = pred.memory;
                            seeded.owners = pred.owners;
                            seeded.records = pred.records;
                            seeded.indexedRecords.assign(pred.records.size(), nullptr);
                            seeded.depthPositions = pred.depthPositions;
                            seeded.hasUnowned = pred.hasUnowned;
                            found = tableImages.emplace(tableKey, std::move(seeded)).first;
                            seededFromPred = true;
                        }
                    }
                }
            }
            if (found == tableImages.end()) found = tableImages.emplace(tableKey, TableImages{}).first;
            entryPtr = &found->second;
            entryPtr->lineage = base->lineage;
            if (base->lineage != 0u) lineageLastId[base->lineage] = tableKey;
            lastTableLineage = tableKey;
            lastTableEntry = entryPtr;
        }
        auto& entry = *entryPtr;
        entry.lastUse = ++tableImagesClock;
        if (!sweepsAll && surfaces != nullptr) entry.retirements = retirements;
        else if (entry.retirements != retirements) releaseRetired(entry);
        if (!retiredBatch.records.empty() || !retiredBatch.owners.empty() || !retiredBatch.bounds.empty() || !retiredBatch.tables.empty()) {
            tableReaper().Enqueue(std::move(retiredBatch));
        }
        if (splitTimers) {
            totals.tableSplit[0] += elapsed(tMark);
            tMark = TickClock::now();
        }
        static const bool refinesDepth = std::getenv("APS5_RECODE_TABLE_DEPTH_WHOLE") == nullptr;
        const bool emptyEntry = entry.bound == nullptr && entry.elements.empty();
        const bool depthsMoved = entry.depths != depthGeneration;
        const bool fresh = emptyEntry || (depthsMoved && !refinesDepth);
        if (fresh && emptyEntry) totals.tableWholeNew++;
        else if (fresh) totals.tableWholeDepth++;
        const bool rebased = !fresh && (entry.basePtr != base.get() || (entry.base.expired() ? entry.base.lock() != base : false));
        auto& stale = staleScratch;
        bool staleInit = false;
        bool anyStale = false;
        const auto markStale = [&](std::size_t position) {
            if (!staleInit) {
                stale.assign(entry.elements.size(), false);
                staleInit = true;
            }
            stale[position] = true;
            anyStale = true;
        };
        if (!fresh && depthsMoved) {
            totals.tableDepthRefreshes++;
            ensureDepthSnapshot(depthGeneration);
            const auto count = std::min({entry.elements.size(), entry.memory.size(), entry.owners.size(), entry.records.size()});
            for (const auto position : entry.depthPositions) {
                if (position >= count) continue;
                const auto& span = entry.memory[position];
                if (span.bytes == 0u) continue;
                const Images::DepthRecord* depth = nullptr;
                for (const auto& candidate : depthSnapshotScratch) {
                    if (candidate.address == span.address || (candidate.stencilAddress != 0u && candidate.stencilAddress == span.address)) {
                        depth = candidate.record;
                        break;
                    }
                }
                const bool wasDepth = entry.records[position] == nullptr && entry.owners[position] != nullptr;
                if ((depth != nullptr) == wasDepth && (depth == nullptr || entry.owners[position].get() == depth)) continue;
                markStale(position);
                totals.tableDepthRebinds++;
            }
            for (const auto& candidate : depthSnapshotScratch) {
                depthQueryScratch.clear();
                entry.index.AtAddress(candidate.address, depthQueryScratch);
                if (candidate.stencilAddress != 0u && candidate.stencilAddress != candidate.address) entry.index.AtAddress(candidate.stencilAddress, depthQueryScratch);
                for (const auto position : depthQueryScratch) {
                    if (position >= count) continue;
                    if (staleInit && stale[position]) continue;
                    const bool wasDepth = entry.records[position] == nullptr && entry.owners[position] != nullptr;
                    if (wasDepth && entry.owners[position].get() == candidate.record) continue;
                    markStale(position);
                    totals.tableDepthRebinds++;
                }
            }
            if (!anyStale) entry.depths = depthGeneration;
        }
        if (!fresh && Images::DepthOptimalLayoutEnabled() && !entry.depthPositions.empty() && (entry.feedbackDepth != feedbackDepthAddress || entry.feedbackStencil != feedbackStencilAddress)) {
            const auto count = std::min({entry.elements.size(), entry.memory.size(), entry.owners.size(), entry.records.size()});
            for (const auto position : entry.depthPositions) {
                if (position >= count) continue;
                const auto addr = entry.memory[position].address;
                if (addr == 0u) continue;
                const bool wasFeedback = (entry.feedbackDepth != 0u && addr == entry.feedbackDepth) || (entry.feedbackStencil != 0u && addr == entry.feedbackStencil);
                const bool nowFeedback = (feedbackDepthAddress != 0u && addr == feedbackDepthAddress) || (feedbackStencilAddress != 0u && addr == feedbackStencilAddress);
                if (wasFeedback != nowFeedback) markStale(position);
            }
            if (!anyStale) {
                entry.feedbackDepth = feedbackDepthAddress;
                entry.feedbackStencil = feedbackStencilAddress;
            }
        }
        if (!fresh && entry.bound == nullptr) {
            const auto count = std::min({entry.elements.size(), entry.records.size(), entry.owners.size()});
            if (!entry.retiredScanAll && !entry.retiredPositions.empty()) {
                for (const auto position : entry.retiredPositions) {
                    if (position >= count || entry.records[position] != nullptr || entry.owners[position] != nullptr) continue;
                    markStale(position);
                    totals.tableImageStaleUnbound++;
                }
            } else {
                for (std::size_t position = 0; position < count; ++position) {
                    if (entry.records[position] != nullptr || entry.owners[position] != nullptr) continue;
                    markStale(position);
                    totals.tableImageStaleUnbound++;
                }
            }
            entry.retiredPositions.clear();
            entry.retiredScanAll = false;
            anyStale = true;
        }
        auto& touched = touchedScratch;
        touched.clear();
        const bool checkImages = entry.hasUnowned && entry.imagesStamp != imagesStamp;
        if (!fresh && (entry.sharedStamp != sharedStamp || checkImages)) entry.index.Changed(Events::Shared(), entry.sharedStamp, Events::Images(), checkImages ? entry.imagesStamp : imagesStamp, touched, elementCandidatesScratch);
        if (!touched.empty()) {
            auto* table = Resolve::Surfaces();
            bool refreshed = false;
            for (const auto position : touched) {
                const auto& record = entry.records[position];
                if (record == nullptr && entry.owners[position] != nullptr) {
                    totals.tableImageDepthKept++;
                    continue;
                }
                if (record == nullptr && position < entry.overwritten.size() && entry.overwritten[position] != 0u) {
                    totals.tableOverwrittenSkipped++;
                    continue;
                }
                if (record != nullptr && !record->retired && table != nullptr) {
                    if (refreshesRecords() && !record->gpuNewer && !record->mirrorStale && table->RefreshIfChanged(record)) {
                        totals.recordsRefreshed++;
                        refreshed = true;
                    }
                    totals.tableImageRefreshes++;
                    continue;
                }
                if (record != nullptr) totals.tableImageRetired++;
                markStale(position);
                totals.tableImageStaleTouched++;
            }
            if (refreshed && context.recorder != nullptr) drainSurfaces(context, *context.recorder);
        }
        entry.sharedStamp = sharedStamp;
        entry.imagesStamp = imagesStamp;
        if (!fresh && !rebased && !anyStale) {
            if (splitTimers) totals.tableSplit[1] += elapsed(tMark);
            totals.tableImageHits++;
            if (dumpsSampledEnabled() && dumpsSampled(Downgrades::ProgramHash(stage.program.codeAddress))) {
                for (const auto& record : entry.records) {
                    if (record == nullptr) continue;
                    if (context.recorder != nullptr) maybeDumpSampled(context, *context.recorder, record, Downgrades::ProgramHash(stage.program.codeAddress));
                    else if (pendingSampledDumps.size() < 64u) pendingSampledDumps.emplace_back(record, Downgrades::ProgramHash(stage.program.codeAddress));
                }
            }
            outTableMap = entry.bound;
            noteTableStorage(context, entry);
            return true;
        }
        if (splitTimers) {
            totals.tableSplit[1] += elapsed(tMark);
            tMark = TickClock::now();
        }
        auto& rebind = rebindScratch;
        rebind.clear();
        bool inPlaceRebase = false;
        bool needsIndexBuild = fresh;
        TableReaper::RetiredBatch ownerBlockRetired;
        const auto retireOwnerBlockAt = [&](std::size_t position) {
            const auto block = position / TableImages::OwnerBlockSize;
            if (block < entry.ownerBlocks.size() && entry.ownerBlocks[block] != nullptr) {
                ownerBlockRetired.owners.push_back(std::move(entry.ownerBlocks[block]));
            }
        };
        if (rebased) {
            const auto common = std::min(entry.elements.size(), base->deferred.size());
            inPlaceRebase = true;
            for (std::size_t position = 0; position < common; ++position) {
                if (entry.elements[position].index != base->deferred[position].index) {
                    inPlaceRebase = false;
                    break;
                }
            }
        }
        if (inPlaceRebase) {
            totals.tableImageRebased++;
            const auto oldCount = entry.elements.size();
            const auto count = base->deferred.size();
            const auto common = std::min(oldCount, count);
            if (count != oldCount) needsIndexBuild = true;
            if (!entry.overwritten.empty()) entry.overwritten.resize(count, 0u);
            if (count < oldCount) {
                for (std::size_t position = count; position < oldCount; ++position) {
                    if (position < entry.owners.size() && entry.owners[position] != nullptr) ownerBlockRetired.owners.push_back(std::move(entry.owners[position]));
                    if (position < entry.records.size() && entry.records[position] != nullptr) ownerBlockRetired.records.push_back(std::move(entry.records[position]));
                    retireOwnerBlockAt(position);
                }
                std::erase_if(entry.depthPositions, [&](std::size_t pos) { return pos >= count; });
                entry.slots.resize(count);
                entry.memory.resize(count);
                entry.owners.resize(count);
                entry.records.resize(count);
                entry.indexedRecords.resize(count);
            } else if (count > oldCount) {
                entry.slots.resize(count, 0u);
                entry.memory.resize(count);
                entry.owners.resize(count);
                entry.records.resize(count);
                entry.indexedRecords.resize(count, nullptr);
            }
            entry.storagePositions.clear();
            for (std::size_t position = 0; position < count; ++position) {
                if ((base->deferred[position].request.flags & Heap::RequestFlag::Storage) != 0u) entry.storagePositions.push_back(position);
            }
            for (std::size_t position = 0; position < common; ++position) {
                const auto& element = base->deferred[position];
                if ((!staleInit || !stale[position]) && sameRequest(entry.elements[position].request, element.request)) {
                    totals.tableImageRebasedKept++;
                    continue;
                }
                if (entry.owners[position] != nullptr) ownerBlockRetired.owners.push_back(std::move(entry.owners[position]));
                if (entry.records[position] != nullptr) ownerBlockRetired.records.push_back(std::move(entry.records[position]));
                retireOwnerBlockAt(position);
                entry.indexedRecords[position] = nullptr;
                if (position < entry.overwritten.size()) entry.overwritten[position] = 0u;
                totals.tableImageRebasedChanged++;
                rebind.push_back(position);
            }
            for (std::size_t position = common; position < count; ++position) {
                totals.tableImageRebasedChanged++;
                rebind.push_back(position);
            }
            entry.elements = base->deferred;
            entry.base = base;
            entry.basePtr = base.get();
            entry.retiredPositions.clear();
            entry.retiredScanAll = false;
        } else if (fresh || rebased) {
            needsIndexBuild = true;
            if (rebased) totals.tableImageRebased++;
            std::size_t rebaseMask = 0u;
            if (rebased) {
                std::size_t cap = 16u;
                const auto minCap = std::max<std::size_t>(16u, entry.elements.size() * 2u);
                while (cap < minCap) cap <<= 1u;
                rebaseMapScratch.assign(cap, {RebaseEmptyKey, 0u});
                rebaseMask = cap - 1u;
                for (std::size_t position = 0; position < entry.elements.size(); ++position) {
                    const auto key = entry.elements[position].index;
                    if (key == RebaseEmptyKey) continue;
                    auto slot = static_cast<std::size_t>(key * 2654435761u) & rebaseMask;
                    while (rebaseMapScratch[slot].first != RebaseEmptyKey && rebaseMapScratch[slot].first != key) {
                        slot = (slot + 1u) & rebaseMask;
                    }
                    if (rebaseMapScratch[slot].first == RebaseEmptyKey) rebaseMapScratch[slot] = {key, position};
                }
            }
            const auto findPrevious = [&](std::uint32_t key) -> std::size_t {
                if (!rebased || key == RebaseEmptyKey) return ~std::size_t{0};
                auto slot = static_cast<std::size_t>(key * 2654435761u) & rebaseMask;
                while (rebaseMapScratch[slot].first != RebaseEmptyKey) {
                    if (rebaseMapScratch[slot].first == key) return rebaseMapScratch[slot].second;
                    slot = (slot + 1u) & rebaseMask;
                }
                return ~std::size_t{0};
            };
            const auto count = base->deferred.size();
            std::vector<std::uint32_t> slots(count, 0u);
            std::vector<Heap::Span> memory(count);
            std::vector<std::shared_ptr<const void>> owners(count);
            std::vector<std::shared_ptr<Images::Surface>> records(count);
            std::vector<const Images::Surface*> indexedRecords(count, nullptr);
            entry.storagePositions.clear();
            for (std::size_t position = 0; position < count; ++position) {
                const auto& element = base->deferred[position];
                if ((element.request.flags & Heap::RequestFlag::Storage) != 0u) entry.storagePositions.push_back(position);
                const auto prevPos = findPrevious(element.index);
                if (prevPos != ~std::size_t{0} && (!staleInit || !stale[prevPos]) && sameRequest(entry.elements[prevPos].request, element.request)) {
                    slots[position] = entry.slots[prevPos];
                    memory[position] = entry.memory[prevPos];
                    owners[position] = std::move(entry.owners[prevPos]);
                    records[position] = std::move(entry.records[prevPos]);
                    if (prevPos == position && prevPos < entry.indexedRecords.size()) {
                        indexedRecords[position] = entry.indexedRecords[prevPos];
                    } else if (!sweepsAll && records[position] != nullptr) {
                        const auto* surface = records[position].get();
                        indexedRecords[position] = surface;
                        recordTables[surface].emplace_back(tableKey, position);
                    }
                    totals.tableImageRebasedKept++;
                    continue;
                }
                if (rebased) totals.tableImageRebasedChanged++;
                rebind.push_back(position);
            }
            entry.elements = base->deferred;
            entry.slots = std::move(slots);
            entry.memory = std::move(memory);
            entry.overwritten.clear();
            if (!entry.owners.empty() || !entry.records.empty() || !entry.ownerBlocks.empty()) {
                TableReaper::RetiredBatch batch;
                batch.owners = std::move(entry.owners);
                batch.records = std::move(entry.records);
                for (auto& block : entry.ownerBlocks) {
                    if (block != nullptr) batch.owners.push_back(std::move(block));
                }
                entry.ownerBlocks.clear();
                tableReaper().Enqueue(std::move(batch));
            }
            entry.owners = std::move(owners);
            entry.records = std::move(records);
            entry.indexedRecords = std::move(indexedRecords);
            entry.base = base;
            entry.basePtr = base.get();
            entry.retiredPositions.clear();
            entry.retiredScanAll = false;
            if (fresh) totals.tableImageWhole++;
        } else if (staleInit) {
            for (std::size_t position = 0; position < stale.size(); ++position) {
                if (stale[position]) rebind.push_back(position);
            }
        }
        if (splitTimers) totals.rebindSub[0] += elapsed(tMark);
        SampledHoist hoist;
        if (!rebind.empty()) {
            if (planned.tape && runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Images);
            hoist.table = Resolve::Surfaces();
            hoist.memoizes = memoizesSampled() && targetTraceList().empty() && !Downgrades::Watching();
            hoist.refreshes = refreshesRecords();
            hoist.hasSampledHooks = sourcesOfProgram() != 0u || dumpsSampledEnabled() || nanCensus().draws != 0u || frameCapture().ops != 0u;
            hoist.anyMetadataClears = metadataClears != nullptr && metadataClears->AnyPending();
            hoist.depthGeneration = depthGeneration;
            hoist.currentFrame = ResidencyService::Get().Frame();
            hoist.currentShared = sharedStamp;
            hoist.currentHeap = Resolve::HeapDevice();
            hoist.batchSerial = context.recorder != nullptr ? context.recorder->OpenBatchSerial() : 0u;
            hoist.deferDrain = true;
        }
        auto& refusedImage = lastRefusedImage();
        bool memoryChanged = false;
        bool anyOverrideChanged = fresh || rebased || entry.bound == nullptr;
        bool anyOwnerChanged = fresh || rebased || entry.bound == nullptr;
        const bool prevReportsStores = entry.reportsStores;
        auto promotionsBefore = totals.surfacesPromoted;
        const auto absorbPromotedPositions = [&](std::size_t currentPosition) {
            if (totals.surfacesPromoted == promotionsBefore) return;
            promotionsBefore = totals.surfacesPromoted;
            anyOverrideChanged = true;
            anyOwnerChanged = true;
            if (!entry.retiredPositions.empty()) {
                for (const auto pos : entry.retiredPositions) {
                    if (pos < entry.elements.size() && pos != currentPosition && entry.records[pos] == nullptr && entry.owners[pos] == nullptr) {
                        rebind.push_back(pos);
                    }
                }
                entry.retiredPositions.clear();
            }
        };
        for (std::size_t rebindIndex = 0; rebindIndex < rebind.size(); ++rebindIndex) {
            const auto position = rebind[rebindIndex];
            const auto& deferred = entry.elements[position];
            if (!refusedImage.empty()) refusedImage.clear();
            const auto prevMemory = entry.memory[position];
            const auto prevSlot = entry.slots[position];
            const auto* prevOwner = entry.owners[position].get();
            const bool prevRecordNull = entry.records[position] == nullptr;
            if ((deferred.request.flags & Heap::RequestFlag::Storage) != 0u) {
                if (context.recorder != nullptr && hoist.table != nullptr && hoist.table->HasWork()) drainSurfaces(context, *context.recorder);
                const auto storageMark = splitTimers ? TickClock::now() : TickClock::time_point{};
                auto record = ownedStorage(context, deferred.request, entry.slots[position], stage.program.codeAddress, nullptr, nullptr, &hoist);
                if (splitTimers) totals.rebindSub[3] += elapsed(storageMark);
                if (record == nullptr && tableStoresReported(*base)) {
                    const auto why = "table storage element without a record (" + (refusedImage.empty() ? std::string("not held") : refusedImage) + "): a store to it faults";
                    noteImage(stage, Downgrades::Kind::TableStorageRejected, deferred.index, deferred.request, why.c_str());
                    if (entry.memory[position].bytes != 0u) memoryChanged = true;
                    entry.slots[position] = 0u;
                    entry.memory[position] = {};
                    retireOwnerBlockAt(position);
                    entry.owners[position].reset();
                    entry.records[position].reset();
                    if (prevSlot != 0u || !prevRecordNull) anyOverrideChanged = true;
                    if (prevOwner != nullptr) anyOwnerChanged = true;
                    absorbPromotedPositions(position);
                    continue;
                }
                if (record == nullptr) {
                    if (entry.bound != nullptr) retireMapId(entry.bound->id);
                    entry.bound.reset();
                    const auto why = "table storage image without a record (" + (refusedImage.empty() ? std::string("not held") : refusedImage) + ")";
                    noteImage(stage, Downgrades::Kind::UpstreamStorage, deferred.index, deferred.request, why.c_str());
                    reason = why;
                    return false;
                }
                entry.memory[position] = {record->key.address, record->key.bytes};
                if (entry.memory[position].address != prevMemory.address || entry.memory[position].bytes != prevMemory.bytes) memoryChanged = true;
                if (entry.slots[position] != prevSlot || prevRecordNull) anyOverrideChanged = true;
                if (record->device.get() != prevOwner) {
                    retireOwnerBlockAt(position);
                    anyOwnerChanged = true;
                }
                entry.owners[position] = record->device;
                entry.records[position] = std::move(record);
                absorbPromotedPositions(position);
                continue;
            }
            const auto slotMark = splitTimers ? TickClock::now() : TickClock::time_point{};
            const auto hitsBefore = totals.sampledMemoHits;
            std::uint64_t keptAddress = 0;
            bool kept = position < entry.overwritten.size() && entry.overwritten[position] != 0u && keepsOverwritten(deferred.request, hoist.table, entry.overwritten[position], keptAddress);
            const bool memoHit = !kept && trySampledMemoHit(context, stage.program, deferred, entry.slots[position], &entry.owners[position], &entry.records[position], &hoist, nullptr, feedbackDepthAddress, feedbackStencilAddress);
            std::optional<Images::ImageKey> decodedKey;
            const Images::ImageKey* decodedPtr = nullptr;
            if (!kept && !memoHit && !overwrittenShapes.empty()) {
                std::string keyWhy;
                decodedKey = Images::KeyOf(deferred.request.words, keyWhy);
                if (decodedKey.has_value()) {
                    decodedPtr = &*decodedKey;
                    if (overwrittenShapeKept(deferred.request, hoist.table, keptAddress, decodedPtr)) {
                        kept = true;
                        if (entry.overwritten.size() < entry.records.size()) entry.overwritten.resize(entry.records.size(), 0u);
                        if (position < entry.overwritten.size()) entry.overwritten[position] = 1u;
                    }
                }
            }
            if (kept) {
                if (overwrittenWaiting.size() >= 262144u) overwrittenWaiting.clear();
                overwrittenWaiting[keptAddress].emplace_back(tableKey, static_cast<std::uint32_t>(position));
                entry.slots[position] = 0u;
                if (entry.owners[position] != nullptr) ownerBlockRetired.owners.push_back(std::move(entry.owners[position]));
                if (entry.records[position] != nullptr) ownerBlockRetired.records.push_back(std::move(entry.records[position]));
                entry.owners[position].reset();
                entry.records[position].reset();
                totals.tableOverwrittenKept++;
            }
            const bool slotOk = kept || memoHit || ownedSampledSlot(context, stage.program, deferred, entry.slots[position], &entry.owners[position], &entry.records[position], &hoist, true, false, decodedPtr, nullptr, feedbackDepthAddress, feedbackStencilAddress);
            if (splitTimers) totals.rebindSub[totals.sampledMemoHits != hitsBefore ? 1 : 2] += elapsed(slotMark);
            if (!slotOk) {
                if (entry.bound != nullptr) retireMapId(entry.bound->id);
                entry.bound.reset();
                const auto why = "table image without a record (" + (refusedImage.empty() ? std::string(Resolve::Surfaces() == nullptr ? "no surface table" : "not held") : refusedImage) + ")";
                noteImage(stage, Downgrades::Kind::UpstreamSampled, deferred.index, deferred.request, why.c_str());
                reason = why;
                return false;
            }
            if (entry.slots[position] != prevSlot) anyOverrideChanged = true;
            if (entry.owners[position].get() != prevOwner) {
                retireOwnerBlockAt(position);
                anyOwnerChanged = true;
            }
            if (entry.records[position] != nullptr) {
                entry.memory[position] = {entry.records[position]->key.address, entry.records[position]->key.bytes};
            } else {
                try {
                    const auto resource = Graphics::DecodeTextureResource(deferred.request.words);
                    entry.memory[position] = {resource.baseAddress, Graphics::SurfaceGuestBytes(resource)};
                } catch (const std::exception&) {
                    entry.memory[position] = {};
                }
            }
            if (entry.memory[position].address != prevMemory.address || entry.memory[position].bytes != prevMemory.bytes) memoryChanged = true;
            absorbPromotedPositions(position);
        }
        if (context.recorder != nullptr && hoist.table != nullptr && hoist.table->HasWork()) drainSurfaces(context, *context.recorder);
        if (splitTimers) {
            totals.tableSplit[2] += elapsed(tMark);
            tMark = TickClock::now();
        }
        if (fresh || (rebased && !inPlaceRebase)) {
            entry.depthPositions.clear();
            const auto depthCount = std::min(entry.records.size(), entry.owners.size());
            for (std::size_t position = 0; position < depthCount; ++position) {
                if (entry.records[position] == nullptr && entry.owners[position] != nullptr) entry.depthPositions.push_back(position);
            }
        } else if (!rebind.empty()) {
            for (const auto position : rebind) {
                const bool isDepth = position < entry.records.size() && position < entry.owners.size() && entry.records[position] == nullptr && entry.owners[position] != nullptr;
                const auto found = std::ranges::find(entry.depthPositions, position);
                if (isDepth) {
                    if (found == entry.depthPositions.end()) entry.depthPositions.push_back(position);
                } else if (found != entry.depthPositions.end()) {
                    entry.depthPositions.erase(found);
                }
            }
        }
        if (!sweepsAll) {
            if (entry.indexedRecords.size() < entry.records.size()) entry.indexedRecords.resize(entry.records.size(), nullptr);
            if (seededFromPred) {
                for (std::size_t position = 0; position < entry.records.size(); ++position) {
                    const auto* surface = entry.records[position].get();
                    if (surface == nullptr || entry.indexedRecords[position] == surface) continue;
                    entry.indexedRecords[position] = surface;
                    recordTables[surface].emplace_back(tableKey, position);
                }
            } else {
                for (const auto position : rebind) {
                    if (position >= entry.records.size()) continue;
                    const auto* surface = entry.records[position].get();
                    if (surface == nullptr || entry.indexedRecords[position] == surface) continue;
                    entry.indexedRecords[position] = surface;
                    recordTables[surface].emplace_back(tableKey, position);
                }
            }
        }
        entry.reportsStores = std::ranges::any_of(entry.storagePositions, [&](std::size_t position) { return position < entry.records.size() && entry.records[position] == nullptr; });
        if (entry.reportsStores != prevReportsStores) anyOverrideChanged = true;
        if (needsIndexBuild) entry.index.Build(entry.memory);
        else if (memoryChanged) entry.index.Update(entry.memory, rebind);
        const auto ownCount = std::min({entry.memory.size(), entry.records.size(), entry.owners.size()});
        if (!fresh && !rebased && !entry.hasUnowned) {
            for (const auto position : rebind) {
                if (position < ownCount && entry.memory[position].bytes != 0u && entry.records[position] == nullptr && entry.owners[position] == nullptr) {
                    entry.hasUnowned = true;
                    break;
                }
            }
        } else {
            entry.hasUnowned = false;
            for (std::size_t position = 0; position < ownCount; ++position) {
                if (entry.memory[position].bytes != 0u && entry.records[position] == nullptr && entry.owners[position] == nullptr) {
                    entry.hasUnowned = true;
                    break;
                }
            }
        }
        entry.depths = Images::DepthRecordsOn() ? Images::Depths().Generation() : std::uint64_t{0};
        entry.feedbackDepth = feedbackDepthAddress;
        entry.feedbackStencil = feedbackStencilAddress;
        if (!anyOverrideChanged && !anyOwnerChanged && entry.bound != nullptr) {
            if (!ownerBlockRetired.owners.empty() || !ownerBlockRetired.records.empty() || ownerBlockRetired.bound != nullptr) {
                tableReaper().Enqueue(std::move(ownerBlockRetired));
            }
            outTableMap = entry.bound;
            totals.tableImageBinds += rebind.size();
            noteTableStorage(context, entry);
            if (splitTimers) totals.tableSplit[3] += elapsed(tMark);
            return true;
        }
        auto bound = std::make_shared<Tables::Mirror>();
        bound->id = (!anyOverrideChanged && entry.bound != nullptr) ? entry.bound->id : nextTableImagesId++;
        bound->lineage = base->lineage;
        bound->slotBase = base->slotBase;
        static const bool copiesMaps = std::getenv("APS5_RECODE_TABLE_MAP_COPY") != nullptr;
        if (copiesMaps) {
            bound->map = base->source != nullptr ? base->source->map : base->map;
            for (const auto& [position, slot] : base->overrides) bound->map[position] = slot;
            for (std::size_t position = 0; position < entry.elements.size(); ++position) bound->map[base->slotBase + entry.elements[position].index] = entry.slots[position];
            for (const auto position : entry.storagePositions) {
                if (position < entry.records.size() && entry.records[position] == nullptr) bound->map[bound->map[ShaderRecompiler::ImageTableAbi::HeaderElementFaults] + entry.elements[position].index] = rejectedStorageElement();
            }
            if (entry.reportsStores) bound->map[ShaderRecompiler::ImageTableAbi::HeaderVersion] |= ShaderRecompiler::ImageTableAbi::StoreNoteFlag;
            bound->owners = base->owners;
        } else {
            bound->source = base->source != nullptr ? base->source : base;
            if (base->source != nullptr) {
                bound->overrides = base->overrides;
                bound->owners = base->owners;
            }
            bound->overrides.reserve(bound->overrides.size() + entry.elements.size());
            for (std::size_t position = 0; position < entry.elements.size(); ++position) bound->overrides.emplace_back(base->slotBase + entry.elements[position].index, entry.slots[position]);
            for (const auto position : entry.storagePositions) {
                if (position < entry.records.size() && entry.records[position] == nullptr) bound->overrides.emplace_back(bound->source->map[ShaderRecompiler::ImageTableAbi::HeaderElementFaults] + entry.elements[position].index, rejectedStorageElement());
            }
            if (entry.reportsStores) bound->overrides.emplace_back(ShaderRecompiler::ImageTableAbi::HeaderVersion, bound->source->map[ShaderRecompiler::ImageTableAbi::HeaderVersion] | ShaderRecompiler::ImageTableAbi::StoreNoteFlag);
        }
        const auto blockCount = (entry.owners.size() + TableImages::OwnerBlockSize - 1u) / TableImages::OwnerBlockSize;
        if (entry.ownerBlocks.size() > blockCount) {
            for (std::size_t b = blockCount; b < entry.ownerBlocks.size(); ++b) {
                if (entry.ownerBlocks[b] != nullptr) ownerBlockRetired.owners.push_back(std::move(entry.ownerBlocks[b]));
            }
        }
        entry.ownerBlocks.resize(blockCount);
        bound->owners.reserve(bound->owners.size() + blockCount);
        for (std::size_t b = 0; b < blockCount; ++b) {
            if (entry.ownerBlocks[b] == nullptr) {
                const auto beginPos = b * TableImages::OwnerBlockSize;
                const auto endPos = std::min(beginPos + TableImages::OwnerBlockSize, entry.owners.size());
                std::vector<std::shared_ptr<const void>> blockOwners;
                blockOwners.reserve(endPos - beginPos);
                for (std::size_t p = beginPos; p < endPos; ++p) {
                    if (entry.owners[p] != nullptr) blockOwners.push_back(entry.owners[p]);
                }
                if (!blockOwners.empty()) {
                    entry.ownerBlocks[b] = std::make_shared<const std::vector<std::shared_ptr<const void>>>(std::move(blockOwners));
                }
            }
            if (entry.ownerBlocks[b] != nullptr) bound->owners.push_back(entry.ownerBlocks[b]);
        }
        if (entry.bound != nullptr) {
            if (entry.bound->id != bound->id) retireMapId(entry.bound->id);
            ownerBlockRetired.bound = std::move(entry.bound);
        }
        if (!ownerBlockRetired.owners.empty() || !ownerBlockRetired.records.empty() || ownerBlockRetired.bound != nullptr) {
            tableReaper().Enqueue(std::move(ownerBlockRetired));
        }
        entry.bound = bound;
        outTableMap = std::move(bound);
        totals.tableImageBuilds++;
        totals.tableImageBinds += rebind.size();
        noteTableStorage(context, entry);
        if (splitTimers) totals.tableSplit[3] += elapsed(tMark);
        return true;
    }

    void noteTableStorage(const Context& context, const TableImages& entry) {
        const bool reported = entry.reportsStores;
        for (const auto position : entry.storagePositions) {
            if (position >= entry.elements.size() || position >= entry.records.size()) continue;
            const auto& request = entry.elements[position].request;
            const auto& record = entry.records[position];
            if (record == nullptr) continue;
            const bool written = (request.flags & Heap::RequestFlag::Written) != 0u;
            if (context.recorder != nullptr) context.recorder->Keep(record);
            if (const auto* vulkan = dynamic_cast<const Images::VulkanSurface*>(record->device.get())) stageStorageImages.emplace_back(vulkan->Image(), written);
            if (written && !reported) writtenRecords.push_back(record);
        }
    }

    static bool sameRequest(const Heap::SlotRequest& left, const Heap::SlotRequest& right) {
        return left.kind == right.kind && left.flags == right.flags && left.words == right.words;
    }

    void noteStorageWrites(const Context& context, Graphics::Recorder& recorder, std::span<const std::shared_ptr<Graphics::StorageTexture>> written, std::uint64_t program = 0) {
        for (const auto& texture : written) {
            recorder.Keep(texture);
            texture->MarkDirty();
            static_cast<void>(Graphics::DepthSurfaceStoreBack(context, *texture));
            totals.storageWrites++;
        }
        if (!written.empty() || !writtenRecords.empty()) GuestMemory::BreakProofs();
        auto* surfaceTable = Resolve::Surfaces();
        for (const auto& record : writtenRecords) {
            const auto owner = Images::OwnerOf(*record);
            static_cast<void>(Events::GpuWrites().Note(record->key.address, record->key.bytes, owner));
            static_cast<void>(Events::Shared().Note(record->key.address, record->key.bytes, owner));
            if (surfaceTable != nullptr) markRecordWritten(recorder, *surfaceTable, *record);
            if (program != 0u && dumpsRecords()) maybeDumpRecord(context, recorder, record, program);
            totals.recordWrites++;
        }
    }

    void censusRecord(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, bool read = false) {
        const auto& census = nanCensus();
        const auto now = TickClock::now();
        if (!censusSizes().empty() && std::ranges::find(censusSizes(), std::pair<std::uint32_t, std::uint32_t>{record->key.width, record->key.height}) == censusSizes().end()) return;
        if (now - censusClock < std::chrono::seconds(census.seconds) || censusDraws >= census.draws) return;
        if (!read && !censusWriters().empty() && !Downgrades::ListedHash(censusWriters(), program)) return;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan != nullptr && vulkan->Compressed() && read && censusDraws < census.draws) {
            std::uint64_t nonzero = 0;
            std::uint64_t sampled = 0;
            std::array<std::uint64_t, 5> states{};
            for (std::uint64_t at = 0; at < record->key.bytes; at += PageBytes) states[std::min<std::size_t>(static_cast<std::size_t>(MemoryCore::Get().Pages().StateOf(record->key.address + at)), 4u)]++;
            if (const auto* view = static_cast<const std::byte*>(GuestMemory::OwnStoreTarget(record->key.address, static_cast<std::size_t>(record->key.bytes))); view != nullptr && (view != reinterpret_cast<const std::byte*>(record->key.address) || GuestMemory::Accessible(view, static_cast<std::size_t>(record->key.bytes)))) {
                for (std::uint64_t at = 0; at < record->key.bytes; at += 64u, ++sampled) nonzero += view[at] != std::byte{0} ? 1u : 0u;
                if (const auto& dump = censusDump(); censusDraws % 40u == 0u && censusDraws / 40u < dump.count) {
                    char name[160];
                    std::snprintf(name, sizeof(name), "\\census%04u-guest-p%016llx-%llx-%ux%u-mips%u-format%u.raw", censusDraws, static_cast<unsigned long long>(program), static_cast<unsigned long long>(record->key.address), record->key.width, record->key.height, record->key.mips, record->key.format);
                    const auto file = dump.directory + name;
                    if (auto* out = std::fopen(file.c_str(), "wb")) {
                        std::fwrite(view, 1, static_cast<std::size_t>(record->key.bytes), out);
                        std::fclose(out);
                    }
                }
            }
            std::fprintf(stderr, "[recode-nan-read] %u program %016llx reads compressed record 0x%llx+0x%llx %ux%u mips %u format %u: guest memory samples non-zero %llu of %llu, last written by %016llx%s, seeded %u mirror-stale %u, pages untracked %llu clean %llu dirty %llu gpu-owned %llu reserved %llu, changed coarse %d precise %d source %s stamp %llu serial %llu state %u\n", censusDraws++, static_cast<unsigned long long>(program), static_cast<unsigned long long>(record->key.address), static_cast<unsigned long long>(record->key.bytes), record->key.width, record->key.height, record->key.mips, record->key.format, static_cast<unsigned long long>(nonzero), static_cast<unsigned long long>(sampled), static_cast<unsigned long long>(record->lastWriter), record->gpuNewer ? " (GPU-newer)" : "", record->seeded ? 1u : 0u, record->mirrorStale ? 1u : 0u, static_cast<unsigned long long>(states[0]), static_cast<unsigned long long>(states[1]), static_cast<unsigned long long>(states[2]), static_cast<unsigned long long>(states[3]), static_cast<unsigned long long>(states[4]), Events::Shared().ChangedSince(record->key.address, record->key.bytes, record->stamp, Images::OwnerOf(*record)) ? 1 : 0, Events::Shared().ChangedSincePrecise(record->key.address, record->key.bytes, record->stamp, Images::OwnerOf(*record)) ? 1 : 0, [&] { const char* source = Events::Shared().SourceWithoutOwner(record->key.address, record->key.bytes, record->stamp); return source != nullptr ? source : "none"; }(), static_cast<unsigned long long>(record->stamp), static_cast<unsigned long long>(Events::Shared().Serial()), static_cast<unsigned>(record->state));
            return;
        }
        if (vulkan == nullptr || vulkan->Compressed()) return;
        const auto format = vulkan->Format();
        if (format != VK_FORMAT_R16G16B16A16_SFLOAT && format != VK_FORMAT_R32G32B32A32_SFLOAT && format != VK_FORMAT_R32G32_SFLOAT && format != VK_FORMAT_R32_SFLOAT && format != VK_FORMAT_R16G16_SFLOAT && format != VK_FORMAT_R16_SFLOAT && format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 && !read && censusDump().count == 0u && censusCrop() == 0u) return;
        const auto sequence = censusDraws++;
        const auto width = record->key.width;
        const auto height = record->key.height;
        const bool cropped = !read && censusCrop() != 0u && censusDump().count == 0u;
        const auto copyWidth = cropped ? std::min(width, censusCrop()) : width;
        const auto copyHeight = cropped ? std::min(height, censusCrop()) : height;
        const auto elementBytes = Graphics::BytesPerElement(vulkan->Resource().format);
        const bool volume = read && vulkan->Volume();
        const std::uint32_t layers = volume ? std::max(vulkan->Slices(0u), 1u) : read ? std::max(vulkan->Geometry().imageLayers, 1u) : 1u;
        const std::size_t layerBytes = static_cast<std::size_t>(copyWidth) * copyHeight * elementBytes;
        auto buffer = std::make_shared<Graphics::Buffer>(context, layerBytes * layers, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const auto commands = recorder.Commands();
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, volume ? 1u : layers};
        region.imageOffset = {static_cast<std::int32_t>((width - copyWidth) / 2u), static_cast<std::int32_t>((height - copyHeight) / 2u), 0};
        region.imageExtent = {copyWidth, copyHeight, volume ? layers : 1u};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, vulkan->Image(), VK_IMAGE_LAYOUT_GENERAL, buffer->Handle(), 1, &region);
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        recorder.Keep(buffer);
        const auto address = record->key.address;
        const auto mips = record->key.mips;
        const double censusSeconds = std::chrono::duration<double>(now - censusClock).count();
        std::uint64_t guestNonzero = 0;
        if (read) {
            if (const auto* view = static_cast<const std::byte*>(GuestMemory::OwnStoreTarget(address, static_cast<std::size_t>(record->key.bytes))); view != nullptr && view != reinterpret_cast<const std::byte*>(address)) {
                for (std::uint64_t at = 0; at < record->key.bytes; at += 64u) guestNonzero += view[at] != std::byte{0} ? 1u : 0u;
            }
        }
        const auto lastWriter = record->lastWriter;
        const bool gpuNewer = record->gpuNewer;
        const auto recordFormat = record->key.format;
        if (read) watchRecordEvent("census read", *record, program);
        std::string neighbours;
        if (read && lastWriter == 0u) {
            if (auto* table = Resolve::Surfaces(); table != nullptr) {
                std::uint32_t listed = 0;
                for (const auto& other : table->Overlapping(address, record->key.bytes)) {
                    if (other.get() == record.get()) continue;
                    if (listed++ == 6u) {
                        neighbours += " ...";
                        break;
                    }
                    char text[200];
                    std::snprintf(text, sizeof(text), " [0x%llx+0x%llx %ux%u fmt %u tile %u state %u%s%s writer %016llx]", static_cast<unsigned long long>(other->key.address), static_cast<unsigned long long>(other->key.bytes), other->key.width, other->key.height, other->key.format, other->key.tileMode, static_cast<unsigned>(other->state), other->retired ? " retired" : "", other->gpuNewer ? " gpu-newer" : "", static_cast<unsigned long long>(other->lastWriter));
                    neighbours += text;
                }
            }
            const auto* lastSource = Events::Shared().SourceWithoutOwner(address, record->key.bytes, 0u);
            char own[240];
            std::snprintf(own, sizeof(own), "; own tile %u seeded %u mirror-stale %u; memory last changed by owner %llu, ownerless source %s; overlapping", record->key.tileMode, record->seeded ? 1u : 0u, record->mirrorStale ? 1u : 0u, static_cast<unsigned long long>(Events::Shared().ChangedOwner(address, record->key.bytes, 0u)), lastSource != nullptr ? lastSource : "unknown");
            neighbours = own + (neighbours.empty() ? std::string(" none") : neighbours);
        }
        const auto recordBytes = record->key.bytes;
        recorder.OnComplete([buffer, sequence, program, address, width, height, mips, format, read, layers, layerBytes, guestNonzero, lastWriter, gpuNewer, recordFormat, neighbours, recordBytes, censusSeconds] {
            buffer->Invalidate();
            const auto bytes = buffer->Bytes();
            if (const auto& dump = censusDump(); sequence < dump.count) {
                char name[160];
                std::snprintf(name, sizeof(name), "\\census%04u-%s-p%016llx-record-%llx-L0-%ux%u-vk%u.raw", sequence, read ? "read" : "write", static_cast<unsigned long long>(program), static_cast<unsigned long long>(address), width, height, static_cast<unsigned>(format));
                const auto file = dump.directory + name;
                if (auto* out = std::fopen(file.c_str(), "wb")) {
                    std::fwrite(bytes.data(), 1, std::min(layerBytes, bytes.size()), out);
                    std::fclose(out);
                } else {
                    std::fprintf(stderr, "[recode-dump] cannot write %s\n", file.c_str());
                }
            }
            std::uint32_t filledLayers = 0;
            for (std::uint32_t layer = 0; layer < layers; ++layer) {
                const auto chunk = bytes.subspan(layer * layerBytes, std::min(layerBytes, bytes.size() - std::min(bytes.size(), layer * layerBytes)));
                if (std::ranges::any_of(chunk, [](std::byte value) { return value != std::byte{0}; })) ++filledLayers;
            }
            std::uint64_t bad = 0;
            std::uint64_t huge = 0;
            double sum = 0.0;
            std::uint64_t counted = 0;
            const bool floating = format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R32G32B32A32_SFLOAT || format == VK_FORMAT_R32G32_SFLOAT || format == VK_FORMAT_R32_SFLOAT || format == VK_FORMAT_R16G16_SFLOAT || format == VK_FORMAT_R16_SFLOAT || format == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
            if (!floating) {
                for (const auto value : bytes) sum += static_cast<double>(std::to_integer<std::uint8_t>(value));
                counted = bytes.size();
            } else if (format == VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
                for (std::size_t at = 0; at + 4u <= bytes.size(); at += 4u) {
                    std::uint32_t word = 0;
                    std::memcpy(&word, bytes.data() + at, 4u);
                    if (((word >> 6u) & 0x1fu) == 0x1fu || ((word >> 17u) & 0x1fu) == 0x1fu || ((word >> 27u) & 0x1fu) == 0x1fu) {
                        ++bad;
                        continue;
                    }
                    if (((word >> 6u) & 0x1fu) == 0x1eu || ((word >> 17u) & 0x1fu) == 0x1eu || ((word >> 27u) & 0x1fu) == 0x1eu) ++huge;
                    const auto unpacked = [](std::uint32_t exponent, std::uint32_t mantissa, double steps) { return exponent == 0u ? mantissa / steps * std::ldexp(1.0, -14) : (1.0 + mantissa / steps) * std::ldexp(1.0, static_cast<int>(exponent) - 15); };
                    sum += unpacked((word >> 6u) & 0x1fu, word & 0x3fu, 64.0) + unpacked((word >> 17u) & 0x1fu, (word >> 11u) & 0x3fu, 64.0) + unpacked((word >> 27u) & 0x1fu, (word >> 22u) & 0x1fu, 32.0);
                    counted += 3u;
                }
            } else if (format == VK_FORMAT_R32G32B32A32_SFLOAT || format == VK_FORMAT_R32G32_SFLOAT || format == VK_FORMAT_R32_SFLOAT) {
                for (std::size_t at = 0; at + 4u <= bytes.size(); at += 4u) {
                    std::uint32_t word = 0;
                    std::memcpy(&word, bytes.data() + at, 4u);
                    if ((word & 0x7f800000u) == 0x7f800000u) ++bad;
                    else {
                        if (((word >> 23u) & 0xffu) >= 142u) ++huge;
                        float value = 0.0f;
                        std::memcpy(&value, &word, 4u);
                        sum += std::fabs(static_cast<double>(value));
                        ++counted;
                    }
                }
            } else {
                for (std::size_t at = 0; at + 2u <= bytes.size(); at += 2u) {
                    std::uint16_t half = 0;
                    std::memcpy(&half, bytes.data() + at, 2u);
                    if ((half & 0x7c00u) == 0x7c00u) ++bad;
                    else {
                        if ((half & 0x7c00u) == 0x7800u) ++huge;
                        const auto exponent = static_cast<int>((half >> 10u) & 0x1fu);
                        const auto mantissa = static_cast<double>(half & 0x3ffu);
                        sum += exponent == 0 ? mantissa * std::ldexp(1.0, -24) : (1.0 + mantissa / 1024.0) * std::ldexp(1.0, exponent - 15);
                        ++counted;
                    }
                }
            }
            const double mean = counted == 0u ? 0.0 : sum / static_cast<double>(counted);
            if (read) std::fprintf(stderr, "[recode-nan-read] %u program %016llx reads record 0x%llx %ux%u mips %u vk%u: %llu non-finite values, %llu at or above 32768, mean %.4f", sequence, static_cast<unsigned long long>(program), static_cast<unsigned long long>(address), width, height, mips, static_cast<unsigned>(format), static_cast<unsigned long long>(bad), static_cast<unsigned long long>(huge), mean);
            if (read) std::fprintf(stderr, ", layers with content %u of %u, guest memory samples non-zero %llu, record format %u, last written by %s%016llx%s", filledLayers, layers, static_cast<unsigned long long>(guestNonzero), recordFormat, lastWriter == 0u ? "memory " : "", static_cast<unsigned long long>(lastWriter), gpuNewer ? " (GPU-newer)" : "");
            if (read && (bad != 0u || huge != 0u)) std::fputs(neighbours.c_str(), stderr);
            if (read && bad != 0u && lastWriter == 0u) watchCensusRange(address, recordBytes);
            if (read && (bad != 0u || (filledLayers == 0u && gpuNewer))) Images::PrintLifeOver(address, recordBytes, 60u);
            if (read) std::fprintf(stderr, ", at %.3f s", censusSeconds);
            if (read) std::fputc(10, stderr);
            else if (!censusSizes().empty()) {
                std::fprintf(stderr, "[recode-nan] %u program %016llx record 0x%llx %ux%u mips %u vk%u: %llu non-finite values, %llu at or above 32768, mean %.4f", sequence, static_cast<unsigned long long>(program), static_cast<unsigned long long>(address), width, height, mips, static_cast<unsigned>(format), static_cast<unsigned long long>(bad), static_cast<unsigned long long>(huge), mean);
                std::fprintf(stderr, ", content %s, record format %u, at %.3f s", filledLayers != 0u ? "yes" : "none", recordFormat, censusSeconds);
                std::fputc(10, stderr);
            } else if (bad != 0u || huge != 0u) std::fprintf(stderr, read ? "[recode-nan-read] %u program %016llx reads record 0x%llx %ux%u mips %u vk%u: %llu non-finite values, %llu at or above 32768\n" : "[recode-nan] %u program %016llx record 0x%llx %ux%u mips %u vk%u: %llu non-finite values, %llu at or above 32768\n", sequence, static_cast<unsigned long long>(program), static_cast<unsigned long long>(address), width, height, mips, static_cast<unsigned>(format), static_cast<unsigned long long>(bad), static_cast<unsigned long long>(huge));
        });
    }

    bool capturing() {
        const auto& capture = frameCapture();
        if (capture.ops == 0u || captureOp >= capture.ops || captureBytes >= capture.bytes) return false;
        if (!captureArmed && !capture.from.empty()) return false;
        const auto now = TickClock::now();
        if (now - censusClock < std::chrono::seconds(capture.seconds)) return false;
        if (captureManifest == nullptr) {
            captureStart = now;
            const auto file = capture.directory + "\\manifest.txt";
            captureManifest = std::fopen(file.c_str(), "w");
            if (captureManifest == nullptr) {
                std::fprintf(stderr, "[recode-capture] cannot write %s\n", file.c_str());
                captureOp = capture.ops;
                return false;
            }
            std::fprintf(stderr, "[recode-capture] capturing %u operations into %s\n", capture.ops, capture.directory.c_str());
        }
        return true;
    }

    std::string copyCaptured(const Context& context, Graphics::Recorder& recorder, Images::Surface& record, Images::VulkanSurface& vulkan, const std::string& name) {
        const auto& key = record.key;
        const auto& geometry = vulkan.Geometry();
        const auto elementBytes = Graphics::BytesPerElement(vulkan.Resource().format);
        const auto levels = static_cast<std::uint32_t>(std::max<std::size_t>(geometry.mips.size(), 1u));
        const bool volume = vulkan.Volume();
        const auto layers = volume ? 1u : std::max(geometry.imageLayers, 1u);
        std::vector<VkBufferImageCopy> regions;
        std::size_t total = 0;
        for (std::uint32_t level = 0; level < levels; ++level) {
            VkBufferImageCopy region{};
            region.bufferOffset = total;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0u, layers};
            region.imageExtent = {std::max(key.width >> level, 1u), std::max(key.height >> level, 1u), volume ? std::max(geometry.imageDepth >> level, 1u) : 1u};
            total += static_cast<std::size_t>(region.imageExtent.width) * region.imageExtent.height * region.imageExtent.depth * layers * elementBytes;
            regions.push_back(region);
        }
        capturedRecords[&record] = {record.stamp, record.imageStamp, record.lastWriter, name};
        captureBytes += total;
        auto buffer = std::make_shared<Graphics::Buffer>(context, total, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const auto commands = recorder.Commands();
        const bool optimal = vulkan.OptimalLayout();
        const VkImageLayout savedLayout = vulkan.CurrentLayout();
        const VkImageLayout srcLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        if (optimal) vulkan.EnsureLayout(commands, srcLayout);
        else Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, vulkan.Image(), srcLayout, buffer->Handle(), static_cast<std::uint32_t>(regions.size()), regions.data());
        if (optimal) vulkan.EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : vulkan.DefaultLayout());
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        recorder.Keep(buffer);
        recorder.OnComplete([buffer, file = frameCapture().directory + "\\" + name] {
            auto* out = std::fopen(file.c_str(), "wb");
            if (out == nullptr) {
                std::fprintf(stderr, "[recode-capture] cannot write %s\n", file.c_str());
                return;
            }
            buffer->Invalidate();
            const auto bytes = buffer->Bytes();
            std::fwrite(bytes.data(), 1, bytes.size(), out);
            std::fclose(out);
        });
        char text[160];
        std::snprintf(text, sizeof(text), "file %s levels %u layers %u depth %u element %u bytes %zu", name.c_str(), levels, layers, volume ? geometry.imageDepth : 1u, static_cast<unsigned>(elementBytes), total);
        return text;
    }

    void captureRecord(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, bool read) {
        if (!capturing()) return;
        const auto& key = record->key;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        std::fprintf(captureManifest, "%s op %u program %016llx record 0x%llx+0x%llx %ux%u mips %u format %u tile %u dimension %u vk %u stamp %llu image-stamp %llu writer %016llx state %u%s%s%s%s", read ? "read" : "write", captureOp, static_cast<unsigned long long>(program), static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.mips, key.format, key.tileMode, key.dimension, vulkan != nullptr ? static_cast<unsigned>(vulkan->Format()) : 0u, static_cast<unsigned long long>(record->stamp), static_cast<unsigned long long>(record->imageStamp), static_cast<unsigned long long>(record->lastWriter), static_cast<unsigned>(record->state), record->gpuNewer ? " gpu-newer" : "", record->seeded ? " seeded" : "", record->retired ? " retired" : "", record->mirrorStale ? " mirror-stale" : "");
        if (vulkan == nullptr || vulkan->Compressed()) {
            std::fputs(vulkan == nullptr ? " file none (not a Vulkan surface)\n" : " file none (block-compressed)\n", captureManifest);
            return;
        }
        const auto run = std::ranges::find_if(captureRuns, [&](const CaptureRun& entry) { return entry.record.get() == record.get(); });
        if (!read) {
            if (run != captureRuns.end()) {
                run->op = captureOp;
                run->touched = true;
            } else {
                captureRuns.push_back(CaptureRun{record, captureOp, true});
            }
            std::fputs(" file run\n", captureManifest);
            return;
        }
        if (run != captureRuns.end()) {
            std::fprintf(captureManifest, " file run (written by op %u)\n", run->op);
            return;
        }
        if (const auto found = capturedRecords.find(record.get()); found != capturedRecords.end() && std::get<0>(found->second) == record->stamp && std::get<1>(found->second) == record->imageStamp && std::get<2>(found->second) == record->lastWriter) {
            std::fprintf(captureManifest, " file %s (unchanged)\n", std::get<3>(found->second).c_str());
            return;
        }
        char name[96];
        std::snprintf(name, sizeof(name), "op%05u-in-%llx.raw", captureOp, static_cast<unsigned long long>(key.address));
        std::fprintf(captureManifest, " %s\n", copyCaptured(context, recorder, *record, *vulkan, name).c_str());
    }

    void finishCaptureRuns(const Context& context, Graphics::Recorder& recorder, bool all) {
        for (auto run = captureRuns.begin(); run != captureRuns.end();) {
            if (!all && run->touched) {
                run->touched = false;
                ++run;
                continue;
            }
            auto& record = *run->record;
            auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record.device.get());
            if (vulkan != nullptr) {
                char name[96];
                std::snprintf(name, sizeof(name), "op%05u-out-%llx.raw", run->op, static_cast<unsigned long long>(record.key.address));
                const auto text = copyCaptured(context, recorder, record, *vulkan, name);
                std::fprintf(captureManifest, "dump op %u record 0x%llx+0x%llx %ux%u mips %u format %u tile %u vk %u after op %u %s\n", run->op, static_cast<unsigned long long>(record.key.address), static_cast<unsigned long long>(record.key.bytes), record.key.width, record.key.height, record.key.mips, record.key.format, record.key.tileMode, static_cast<unsigned>(vulkan->Format()), captureOp, text.c_str());
            }
            run = captureRuns.erase(run);
        }
    }

    void captureDepthRun(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& next) {
        if (captureDepth != nullptr && captureDepth != next) {
            const auto& key = captureDepth->Key();
            const auto elementBytes = key.format == VK_FORMAT_D16_UNORM || key.format == VK_FORMAT_D16_UNORM_S8_UINT ? 2u : 4u;
            const auto total = static_cast<std::size_t>(key.width) * key.height * elementBytes;
            char name[96];
            std::snprintf(name, sizeof(name), "op%05u-depth-%llx.raw", captureDepthOp, static_cast<unsigned long long>(key.address));
            std::fprintf(captureManifest, "depth op %u record 0x%llx %ux%u vk %u stencil 0x%llx htile 0x%llx slice %u initialized %u after op %u file %s element %u bytes %zu\n", captureDepthOp, static_cast<unsigned long long>(key.address), key.width, key.height, static_cast<unsigned>(key.format), static_cast<unsigned long long>(key.stencilAddress), static_cast<unsigned long long>(key.htileAddress), key.slice, captureDepth->Initialized() ? 1u : 0u, captureOp, name, elementBytes, total);
            captureBytes += total;
            auto buffer = std::make_shared<Graphics::Buffer>(context, total, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            const auto commands = recorder.Commands();
            const bool optimal = Images::DepthOptimalLayoutEnabled();
            const VkImageLayout savedLayout = captureDepth->CurrentLayout();
            const VkImageLayout srcLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
            if (optimal) captureDepth->EnsureLayout(commands, srcLayout);
            else Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
            region.imageExtent = {key.width, key.height, 1u};
            context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, captureDepth->Image(), srcLayout, buffer->Handle(), 1, &region);
            if (optimal) captureDepth->EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
            recorder.Keep(buffer);
            recorder.Keep(captureDepth);
            recorder.OnComplete([buffer, file = frameCapture().directory + "\\" + name] {
                auto* out = std::fopen(file.c_str(), "wb");
                if (out == nullptr) return;
                buffer->Invalidate();
                const auto bytes = buffer->Bytes();
                std::fwrite(bytes.data(), 1, bytes.size(), out);
                std::fclose(out);
            });
        }
        captureDepth = next;
        if (next != nullptr) captureDepthOp = captureOp;
    }

    void captureOpEnd(const Context& context, Graphics::Recorder& recorder, const char* kind, const Resolve::ResolvedDraw& draw, std::uint64_t program, const std::array<std::uint32_t, 3>& groups) {
        auto depth = std::move(captureDrawDepth);
        captureDrawDepth.reset();
        const auto events = takeCaptureEvents();
        const auto& capture = frameCapture();
        if (!captureArmed && !capture.from.empty() && TickClock::now() - censusClock >= std::chrono::seconds(capture.seconds) && Downgrades::ListedHash(capture.from, program)) {
            captureArmed = true;
            return;
        }
        if (!capturing()) return;
        captureDepthRun(context, recorder, depth);
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(TickClock::now() - captureStart).count();
        for (const auto& event : events) std::fprintf(captureManifest, "loop before op %u %s\n", captureOp, event.c_str());
        std::fprintf(captureManifest, "op %u %s program %016llx stages %zu queue %u submission %llu at %.3f ms groups %ux%ux%u depth 0x%llx uses %zu:", captureOp, kind, static_cast<unsigned long long>(program), draw.stages.size(), static_cast<unsigned>(draw.operation.queue), static_cast<unsigned long long>(draw.operation.submission), static_cast<double>(elapsed) / 1000.0, groups[0], groups[1], groups[2], depth != nullptr ? static_cast<unsigned long long>(depth->Key().address) : 0ull, draw.uses.size());
        for (std::size_t index = 0; index < draw.uses.size() && index < 48u; ++index) std::fprintf(captureManifest, " %s0x%llx+0x%llx", draw.uses[index].write ? "w" : "r", static_cast<unsigned long long>(draw.uses[index].address), static_cast<unsigned long long>(draw.uses[index].size));
        std::fputc('\n', captureManifest);
        const bool last = captureOp + 1u >= capture.ops || captureBytes >= capture.bytes;
        finishCaptureRuns(context, recorder, last);
        if (last) captureDepthRun(context, recorder, nullptr);
        std::fflush(captureManifest);
        if (++captureOp >= capture.ops || captureBytes >= capture.bytes) std::fprintf(stderr, "[recode-capture] finished after %u operations, %llu MB of images\n", captureOp, static_cast<unsigned long long>(captureBytes >> 20));
    }

    void zeroRecord(const Context& context, Graphics::Recorder& recorder, Images::SurfaceTable& table, Images::Surface& record) {
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record.device.get());
        if (vulkan == nullptr) return;
        clearRecord(context, recorder, *vulkan, VkClearColorValue{});
        table.MarkReady(record, Events::Shared().Serial(), Events::GpuWrites().Serial());
        totals.zeroedChains++;
    }

    static bool loadOpClearEnabled() {
        static const bool on = [] {
            const char* value = std::getenv("APS5_RECODE_LOAD_OP_CLEAR");
            return value == nullptr || *value == '\0' || std::string_view(value) != "0";
        }();
        return on;
    }

    static void flushPendingSurfaceClear(const Context& context, const std::shared_ptr<Images::Surface>& record) {
        if (record == nullptr || context.recorder == nullptr) return;
        if (auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get()); vulkan != nullptr && vulkan->PendingClear()) {
            vulkan->FlushPendingClear(context.recorder->Commands());
        }
    }

    void startCleared(const Context& context, Graphics::Recorder& recorder, Images::SurfaceTable& table, Images::Surface& record, bool deferAttachmentClear = false) {
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record.device.get());
        if (vulkan == nullptr || vulkan->Compressed() || record.state == Images::State::Ready) return;
        if (deferAttachmentClear && loadOpClearEnabled() && context.graphicsPipelineLibrary && record.key.mips == 1u && vulkan->Slices(0u) == 1u) {
            vulkan->SetPendingClear(VkClearColorValue{});
        } else {
            clearRecord(context, recorder, *vulkan, VkClearColorValue{});
        }
        table.MarkReady(record, Events::Shared().Serial(), Events::GpuWrites().Serial());
        if (!pendingGhosts.empty()) {
            const std::pair<std::uint64_t, std::uint64_t> cleared{record.key.address, record.key.bytes};
            clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&cleared, 1u));
        }
        totals.recordsStartedCleared++;
    }

    void poisonRecord(const Context& context, Images::Surface* record) {
        const auto value = poisonValue();
        if (!value.has_value() || record == nullptr || context.recorder == nullptr) return;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan == nullptr || vulkan->Initialized() || vulkan->Compressed()) return;
        clearRecord(context, *context.recorder, *vulkan, *value);
        totals.poisonedRecords++;
    }

    static void clearRecord(const Context& context, Graphics::Recorder& recorder, Images::VulkanSurface& surface, const VkClearColorValue& value) {
        auto* vulkan = &surface;
        const auto commands = recorder.Commands();
        const bool reused = vulkan->TakeRecycled() || vulkan->Initialized();
        const bool optimal = vulkan->OptimalLayout();
        const VkImageLayout clearLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        const VkImageLayout finalLayout = optimal ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        constexpr VkPipelineStageFlags ClearSurfaceStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask = reused ? (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT) : 0u;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = clearLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = vulkan->Image();
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
        context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, reused ? ClearSurfaceStages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        context.Function<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(commands, vulkan->Image(), clearLayout, &value, 1, &barrier.subresourceRange);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = optimal ? VK_ACCESS_SHADER_READ_BIT : (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        barrier.oldLayout = clearLayout;
        barrier.newLayout = finalLayout;
        context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, optimal ? (VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) : ClearSurfaceStages, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        vulkan->SetLayout(finalLayout);
        vulkan->SetInitialized();
    }

    void maybeDumpRecord(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, std::uint32_t writtenLevel = 0) {
        const auto& request = recordDumpRequest();
        static const bool single = std::getenv("APS5_RECODE_DUMP_SINGLE") != nullptr;
        if (record->key.width < request.width || (record->key.mips <= 1u && !single) || (request.trace && record->key.width != request.width)) return;
        const auto now = TickClock::now();
        if (now - dumpClock < std::chrono::seconds(request.seconds)) return;
        std::string prefix;
        if (request.trace) {
            if (!request.program.empty()) {
                char hash[20];
                std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(program));
                if (std::string_view(hash).rfind(request.program, 0) != 0) return;
            }
            if (traceAddress == 0u) traceAddress = record->key.address;
            if (record->key.address != traceAddress || traceDumps >= 40u) return;
            if (request.every > 1u && traceSeen++ % request.every != 0u) return;
            char tag[48];
            std::snprintf(tag, sizeof(tag), "trace%02u-p%016llx-", traceDumps++, static_cast<unsigned long long>(program));
            prefix = tag;
        } else if (dumpedRecords.size() >= 8u || dumpedRecords.contains(record->key.address)) {
            return;
        }
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan == nullptr || vulkan->Compressed()) {
            if (seen.insert("dump skipped").second) std::fprintf(stderr, "[recode-dump] record 0x%llx skipped: %s\n", static_cast<unsigned long long>(record->key.address), vulkan == nullptr ? "not a Vulkan surface" : "block-compressed format");
            return;
        }
        dumpedRecords.insert(record->key.address);
        const auto elementBytes = Graphics::BytesPerElement(vulkan->Resource().format);
        const auto levels = static_cast<std::uint32_t>(std::max<std::size_t>(vulkan->Geometry().mips.size(), 1u));
        const auto commands = recorder.Commands();
        const bool optimal = vulkan->OptimalLayout();
        const VkImageLayout savedLayout = vulkan->CurrentLayout();
        const VkImageLayout srcLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        if (optimal) vulkan->EnsureLayout(commands, srcLayout);
        else Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        for (std::uint32_t level = 0; level < levels; ++level) {
            if (request.trace && level != writtenLevel) continue;
            const auto width = std::max(record->key.width >> level, 1u);
            const auto height = std::max(record->key.height >> level, 1u);
            const auto slices = vulkan->Volume() ? std::max(vulkan->Geometry().imageDepth >> level, 1u) : 1u;
            auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(width) * height * slices * elementBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0u, 1u};
            region.imageExtent = {width, height, slices};
            context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, vulkan->Image(), srcLayout, buffer->Handle(), 1, &region);
            recorder.Keep(buffer);
            char name[192];
            std::snprintf(name, sizeof(name), "%srecord-%llx-L%u-%ux%u%s-vk%u.raw", prefix.c_str(), static_cast<unsigned long long>(record->key.address), level, width, height, slices > 1u ? ("x" + std::to_string(slices)).c_str() : "", static_cast<unsigned>(vulkan->Format()));
            recorder.OnComplete([buffer, file = request.directory + "\\" + name] {
                auto* out = std::fopen(file.c_str(), "wb");
                if (out == nullptr) {
                    std::fprintf(stderr, "[recode-dump] cannot write %s\n", file.c_str());
                    return;
                }
                buffer->Invalidate();
                const auto bytes = buffer->Bytes();
                std::fwrite(bytes.data(), 1, bytes.size(), out);
                std::fclose(out);
                std::fprintf(stderr, "[recode-dump] wrote %s (%zu bytes)\n", file.c_str(), bytes.size());
            });
            if (levels == 1u) break;
        }
        if (optimal) vulkan->EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : vulkan->DefaultLayout());
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        std::fprintf(stderr, "[recode-dump] record 0x%llx %ux%u %u levels format %u written at %lld s\n", static_cast<unsigned long long>(record->key.address), record->key.width, record->key.height, levels, record->key.format, static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(now - dumpClock).count()));
    }

    void censusDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, std::uint64_t program) {
        const auto& census = nanCensus();
        const auto now = TickClock::now();
        if (now - censusClock < std::chrono::seconds(census.seconds) || censusDraws >= census.draws || !Downgrades::ListedHash(censusWriters(), program)) return;
        const auto& key = record->Key();
        const auto sequence = censusDraws++;
        const auto side = std::min({key.width, key.height, std::max(censusCrop(), 1u)});
        const auto commands = recorder.Commands();
        const bool optimal = Images::DepthOptimalLayoutEnabled();
        const VkImageLayout savedLayout = record->CurrentLayout();
        const VkImageLayout srcLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        if (optimal) record->EnsureLayout(commands, srcLayout);
        else Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(side) * side * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
        region.imageOffset = {static_cast<std::int32_t>((key.width - side) / 2u), static_cast<std::int32_t>((key.height - side) / 2u), 0};
        region.imageExtent = {side, side, 1u};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, record->Image(), srcLayout, buffer->Handle(), 1, &region);
        if (optimal) record->EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        recorder.Keep(buffer);
        const double seconds = std::chrono::duration<double>(now - censusClock).count();
        recorder.OnComplete([buffer, sequence, program, address = key.address, width = key.width, height = key.height, initialized = record->Initialized(), seconds] {
            buffer->Invalidate();
            const auto bytes = buffer->Bytes();
            double sum = 0.0;
            float low = 0.0f;
            float high = 0.0f;
            std::uint64_t counted = 0;
            for (std::size_t at = 0; at + 4u <= bytes.size(); at += 4u, ++counted) {
                float value = 0.0f;
                std::memcpy(&value, bytes.data() + at, 4u);
                sum += value;
                low = counted == 0u ? value : std::min(low, value);
                high = counted == 0u ? value : std::max(high, value);
            }
            std::fprintf(stderr, "[recode-nan-depth] %u program %016llx depth record 0x%llx %ux%u initialized %d: mean %.6f min %.6f max %.6f, at %.3f s\n", sequence, static_cast<unsigned long long>(program), static_cast<unsigned long long>(address), width, height, initialized ? 1 : 0, counted == 0u ? 0.0 : sum / static_cast<double>(counted), static_cast<double>(low), static_cast<double>(high), seconds);
        });
    }

    void maybeDumpDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, std::uint64_t program) {
        static const std::uint64_t wanted = [] {
            const char* value = std::getenv("APS5_RECODE_DUMP_DEPTH_BEFORE");
            return value == nullptr ? std::uint64_t{0} : static_cast<std::uint64_t>(std::strtoull(value, nullptr, 16));
        }();
        const auto& request = recordDumpRequest();
        if (wanted == 0 || program != wanted || request.directory.empty() || !record->Initialized()) return;
        if (TickClock::now() - dumpClock < std::chrono::seconds(request.seconds)) return;
        if (depthDumps >= 6u || depthSeen++ % std::max<std::uint32_t>(request.every, 1u) != 0u) return;
        const auto& key = record->Key();
        const auto commands = recorder.Commands();
        const bool optimal = Images::DepthOptimalLayoutEnabled();
        const VkImageLayout savedLayout = record->CurrentLayout();
        const VkImageLayout srcLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        if (optimal) record->EnsureLayout(commands, srcLayout);
        else Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(key.width) * key.height * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
        region.imageExtent = {key.width, key.height, 1u};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, record->Image(), srcLayout, buffer->Handle(), 1, &region);
        if (optimal) record->EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        recorder.Keep(buffer);
        char name[192];
        std::snprintf(name, sizeof(name), "depth%02u-p%016llx-record-%llx-%ux%u.f32", depthDumps++, static_cast<unsigned long long>(program), static_cast<unsigned long long>(key.address), key.width, key.height);
        recorder.OnComplete([buffer, file = request.directory + "/" + name] {
            auto* out = std::fopen(file.c_str(), "wb");
            if (out == nullptr) return;
            buffer->Invalidate();
            const auto bytes = buffer->Bytes();
            std::fwrite(bytes.data(), 1, bytes.size(), out);
            std::fclose(out);
        });
    }

    void maybeDumpSampled(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::Surface>& record, std::uint64_t program) {
        static const std::uint64_t wanted = [] {
            const char* value = std::getenv("APS5_RECODE_DUMP_SAMPLED_BY");
            return value == nullptr ? std::uint64_t{0} : static_cast<std::uint64_t>(std::strtoull(value, nullptr, 16));
        }();
        const auto& request = recordDumpRequest();
        static const std::uint32_t minimumWidth = [] {
            const char* value = std::getenv("APS5_RECODE_DUMP_SAMPLED_MIN_WIDTH");
            return value == nullptr ? 0u : static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10));
        }();
        if (wanted == 0 || program != wanted || request.directory.empty() || record->key.width < minimumWidth) return;
        if (TickClock::now() - dumpClock < std::chrono::seconds(request.seconds)) return;
        static const std::size_t maximumDumps = [] {
            const char* value = std::getenv("APS5_RECODE_DUMP_SAMPLED_MAX");
            return value == nullptr ? std::size_t{16} : static_cast<std::size_t>(std::strtoul(value, nullptr, 10));
        }();
        static const bool allLevels = [] {
            const char* value = std::getenv("APS5_RECODE_DUMP_SAMPLED_LEVELS");
            return value != nullptr && *value != '\0' && *value != '0';
        }();
        if (sampledDumps.contains(record->key.address) || sampledDumps.size() >= maximumDumps) return;
        sampledDumps.insert(record->key.address);
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan == nullptr) {
            std::fprintf(stderr, "[recode-dump] sampled record 0x%llx skipped: not a Vulkan surface\n", static_cast<unsigned long long>(record->key.address));
            return;
        }
        const auto elementBytes = Graphics::BytesPerElement(vulkan->Resource().format);
        const auto block = std::max(Graphics::BlockWidth(vulkan->Resource().format), 1u);
        const auto width = record->key.width;
        const auto height = record->key.height;
        if (Downgrades::Active()) {
            std::uint64_t nonZero = 0;
            std::uint64_t checked = 0;
            for (std::uint64_t page = record->key.address & ~(PageBytes - 1u); page < record->key.address + record->key.bytes; page += PageBytes) {
                if (!Protector::Readable(page)) continue;
                const auto* words = reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(page));
                for (std::uint64_t at = 0; at < PageBytes / 8u; ++at) nonZero += words[at] != 0u ? 1u : 0u;
                checked += PageBytes / 8u;
            }
            std::fprintf(stderr, "[recode-dump] sampled record 0x%llx %ux%u guest format %u vk %u, %u bytes per element, block %u, by %016llx; guest memory %.2f %% non-zero (%llu words checked), aliased %d\n", static_cast<unsigned long long>(record->key.address), width, height, static_cast<unsigned>(vulkan->Resource().format), static_cast<unsigned>(vulkan->Format()), elementBytes, block, static_cast<unsigned long long>(program), checked != 0u ? 100.0 * static_cast<double>(nonZero) / static_cast<double>(checked) : 0.0, static_cast<unsigned long long>(checked), DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(record->key.address), static_cast<std::size_t>(record->key.bytes)) ? 1 : 0);
        }
        const auto commands = recorder.Commands();
        const bool optimal = vulkan->OptimalLayout();
        const VkImageLayout savedLayout = vulkan->CurrentLayout();
        const VkImageLayout srcLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        if (optimal) vulkan->EnsureLayout(commands, srcLayout);
        else Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        const auto levels = allLevels ? static_cast<std::uint32_t>(std::max<std::size_t>(vulkan->Geometry().mips.size(), 1u)) : 1u;
        for (std::uint32_t level = 1; level < levels; ++level) {
            const auto levelWidth = std::max(width >> level, 1u);
            const auto levelHeight = std::max(height >> level, 1u);
            const auto layerCount = vulkan->Volume() ? 1u : std::clamp(vulkan->Geometry().imageLayers, 1u, 12u);
            auto levelBuffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>((levelWidth + block - 1u) / block) * ((levelHeight + block - 1u) / block) * elementBytes * layerCount, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            VkBufferImageCopy levelRegion{};
            levelRegion.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0u, layerCount};
            levelRegion.imageExtent = {levelWidth, levelHeight, 1u};
            context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, vulkan->Image(), srcLayout, levelBuffer->Handle(), 1, &levelRegion);
            recorder.Keep(levelBuffer);
            char levelName[192];
            std::snprintf(levelName, sizeof(levelName), "sampled-p%016llx-record-%llx-L%u-%ux%u-vk%u.raw", static_cast<unsigned long long>(program), static_cast<unsigned long long>(record->key.address), level, levelWidth, levelHeight, static_cast<unsigned>(vulkan->Format()));
            recorder.OnComplete([levelBuffer, file = request.directory + "/" + levelName] {
                auto* out = std::fopen(file.c_str(), "wb");
                if (out == nullptr) return;
                levelBuffer->Invalidate();
                const auto bytes = levelBuffer->Bytes();
                std::fwrite(bytes.data(), 1, bytes.size(), out);
                std::fclose(out);
            });
        }
        const auto slices = vulkan->Volume() ? std::clamp(vulkan->Geometry().imageDepth, 1u, 64u) : 1u;
        const auto layers = vulkan->Volume() ? 1u : std::clamp(vulkan->Geometry().imageLayers, 1u, 12u);
        auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>((width + block - 1u) / block) * ((height + block - 1u) / block) * elementBytes * layers * slices, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, layers};
        region.imageExtent = {width, height, slices};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, vulkan->Image(), srcLayout, buffer->Handle(), 1, &region);
        if (optimal) vulkan->EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : vulkan->DefaultLayout());
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        recorder.Keep(buffer);
        char name[192];
        std::snprintf(name, sizeof(name), "sampled-p%016llx-record-%llx-L0-%ux%u%s-vk%u.raw", static_cast<unsigned long long>(program), static_cast<unsigned long long>(record->key.address), width, height, layers * slices > 1u ? ("x" + std::to_string(layers * slices)).c_str() : "", static_cast<unsigned>(vulkan->Format()));
        recorder.OnComplete([buffer, file = request.directory + "/" + name] {
            auto* out = std::fopen(file.c_str(), "wb");
            if (out == nullptr) return;
            buffer->Invalidate();
            const auto bytes = buffer->Bytes();
            std::fwrite(bytes.data(), 1, bytes.size(), out);
            std::fclose(out);
        });
        std::fprintf(stderr, "[recode-dump] sampled record 0x%llx %ux%u format %u by %016llx\n", static_cast<unsigned long long>(record->key.address), width, height, record->key.format, static_cast<unsigned long long>(program));
    }

    void maybeDumpUpstream(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Graphics::StorageTexture>& resident, std::uint64_t program, std::uint32_t level) {
        const auto& request = recordDumpRequest();
        const auto& descriptor = resident->Descriptor();
        if (!request.trace || descriptor.width != request.width || descriptor.mipCount <= 1u || level >= descriptor.mipCount) return;
        if (TickClock::now() - dumpClock < std::chrono::seconds(request.seconds)) return;
        if (traceAddress == 0u) traceAddress = descriptor.baseAddress;
        if (descriptor.baseAddress != traceAddress || traceDumps >= 40u) return;
        if (!request.program.empty()) {
            char hash[20];
            std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(program));
            if (std::string_view(hash).rfind(request.program, 0) != 0) return;
        }
        if (request.every > 1u && traceSeen++ % request.every != 0u) return;
        const auto elementBytes = Graphics::BytesPerElement(descriptor.format);
        const auto width = std::max(descriptor.width >> level, 1u);
        const auto height = std::max(descriptor.height >> level, 1u);
        const auto commands = recorder.Commands();
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        auto buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(width) * height * elementBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0u, 1u};
        region.imageExtent = {width, height, 1u};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer")(commands, resident->Image(), VK_IMAGE_LAYOUT_GENERAL, buffer->Handle(), 1, &region);
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        recorder.Keep(buffer);
        char name[192];
        std::snprintf(name, sizeof(name), "trace%02u-p%016llx-upstream-%llx-L%u-%ux%u-vk%u.raw", traceDumps++, static_cast<unsigned long long>(program), static_cast<unsigned long long>(descriptor.baseAddress), level, width, height, static_cast<unsigned>(resident->ImageFormat()));
        recorder.OnComplete([buffer, file = request.directory + "/" + name] {
            auto* out = std::fopen(file.c_str(), "wb");
            if (out == nullptr) return;
            buffer->Invalidate();
            const auto bytes = buffer->Bytes();
            std::fwrite(bytes.data(), 1, bytes.size(), out);
            std::fclose(out);
        });
    }

    void markRecordWritten(Graphics::Recorder& recorder, Images::SurfaceTable& table, Images::Surface& record) {
        static const bool retiresDepth = std::getenv("APS5_RECODE_NO_DEPTH_RETIRE_ON_WRITE") == nullptr;
        if (retiresDepth && Images::DepthRecordsOn()) static_cast<void>(Images::Depths().RetireOverlapping(record.key.address, record.key.bytes));
        const bool wasStale = record.mirrorStale;
        const bool wasNewer = record.gpuNewer;
        if (shadowsGhosts()) {
            const std::pair<std::uint64_t, std::uint64_t> written{record.key.address, record.key.bytes};
            clobberShadows(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&written, 1u));
        }
        if (!pendingGhosts.empty()) {
            const std::pair<std::uint64_t, std::uint64_t> written{record.key.address, record.key.bytes};
            clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&written, 1u));
        }
        table.MarkGpuWritten(record);
        record.lastWriter = Downgrades::ProgramHash(recordingProgram);
        watchRecordEvent("written", record, record.lastWriter);
        if (!wasNewer && keepsReadShapes()) {
            for (const auto& other : table.Overlapping(record.key.address, record.key.bytes)) {
                if (other.get() == &record || !other->seeded || other->retired || other->gpuNewer || other->mirrorStale || Images::SameBacking(other->key, record.key)) continue;
                table.Retire(other, "read shape under a new write");
                totals.readShapesRetiredOnWrite++;
            }
        }
        if (!wasStale && record.mirrorStale) Downgrades::WatchTouch("a record's first GPU write", record.key.address, record.key.bytes);
        if (wasStale || !record.mirrorStale || !Mirror::WritesEnabled() || !notesRecordRanges()) return;
        UploadClash::NoteTracked(record.key.address, record.key.bytes);
        const auto mark = MemoryCore::Get().NoteGpuWrite(record.key.address, record.key.bytes, recorder.OpenBatchSerial());
        if (!mark.upload.empty()) ResidencyService::Get().NoteDirty(mark.upload);
        totals.recordRangesNoted++;
    }


    bool checkDispatchArguments(Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t serial, std::uint64_t completed, VkDeviceAddress source, VkBuffer& buffer, VkDeviceSize& offset, std::uint32_t maxTotal = 0u, bool leadingBarrier = false) {
        static const bool unchecked = std::getenv("APS5_RECODE_UNCHECKED_DISPATCH_ARGUMENTS") != nullptr;
        if (unchecked || ringAddress == 0u || source == 0u) return false;
        constexpr std::array<std::byte, 3u * sizeof(std::uint32_t)> cleared{};
        const auto placed = ringWrite(std::span<const std::byte>(cleared), serial, completed);
        if (!placed.has_value() || !recorder.RecordDispatchArguments(commands, source, ringAddress + *placed, nullptr, maxTotal, leadingBarrier)) return false;
        buffer = ring->Handle();
        offset = *placed;
        return true;
    }

    bool placeDispatchArguments(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t serial, std::uint64_t completed, VkBuffer& buffer, VkDeviceSize& offset, VkDeviceAddress& device, std::uint32_t maxTotal, bool& cpuChecked, std::string& reason) {
        constexpr std::size_t bytes = 3u * sizeof(std::uint32_t);
        const auto* source = reinterpret_cast<const std::byte*>(address);
        device = 0u;
        cpuChecked = false;
        const auto mirrorDevice = [&] {
            const auto span = ResidencyService::Get().MirrorSpan(address, bytes);
            return span.has_value() && span->handle == reinterpret_cast<std::uintptr_t>(buffer) && span->offset == offset ? span->address : 0u;
        };
        if (watchesBatchPrograms()) {
            lastArgumentsAddress = address;
            lastArgumentsCpu = {};
            const auto* record = reinterpret_cast<const std::byte*>(address & ~std::uint64_t{31});
            if (GuestMemory::Accessible(record, 32u, false)) std::memcpy(lastArgumentsCpu.data(), record, 32u);
            lastArgumentsGpu = MemoryCore::Get().Pages().GpuWrittenIn(address, bytes) || gpuPending(address, bytes);
        }
        const bool stream = streamServes() && MemoryCore::Get().Pages().StreamIn(address, bytes);
        if (mirrorPart("args") && argumentsFromMirror() && !stream) {
            if (const auto input = mirrorInput(address, bytes)) {
                buffer = input->buffer;
                offset = input->offset;
                device = mirrorDevice();
                totals.mirrorArguments++;
                return true;
            }
        }
        if (!Graphics::Recorder::SnapshotWriteOverlaps(address, bytes) && recorder.PendingLeaseSerial(address, bytes) == 0u && !MemoryCore::Get().Pages().GpuWrittenIn(address, bytes) && !gpuPending(address, bytes) && MemoryCore::Get().Pages().GpuOwnedIn(address, bytes).empty() && GuestMemory::Accessible(source, bytes, false)) {
            std::array<std::uint32_t, 3> counts{};
            std::memcpy(counts.data(), source, bytes);
            const auto* limit = context.limits.maxComputeWorkGroupCount;
            bool ok = counts[0] <= limit[0] && counts[1] <= limit[1] && counts[2] <= limit[2];
            if (ok && maxTotal != 0u) {
                const std::uint64_t xy = static_cast<std::uint64_t>(counts[0]) * static_cast<std::uint64_t>(counts[1]);
                if (xy > maxTotal || (counts[2] != 0u && xy > maxTotal / counts[2])) ok = false;
            }
            if (!ok) counts = {0u, 0u, 0u};
            const auto placed = ringWrite(std::as_bytes(std::span(counts)), serial, completed);
            if (!placed.has_value()) {
                reason = "ring full";
                return false;
            }
            buffer = ring->Handle();
            offset = *placed;
            device = ringAddress != 0u ? ringAddress + *placed : 0u;
            cpuChecked = true;
            totals.snapshotArguments++;
            return true;
        }
        if (stream) StreamMemory::Demote(address, bytes, StreamReason::MirrorArguments);
        if (mirrorPart("args")) {
            if (const auto input = mirrorInput(address, bytes)) {
                buffer = input->buffer;
                offset = input->offset;
                device = mirrorDevice();
                totals.mirrorArguments++;
                return true;
            }
            if (gpuPending(address, bytes)) {
                reason = "indirect arguments with pending GPU bytes not in the mirror";
                return false;
            }
        }
        reason = "indirect arguments not in the mirror";
        return false;
    }

    bool recordBound(const Context& context, const Resolve::ResolvedDraw& dispatch, std::span<const Resolve::ResolvedStage> stages, const std::array<std::uint32_t, 3>& groups, std::span<const std::shared_ptr<Graphics::StorageTexture>> written, std::string& reason) {
        auto* recorder = context.recorder;
        const auto* heap = Resolve::HeapDevice();
        if (recorder == nullptr || heap == nullptr) {
            reason = "no recorder or heap";
            return false;
        }
        if (!attach(context, reason) || !dispatchPrecheck(dispatch, reason)) return false;
        const bool splitTimers = splitTimersEnabled();
        auto dMark = splitTimers ? TickClock::now() : TickClock::time_point{};
        const bool indirect = dispatch.operation.dispatch.indirect;
        for (std::uint32_t axis = 0; axis < 3 && !indirect; ++axis) {
            if (groups[axis] > context.limits.maxComputeWorkGroupCount[axis]) {
                reason = "group count past the device limit";
                return false;
            }
        }
        drainSurfaces(context, *recorder);
        const auto& stage = stages.front();
        const auto workgroupDwords = stage.program.result != nullptr ? stage.program.result->workgroupMemoryDwords : 0u;
        std::shared_ptr<WorkgroupMemoryBuffer> workgroupSlice;
        std::uint32_t indirectMaxWorkgroups = 0u;
        if (workgroupDwords != 0u) {
            const std::uint64_t groupBytes = static_cast<std::uint64_t>(workgroupDwords) * sizeof(std::uint32_t);
            const std::uint64_t maxRange = context.limits.maxStorageBufferRange;
            if (groupBytes > maxRange) {
                reason = "workgroup memory buffer exceeds device limit";
                return false;
            }
            std::uint64_t neededBytes = groupBytes;
            if (!indirect) {
                std::uint64_t totalGroups = 1u;
                for (const std::uint64_t count : groups) {
                    if (count != 0u && totalGroups > maxRange / groupBytes / count) {
                        reason = "workgroup memory buffer exceeds device limit";
                        return false;
                    }
                    totalGroups *= count;
                }
                neededBytes = std::max<std::uint64_t>(totalGroups, 1u) * groupBytes;
            } else {
                const auto addr = dispatch.operation.dispatch.indirectAddress;
                constexpr std::size_t ArgBytes = 3u * sizeof(std::uint32_t);
                const auto* src = reinterpret_cast<const std::byte*>(addr);
                if (!Graphics::Recorder::SnapshotWriteOverlaps(addr, ArgBytes) && recorder->PendingLeaseSerial(addr, ArgBytes) == 0u && !MemoryCore::Get().Pages().GpuWrittenIn(addr, ArgBytes) && !gpuPending(addr, ArgBytes) && MemoryCore::Get().Pages().GpuOwnedIn(addr, ArgBytes).empty() && GuestMemory::Accessible(src, ArgBytes, false)) {
                    std::array<std::uint32_t, 3> cpuGroups{};
                    std::memcpy(cpuGroups.data(), src, sizeof(cpuGroups));
                    bool valid = true;
                    for (std::uint32_t axis = 0; axis < 3u; ++axis) {
                        if (cpuGroups[axis] > context.limits.maxComputeWorkGroupCount[axis]) valid = false;
                    }
                    if (valid) {
                        std::uint64_t totalGroups = 1u;
                        for (const std::uint64_t count : cpuGroups) {
                            if (count != 0u && totalGroups > maxRange / groupBytes / count) {
                                reason = "workgroup memory buffer exceeds device limit";
                                return false;
                            }
                            totalGroups *= count;
                        }
                        neededBytes = std::max<std::uint64_t>(totalGroups, 1u) * groupBytes;
                    }
                } else {
                    constexpr std::uint64_t IndirectWorkgroupCap = 256ull << 20u;
                    neededBytes = std::max<std::uint64_t>(groupBytes, std::min<std::uint64_t>(IndirectWorkgroupCap, maxRange));
                    indirectMaxWorkgroups = static_cast<std::uint32_t>(std::min<std::uint64_t>(neededBytes / groupBytes, std::numeric_limits<std::uint32_t>::max()));
                }
            }
            workgroupSlice = workgroupMemoryFor(context, neededBytes, reason);
            if (workgroupSlice == nullptr) return false;
        }
        VkDescriptorSetLayout main = VK_NULL_HANDLE;
        std::shared_ptr<ComputePipeline> pipeline;
        if (planned.replay) {
            main = handleFrom<VkDescriptorSetLayout>(planned.plan->mainLayout);
            pipeline = std::static_pointer_cast<ComputePipeline>(planned.plan->pipeline);
        } else {
            main = setLayoutFast(context, dispatch, 0);
            pipeline = builtPipelineFast(dispatch);
        }
        if (pipeline == nullptr) {
            reason = "compute pipeline not ready";
            return false;
        }
        if (plannedCaptures()) {
            planned.mainLayout = handleBits(main);
            planned.pipeline = pipeline;
            plannedEmit(RecordPlans::Step::Layout, planned.mainLayout, 0u, 0u);
            plannedEmit(RecordPlans::Step::Pipeline, handleBits(pipeline->pipeline), 0u, 0u);
        }
        if (planned.tapping) {
            tapDecisions.Add(RecordPlans::Field::Layout, 0u, handleBits(main));
            tapDecisions.Add(RecordPlans::Field::Pipeline, 0u, handleBits(pipeline->pipeline));
        }

        recorder->OpenBatch();
        const auto serial = recorder->OpenBatchSerial();
        const auto completed = recorder->CompletedThrough();
        VkBuffer pageTableHandle = VK_NULL_HANDLE;
        VkBuffer faultHandle = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        StaticSetEntry* staticSlot = nullptr;
        StaticSetEntry staticKey;
        std::array<const Bindings::Binding*, 8> dynamicBindings{};
        std::uint32_t dynamicBindingCount = 0;
        const auto setsStart = splitTimers ? TickClock::now() : TickClock::time_point{};
        const bool emittedSet = emitStaticSet(context, dispatch, stages, 0u, serial, completed, pageTableHandle, set);
        const bool reusedSet = emittedSet || tryReuseStaticSet(context, dispatch, stages, 0, main, serial, completed, pageTableHandle, faultHandle, set, staticSlot, staticKey, &dynamicBindings, &dynamicBindingCount);
        if (!reusedSet) set = staticSlot != nullptr ? allocateStaticSet(context, main) : allocateSet(context, main, serial, completed);
        std::array<std::byte, Graphics::ComputePushConstantBytes> block{};
        const auto& push = stageWords(0u, stage).pushConstants;
        bool setWritten = reusedSet || writeSet(context, dispatch, stages, 0, set, serial, completed, pageTableHandle, reason, true, true, &faultHandle);
        std::array<std::uint32_t, 8> dynamicOffsets{};
        std::uint32_t dynamicOffsetCount = 0;
        if (setWritten && dynamicWordsEnabled()) {
            const auto emitDynamic = [&](const Bindings::Binding& binding) {
                if (dynamicOffsetCount >= dynamicOffsets.size()) {
                    reason = "too many dynamic word bindings";
                    setWritten = false;
                    return false;
                }
                if (!writeWordsToRing(context, stages, binding, serial, completed, dynamicOffsets[dynamicOffsetCount], reason)) {
                    emitFallback(RecordPlans::EmitMiss::RingFull);
                    setWritten = false;
                    return false;
                }
                noteEmitBlock(stages, binding, dynamicOffsetCount);
                ++dynamicOffsetCount;
                return true;
            };
            if (reusedSet && !emittedSet) {
                for (std::uint32_t dynIdx = 0; dynIdx < dynamicBindingCount; ++dynIdx) {
                    if (!emitDynamic(*dynamicBindings[dynIdx])) break;
                }
            } else {
                for (const auto& binding : dispatch.layout.bindings) {
                    if (binding.set != 0u || !isDynamicWordsBinding(binding)) continue;
                    if (!emitDynamic(binding)) break;
                }
            }
        }
        if (splitTimers) totals.knownSplit[0] += elapsed(setsStart);
        if (!reusedSet && setWritten && staticSlot != nullptr) {
            staticKey.set = set;
            *staticSlot = staticKey;
        }
        if (setWritten && !emittedSet) rememberStaticSet(context, dispatch, stages, 0u, serial, completed, pageTableHandle, set, reusedSet || staticSlot != nullptr);
        if (setWritten) {
            if (!push.empty()) std::memcpy(block.data(), push.data(), push.size());
            servePushKnownBuffers(context, stage, block, serial, completed);
            if (context.recorder != nullptr) flushCompares(context, *context.recorder);
        }
        if (!setWritten) return false;
        VkBuffer argumentBuffer = VK_NULL_HANDLE;
        VkDeviceSize argumentOffset = 0;
        VkDeviceAddress argumentDevice = 0u;
        bool argumentCpuChecked = false;
        const std::uint32_t dispatchMaxTotal = indirectMaxWorkgroups != 0u ? std::min(indirectMaxWorkgroups, RefusedIndirectDispatchGroups) : RefusedIndirectDispatchGroups;
        const auto argsStart = splitTimers ? TickClock::now() : TickClock::time_point{};
        const bool argsOk = !indirect || placeDispatchArguments(context, *recorder, dispatch.operation.dispatch.indirectAddress, serial, completed, argumentBuffer, argumentOffset, argumentDevice, dispatchMaxTotal, argumentCpuChecked, reason);
        if (splitTimers) totals.knownSplit[3] += elapsed(argsStart);
        if (!argsOk) {
            return false;
        }
        if (planned.tapping && indirect && ring != nullptr && argumentBuffer == ring->Handle()) tapCopy(0xffffu, dispatch.operation.dispatch.indirectAddress, ringAddress + argumentOffset, 3u * sizeof(std::uint32_t));
        if (splitTimers) {
            totals.dispatchSplit[2] += elapsed(dMark);
            dMark = TickClock::now();
        }

        markHangPhase(context, *recorder, 1u);
        if (recorder->HasQueuedKeyStores()) recorder->FlushKeyStores();
        if (recorder->HasQueuedStores()) recorder->FlushStores();
        if (!depthsInAttachmentLayout.empty()) transitionDepthsForSampling(*recorder);
        if (!colorsInAttachmentLayout.empty()) transitionColorsForSampling(context, *recorder);
        markHangPhase(context, *recorder, 2u);
        if (pageTableHandle != VK_NULL_HANDLE && !dispatch.decodeReads.empty()) {
            processDecodeReads(dispatch.decodeReads, dispatch.operation.submission, splitTimers);
        }
        if (RouteMemory::UploadsPending()) {
            const auto hMark = splitTimers ? TickClock::now() : TickClock::time_point{};
            std::vector<std::shared_ptr<void>> kept;
            if (RouteMemory::RecordUploads(recorder->Commands(), kept) != 0u) totals.residencyLands++;
            for (auto& object : kept) recorder->Keep(std::move(object));
            if (splitTimers) totals.hotSplit[3] += elapsed(hMark);
        }
        if (splitTimers) {
            totals.dispatchSplit[3] += elapsed(dMark);
            dMark = TickClock::now();
        }
        const bool runs = overlapsDispatches();
        bool joined = false;
        Graphics::Recorder::RunImageReader imageReader{};
        if (runs) {
            runAccessScratch.clear();
            for (std::size_t index = 0; index < dispatch.uses.size(); ++index) {
                const auto& use = dispatch.uses[index];
                if (use.size == 0u) continue;
                const auto domain = index >= dispatch.imageBegin ? Graphics::Recorder::RunAccessImage : Graphics::Recorder::RunAccessBuffer;
                runAccessScratch.push_back({use.address, use.address + use.size, domain | (use.write ? Graphics::Recorder::RunAccessWritten : 0u)});
            }
            for (const auto& [address, bytes] : dispatch.decodeReads) {
                if (bytes != 0u) runAccessScratch.push_back({address, address + bytes, Graphics::Recorder::RunAccessBuffer});
            }
            if (indirect) runAccessScratch.push_back({dispatch.operation.dispatch.indirectAddress, dispatch.operation.dispatch.indirectAddress + 3u * sizeof(std::uint32_t), Graphics::Recorder::RunAccessBuffer | Graphics::Recorder::RunAccessIndirect});
            for (const auto& texture : written) {
                if (texture != nullptr && texture->Descriptor().baseAddress != 0u && texture->GuestBytes() != 0u) {
                    const auto addr = texture->Descriptor().baseAddress;
                    runAccessScratch.push_back({addr, addr + texture->GuestBytes(), Graphics::Recorder::RunAccessImage | Graphics::Recorder::RunAccessWritten});
                } else {
                    runAccessScratch.push_back({0u, ~std::uint64_t{0}, Graphics::Recorder::RunAccessImage | Graphics::Recorder::RunAccessWritten});
                }
            }
            for (const auto& record : writtenRecords) {
                if (record != nullptr && record->key.address != 0u && record->key.bytes != 0u) {
                    runAccessScratch.push_back({record->key.address, record->key.address + record->key.bytes, Graphics::Recorder::RunAccessImage | Graphics::Recorder::RunAccessWritten});
                }
            }
            if (gpuImagesProgram(dispatch) != nullptr) {
                if (auto* gpuTable = GpuImages::Installed(); gpuTable != nullptr) {
                    imageReader = {[](void* ctx, std::uint64_t begin, std::uint64_t end) {
                        return static_cast<const GpuImages::DeviceTable*>(ctx)->OverlapsLive(begin, end);
                    }, gpuTable};
                } else {
                    runAccessScratch.push_back({0u, ~std::uint64_t{0}, Graphics::Recorder::RunAccessImage});
                }
            }
            mergeRunAccesses(runAccessScratch);
        }
        static const bool computeEpochOverlap = [] {
            const char* value = std::getenv("APS5_RECODE_COMPUTE_EPOCH_OVERLAP");
            return value != nullptr && std::strcmp(value, "1") == 0;
        }();
        const bool runWasOpen = runs && recorder->RunOpen();
        const std::uint32_t dispatchQueueKey = computeEpochOverlap ? (static_cast<std::uint32_t>(dispatch.operation.queue) + 1u) : DispatchRunKey;
        VkAccessFlags covered = 0u;
        const auto commands = runs ? recorder->OverlapCommands(dispatchQueueKey, {}, runAccessScratch, &covered, joined, imageReader) : recorder->Commands(&covered);
        if (joined) {
            totals.dispatchesOverlapped++;
        } else if (runWasOpen) {
            totals.dispatchesInConflict++;
            const VkAccessFlags needed = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | (indirect ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : 0u);
            if ((covered & needed) != needed) {
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | (indirect ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : 0u), VK_ACCESS_SHADER_WRITE_BIT, needed);
            }
        } else {
            if (runs) totals.dispatchesAfterOther++;
            const bool indirectStage = indirect || runs;
            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | (indirectStage ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : 0u), VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | (indirectStage ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : 0u));
        }
        if (indirect && !argumentCpuChecked) static_cast<void>(checkDispatchArguments(*recorder, commands, serial, completed, argumentDevice, argumentBuffer, argumentOffset, dispatchMaxTotal, false));
        markHang(context, *recorder, commands, Downgrades::ProgramHash(stage.program.codeAddress), groups[0] * groups[1] * groups[2], dispatch);
        const auto bind = context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets");
        const auto pushFn = cmdPushConstantsFn != nullptr ? cmdPushConstantsFn : context.Function<PFN_vkCmdPushConstants>("vkCmdPushConstants");
        const VkDescriptorSet heapSet = heap->Set();
        const bool probed = probesOutput(stage.program.codeAddress) && outputProbeDue(stage.program.codeAddress);
        static const bool timesPrograms = std::getenv("APS5_PROFILE_GPU_DISPATCHES") != nullptr;
        const auto issueDispatch = [&](const RecordPlans::Issued& command) -> bool {
            const auto values = command.values;
            switch (command.op) {
                case RecordPlans::Op::Pipeline:
                    if (values.size() != 1u) return false;
                    context.BindComputePipeline(commands, handleFrom<VkPipeline>(values[0]));
                    Downgrades::NotePipeline(values[0], stage.program.codeAddress, stage.program.result != nullptr ? stage.program.result->spirv.ContentHash().low : 0u);
                    return true;
                case RecordPlans::Op::Sets: return bindSets(bind, commands, serial, false, values);
                case RecordPlans::Op::Push:
                    if (values.size() != 4u || command.bytes.size() < values[3]) return false;
                    pushFn(commands, handleFrom<VkPipelineLayout>(values[0]), static_cast<VkShaderStageFlags>(values[1]), static_cast<std::uint32_t>(values[2]), static_cast<std::uint32_t>(values[3]), command.bytes.data());
                    return true;
                case RecordPlans::Op::Dispatch:
                case RecordPlans::Op::DispatchIndirect: {
                    const bool viaArguments = command.op == RecordPlans::Op::DispatchIndirect;
                    if (values.size() != (viaArguments ? 2u : 3u)) return false;
                    const auto buffer = viaArguments ? handleFrom<VkBuffer>(values[0]) : VK_NULL_HANDLE;
                    const auto offset = viaArguments ? static_cast<VkDeviceSize>(values[1]) : VkDeviceSize{0};
                    noteFaultToken(context, *recorder, commands, stages, FaultStage::compute, indirect ? "dispatch indirect" : "dispatch", groups[0], groups[1] * groups[2]);
                    if (probed && indirect) probeArguments(context, *recorder, commands, dispatch.operation.dispatch.indirectAddress, buffer, offset, stage.program.codeAddress);
                    if (probed && probesInputs()) probeOutputs(context, *recorder, commands, dispatch, stage.program.codeAddress, true);
                    const auto dispatchTiming = recorder->BeginGpuTiming(timesPrograms ? (std::uint64_t{0x7ed} << 48u) | (Downgrades::ProgramHash(stage.program.codeAddress) >> 16u) : DispatchTimingKey);
                    if (viaArguments) {
                        if (watchesBatchPrograms()) {
                            constexpr std::uint32_t Slots = 4096;
                            constexpr VkDeviceSize SlotBytes = 16;
                            if (hangArguments == nullptr) hangArguments = std::make_shared<Graphics::Buffer>(context, Slots * SlotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
                            const auto slot = nextHangArgument++ % Slots;
                            const VkBufferCopy region{offset, slot * SlotBytes, 3u * sizeof(std::uint32_t)};
                            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                            context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(commands, buffer, hangArguments->Handle(), 1, &region);
                            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
                            recorder->Keep(hangArguments);
                            lastHangArguments = hangArguments->Bytes().data() + slot * SlotBytes;
                        }
                        context.Resolved(&Graphics::DeviceFunctions::cmdDispatchIndirect, "vkCmdDispatchIndirect")(commands, buffer, offset);
                        totals.indirectDispatches++;
                        readIndirectGroups(context, *recorder, commands, buffer, offset, stage.program.codeAddress);
                    } else {
                        context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch")(commands, static_cast<std::uint32_t>(values[0]), static_cast<std::uint32_t>(values[1]), static_cast<std::uint32_t>(values[2]));
                    }
                    recorder->EndGpuTiming(dispatchTiming);
                    return true;
                }
                default: return false;
            }
        };
        planned.emitShape = (static_cast<std::uint64_t>(dynamicOffsetCount) << 8u) | (workgroupSlice != nullptr ? 1u : 0u) | (push.empty() ? 2u : 0u) | (indirect ? 4u : 0u);
        emitBatch[BatchHeap] = handleBits(heapSet);
        emitBatch[BatchWorkgroup] = workgroupSlice != nullptr ? handleBits(workgroupSlice->set) : 0u;
        emitBatch[BatchSet0] = handleBits(set);
        for (std::uint32_t index = 0; index < dynamicOffsetCount; ++index) emitPatch[PatchDynamic + index] = dynamicOffsets[index];
        for (std::uint32_t axis = 0; axis < 3u; ++axis) emitPatch[PatchParameters + axis] = groups[axis];
        emitPatch[PatchArguments] = handleBits(argumentBuffer);
        emitPatch[PatchArguments + 1u] = argumentOffset;
        bool issued = false;
        if (planned.emitting && planned.plan->emitShape != planned.emitShape) emitFallback(RecordPlans::EmitMiss::List);
        if (planned.emitting) {
            RecordPlans::FunctionSink sink(issueDispatch);
            const auto stop = RecordPlans::EmitList(planned.plan->list, {emitBatch, emitPatch, std::span<const std::byte>(block)}, sink);
            if (stop == RecordPlans::EmitStop::Sink) {
                reason = "emitted dispatch command refused";
                return false;
            }
            issued = stop == RecordPlans::EmitStop::None;
            if (!issued) emitFallback(RecordPlans::EmitMiss::List);
            planned.emitted = issued;
        }
        if (!issued) {
            const std::array pipelineOperand{fixedOperand(handleBits(pipeline->pipeline))};
            bool ok = issueCommand(issueDispatch, RecordPlans::Op::Pipeline, pipelineOperand);
            setsOperands(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->layout, ShaderRecompiler::RuntimeAbi::DescriptorSet, BatchSet0, set, std::span<const std::uint32_t>(dynamicOffsets.data(), dynamicOffsetCount), PatchDynamic);
            ok = ok && issueCommand(issueDispatch, RecordPlans::Op::Sets, emitOperands);
            if (workgroupSlice != nullptr) {
                setsOperands(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->layout, ShaderRecompiler::WorkgroupMemoryDescriptorSet, BatchWorkgroup, workgroupSlice->set, {}, PatchDynamic);
                ok = ok && issueCommand(issueDispatch, RecordPlans::Op::Sets, emitOperands);
            }
            setsOperands(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->layout, ShaderRecompiler::RuntimeAbi::DirectHeapSet, BatchHeap, heapSet, {}, PatchDynamic);
            ok = ok && issueCommand(issueDispatch, RecordPlans::Op::Sets, emitOperands);
            if (!push.empty()) {
                const std::array pushOperands{fixedOperand(handleBits(pipeline->layout)), fixedOperand(VK_SHADER_STAGE_COMPUTE_BIT), fixedOperand(0u), fixedOperand(Graphics::ComputePushConstantBytes)};
                ok = ok && issueCommand(issueDispatch, RecordPlans::Op::Push, pushOperands, std::span<const std::byte>(block));
            }
            if (indirect) {
                const std::array argumentOperands{patchOperand(PatchArguments, handleBits(argumentBuffer)), patchOperand(PatchArguments + 1u, argumentOffset)};
                ok = ok && issueCommand(issueDispatch, RecordPlans::Op::DispatchIndirect, argumentOperands);
            } else {
                const std::array groupOperands{patchOperand(PatchParameters, groups[0]), patchOperand(PatchParameters + 1u, groups[1]), patchOperand(PatchParameters + 2u, groups[2])};
                ok = ok && issueCommand(issueDispatch, RecordPlans::Op::Dispatch, groupOperands);
            }
            if (!ok) {
                reason = "dispatch command refused";
                return false;
            }
        }
        watchOnGpu(context, *recorder, commands, Downgrades::ProgramHash(stage.program.codeAddress), dispatch.operation.queue, dispatch.operation.submission);
        if (runs) recorder->DeferDispatchBarrier(dispatchQueueKey, {}, runAccessScratch, imageReader);
        else Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_HOST_READ_BIT);
        finishHangMark(context, commands);
        if (hangMarking()) {
            if (recorder->HasQueuedKeyStores()) recorder->FlushKeyStores();
            if (recorder->HasQueuedStores()) recorder->FlushStores();
            markHangPhase(context, *recorder, 3u);
        }
        if (probed) probeOutputs(context, *recorder, commands, dispatch, stage.program.codeAddress);
        if (splitTimers) {
            totals.dispatchSplit[4] += elapsed(dMark);
            dMark = TickClock::now();
        }

        if (plannedCaptures()) {
            plannedEmit(RecordPlans::Step::Sets, 0u, dynamicOffsetCount, workgroupSlice != nullptr ? 2u : 1u);
            plannedEmit(RecordPlans::Step::Push, 0u, 0u, static_cast<std::uint32_t>(push.size()));
            plannedEmit(RecordPlans::Step::Dispatch, 0u, 0u, 0u);
        }
        std::uint32_t keeps = 0;
        const bool keptForPlan = planned.tape && planned.plan != nullptr && planned.plan->keptSerial == serial && planned.plan->pipeline == pipeline;
        if (!keptForPlan) recorder->Keep(pipeline);
        if (planned.tape && planned.plan != nullptr && planned.plan->pipeline == pipeline) planned.plan->keptSerial = serial;
        ++keeps;
        if (workgroupSlice != nullptr) {
            recorder->Keep(workgroupSlice);
            ++keeps;
        }
        for (const auto& owned : stage.owners) {
            recorder->Keep(std::const_pointer_cast<void>(owned));
            ++keeps;
        }
        if (const auto& tableMap = stageTableMap(0u, stage); tableMap != nullptr) {
            recorder->Keep(std::const_pointer_cast<Tables::Mirror>(tableMap));
            ++keeps;
        }
        if (pageTableHandle != VK_NULL_HANDLE && cachedMirrorTable != nullptr) {
            recorder->Keep(cachedMirrorTable);
            ++keeps;
        }
        if (planned.tapping) {
            tapDecisions.Add(RecordPlans::Field::Sets, 0u, static_cast<std::uint64_t>(dynamicOffsetCount) | (workgroupSlice != nullptr ? 0x100u : 0u));
            tapDecisions.Add(RecordPlans::Field::Push, 0u, push.size());
            tapDecisions.Add(RecordPlans::Field::Barrier, 0u, (runs ? 1u : 0u) | (indirect ? 2u : 0u));
            tapDecisions.Add(RecordPlans::Field::Dispatch, 0u, RecordPlans::DispatchValue(indirect, groups));
            tapDecisions.Add(RecordPlans::Field::Keep, 0u, keeps);
            if (hasStageOverrides && !stageOverridesScratch.empty() && stageOverridesScratch[0].hasWords) tapDecisions.Add(RecordPlans::Field::Slots, 0u, slotsValue(stageOverridesScratch[0].slots));
            else tapDecisions.Cover(RecordPlans::Field::Slots);
            planned.keeps = keeps;
            planned.owners = static_cast<std::uint32_t>(stage.owners.size());
        }
        if (planned.tape && (!written.empty() || !writtenRecords.empty())) flushRunNotes(RecordPlans::Flush::Records);
        noteStorageWrites(context, *recorder, written, Downgrades::ProgramHash(stage.program.codeAddress));
        if (nanCensus().draws != 0u && (censusReads().empty() || !censusWriters().empty())) {
            for (const auto& record : writtenRecords) censusRecord(context, *recorder, record, Downgrades::ProgramHash(stage.program.codeAddress));
        }
        if (frameCapture().ops != 0u) {
            for (const auto& record : writtenRecords) captureRecord(context, *recorder, record, Downgrades::ProgramHash(stage.program.codeAddress), false);
            captureOpEnd(context, *recorder, "dispatch", dispatch, Downgrades::ProgramHash(stage.program.codeAddress), groups);
        }
        auto& writtenRanges = writtenRangesScratch;
        writtenRanges.clear();
        for (std::size_t index = 0; index < dispatch.uses.size(); ++index) {
            const auto& use = dispatch.uses[index];
            if (!use.write) continue;
            if (Downgrades::Watching()) Downgrades::WatchProgramWrite(stage.program.codeAddress, use.address, use.size);
            watchWrittenBy(stage.program.codeAddress, use.address, use.size);
            if (std::ranges::any_of(writtenRecords, [&](const std::shared_ptr<Images::Surface>& record) { return record->key.address <= use.address && use.address + use.size <= record->key.address + record->key.bytes; })) continue;
            writtenRanges.emplace_back(use.address, use.address + use.size);
            reportForeignOverlap(dispatch, index, stage.program.codeAddress);
        }
        auto ownRecords = std::exchange(writtenRecords, {});
        if (Downgrades::Watching()) {
            char what[80];
            std::snprintf(what, sizeof(what), "a write of dispatch %016llx outside its records", static_cast<unsigned long long>(Downgrades::ProgramHash(stage.program.codeAddress)));
            for (const auto& [begin, end] : writtenRanges) {
                Downgrades::WatchTouch(what, begin, end - begin);
                if (end - begin <= 0x4000u && GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(begin)), static_cast<std::size_t>(end - begin), false)) Downgrades::WatchWords("guest memory when that dispatch is recorded", begin, std::span<const std::byte>(reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(begin)), static_cast<std::size_t>(end - begin)));
            }
        }
        keepNarrowRanges(writtenRanges);
        if (planned.tapping) {
            std::vector<RecordPlans::NoteRange> notes;
            notes.reserve(writtenRanges.size());
            for (const auto& [begin, end] : writtenRanges) notes.push_back({begin, end, 0u, nullptr});
            tapDecisions.Add(RecordPlans::Field::Notes, 0u, RecordPlans::NotesValue(std::move(notes)));
            planned.records.clear();
            for (const auto& record : ownRecords) {
                if (record != nullptr) planned.records.push_back({record, record->generation});
            }
            tapDecisions.Add(RecordPlans::Field::Records, 0u, planned.records.size());
        }
        if (!writtenRanges.empty()) {
            if (planned.tape && RecordPlans::RunNotesEnabled() && ownRecords.empty() && written.empty()) {
                deferRunNotes(writtenRanges, "dispatch writes");
            } else {
                if (planned.tape) RecordPlans::Note(RecordPlans::Count::NotesImmediate, writtenRanges.size());
                Events::NoteRanges(writtenRanges, 0, "dispatch writes");
            }
        }
        restampOwnRecords(ownRecords, writtenRanges);
        if (marksDispatchWrites()) {
            for (const auto& [begin, end] : writtenRanges) {
                MemoryCore::Get().Pages().NoteGpuWritten(begin, end - begin);
            }
        }
        if (splitTimers) totals.dispatchSplit[5] += elapsed(dMark);
        return true;
    }

    std::uint32_t fragmentOutputs(std::span<const Graphics::CompiledShader> shaders) {
        std::uint32_t mask = 0;
        for (const auto& shader : shaders) {
            if (shader.stage != ShaderRecompiler::ShaderStage::Fragment) continue;
            const auto hash = shader.program->spirv.ContentHash();
            const std::pair key{hash.low, hash.high};
            auto found = outputs.find(key);
            if (found == outputs.end()) found = outputs.emplace(key, Bindings::OutputLocations(shader.program->spirv.Words())).first;
            mask |= found->second;
        }
        return mask;
    }

    void prepareDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, const Graphics::DepthTarget& target, std::uint64_t program) {
        startDepth(context, recorder, record, target, program);
        if (record != nullptr && Images::DepthOptimalLayoutEnabled() && record->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED && record->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
            noteDepthInAttachmentLayout(record);
        }
        if (target.htileAddress == 0u || !Images::HtileClearsOn()) return;
        const bool gpuWritten = record->TakeGpuHtileWrite();
        if (!gpuWritten && !record->HtileSaysCleared()) return;
        const auto bytes = record->HtileBytes();
        RouteMemory::OwnedSpan span;
        const bool served = RouteMemory::ServeOwned(context, target.htileAddress, bytes, &span) && span.handle != 0u && target.htileAddress >= span.origin;
        std::string reason = served ? "" : "HTILE memory not resident";
        if (served) {
            const auto commands = recorder.Commands();
            std::vector<std::shared_ptr<void>> kept;
            if (RouteMemory::RecordUploads(commands, kept) != 0u) {
                for (auto& object : kept) recorder.Keep(std::move(object));
            }
        }
        const auto buffer = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle));
        if (gpuWritten && served) {
            if (htileClears == nullptr) htileClears = std::make_unique<Images::HtileClears>(context);
            const Images::HtileClear clear{buffer, target.htileAddress - span.origin, bytes, target.htileStencil, target.clearDepth, target.clearStencil};
            if (htileClears->Apply(recorder, record, clear, reason)) {
                static const bool traced = std::getenv("APS5_RECODE_TRACE_HTILE_CHECKS") != nullptr;
                if (traced && totals.depthGpuHtileClears < 60u) std::fprintf(stderr, "[recode-htile-check] %llu: before program %016llx on record 0x%llx\n", static_cast<unsigned long long>(totals.depthGpuHtileClears), static_cast<unsigned long long>(Downgrades::ProgramHash(program)), static_cast<unsigned long long>(record->Key().address));
                totals.depthGpuHtileClears++;
                if (seen.insert("htile clear checked").second) std::fprintf(stderr, "[recode-depth] first GPU write over HTILE checked for a clear: record 0x%llx htile 0x%llx+0x%llx stencil in tiles %d clear %g/%u\n", static_cast<unsigned long long>(record->Key().address), static_cast<unsigned long long>(target.htileAddress), static_cast<unsigned long long>(bytes), target.htileStencil ? 1 : 0, static_cast<double>(target.clearDepth), static_cast<unsigned>(target.clearStencil));
                record->SetHtileSaysCleared(true);
                noteDepthInAttachmentLayout(record);
            }
        }
        if (!reason.empty()) {
            if (gpuWritten) totals.depthGpuHtileRefusals++;
            else totals.depthHtileExpandRefusals++;
            if (seen.insert("htile clear: " + reason).second) std::fprintf(stderr, "[recode-depth] first refused HTILE %s: %s (record 0x%llx htile 0x%llx+0x%llx)\n", gpuWritten ? "clear" : "expansion", reason.c_str(), static_cast<unsigned long long>(record->Key().address), static_cast<unsigned long long>(target.htileAddress), static_cast<unsigned long long>(bytes));
            if (gpuWritten && Downgrades::Active() && program != 0u) {
                char detail[160];
                std::snprintf(detail, sizeof(detail), "GPU write over HTILE 0x%llx not applied to its depth record: %s", static_cast<unsigned long long>(target.htileAddress), reason.c_str());
                Downgrades::Note(program, Downgrades::Kind::HtileClearRefused, 8u, detail);
            }
        }
        if (!served || !record->HtileSaysCleared()) return;
        const auto commands = recorder.Commands();
        context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, buffer, target.htileAddress - span.origin, bytes, Images::ExpandedHtileWord(target.htileStencil));
        VkPipelineStageFlags htileConsumers = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        if (context.tessellationShader) htileConsumers |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, htileConsumers, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        noteWrittenBack(recorder, target.htileAddress, bytes, false, "HTILE write-backs");
        record->SetHtileSaysCleared(false);
        totals.depthHtileExpanded++;
    }

    bool seedFromPredecessors(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record) {
        const auto predecessors = record->TakePredecessors();
        if (predecessors.empty() || !seedsDepth() || !writesBackDepth()) return false;
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        std::string reason;
        for (const auto& previous : predecessors) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> written;
            if (!surfaceDetiler->WriteBackDepth(recorder, previous, written, reason)) {
                reason = "writing back the superseded record: " + reason;
                break;
            }
            for (const auto& [begin, size] : written) {
                noteWrittenBack(recorder, begin, size, false, "depth write-backs for readers");
                keepColourOver(begin, size);
            }
        }
        if (reason.empty() && surfaceDetiler->SeedDepth(recorder, record, reason)) {
            if (totals.depthSupersedeSeeds++ == 0u) std::fprintf(stderr, "[recode-depth] first record seeded from the record it superseded: 0x%llx from %zu records\n", static_cast<unsigned long long>(record->Key().address), predecessors.size());
            static_cast<void>(record->TakeHtileWrite());
            static_cast<void>(record->TakePlaneWrite());
            record->SetHtileSaysCleared(false);
            return true;
        }
        totals.depthSeedRefusals++;
        if (seen.insert("supersede seed: " + reason).second) std::fprintf(stderr, "[recode-depth] first refused seed from a superseded record: %s (record 0x%llx)\n", reason.c_str(), static_cast<unsigned long long>(record->Key().address));
        return false;
    }

    void writeBackStaleForDepth(const Context& context, const Images::DepthRecord& record, VkImageAspectFlags aspectMask) {
        auto* table = Resolve::Surfaces();
        if (table == nullptr || context.recorder == nullptr || !ownsImages()) return;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> planeRanges;
        if ((aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u && (record.Aspects() & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u && record.PlaneBytes() != 0u) {
            planeRanges.emplace_back(record.Key().address, record.PlaneBytes());
        }
        if ((aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u && (record.Aspects() & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u && record.Key().stencilAddress != 0u && record.StencilBytes() != 0u) {
            planeRanges.emplace_back(record.Key().stencilAddress, record.StencilBytes());
        }
        if (planeRanges.empty()) return;
        if (!pendingGhosts.empty()) flushPendingGhostsIn(context, *context.recorder, planeRanges, 3u);
        for (const auto& surface : table->StaleOverlappingIn(planeRanges)) {
            if (surface->retired) continue;
            if (table->ChangedSinceWrite(*surface)) {
                table->MarkWrittenBack(*surface);
                totals.readerStale++;
                continue;
            }
            applyMetadataClear(context, surface, 0u);
            writeBackOlderFirst(context, *table, surface);
            if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
            std::string reason;
            if (!surfaceDetiler->WriteBack(*context.recorder, surface, reason)) {
                totals.readerWriteBackRefusals++;
                continue;
            }
            const auto writtenAt = surface->stamp;
            noteWrittenBack(*context.recorder, surface->key.address, surface->key.bytes, false, "depth seed write-backs");
            restampAfterWriteBack(*table, surface, writtenAt, true);
            table->MarkWrittenBack(*surface);
            totals.readerWriteBacks++;
            totals.readerWriteBackBytes += surface->key.bytes;
        }
    }

    void retireSurfacesUnderDepthWrite(const Context& context, const Images::DepthRecord& record, VkImageAspectFlags aspectMask) {
        auto* table = Resolve::Surfaces();
        if (table == nullptr || !ownsImages()) return;
        std::array<std::pair<std::uint64_t, std::uint64_t>, 2> planeRanges{};
        std::size_t rangeCount = 0;
        if ((aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u && (record.Aspects() & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u && record.PlaneBytes() != 0u) {
            planeRanges[rangeCount++] = {record.Key().address, record.PlaneBytes()};
        }
        if ((aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u && (record.Aspects() & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u && record.Key().stencilAddress != 0u && record.StencilBytes() != 0u) {
            planeRanges[rangeCount++] = {record.Key().stencilAddress, record.StencilBytes()};
        }
        if (rangeCount != 0u && !pendingGhosts.empty()) {
            clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(planeRanges.data(), rangeCount));
        }
        for (std::size_t index = 0; index < rangeCount; ++index) {
            const auto [begin, bytes] = planeRanges[index];
            static_cast<void>(Events::GpuWrites().Note(begin, bytes, 0u));
            static_cast<void>(Events::Shared().Note(begin, bytes, 0u, "depth target write"));
            for (const auto& other : table->Overlapping(begin, bytes)) {
                if (other == nullptr || other->retired) continue;
                const bool covered = begin <= other->key.address && other->key.address + other->key.bytes <= begin + bytes;
                if (other->mirrorStale && !covered) {
                    std::string why;
                    askOrigin = "depth write";
                    askWrites = true;
                    static_cast<void>(handOverShape(context, *table, other, why));
                } else {
                    table->Retire(other, "depth target write");
                }
            }
        }
    }

    void startDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, const Graphics::DepthTarget& target, std::uint64_t program) {
        const bool fresh = !record->Initialized();
        if (fresh && seedFromPredecessors(context, recorder, record)) return;
        const bool htileWritten = record->TakeHtileWrite();
        const VkImageAspectFlags writtenAspects = record->TakePlaneWrites();
        const bool planeWritten = writtenAspects != 0u;
        if (!fresh && !htileWritten && !planeWritten) return;
        const bool stencil = (record->Aspects() & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u;
        const auto htile = htileWritten && target.htileAddress != 0u ? Images::ReadHtile(target.htileAddress, record->HtileBytes(), target.htileDepthOnly, stencil, target.clearDepth) : Images::HtileState::Written;
        if (htileWritten) {
            if (htile == Images::HtileState::Cleared) {
                if (loadOpClearEnabled() && context.graphicsPipelineLibrary) record->SetPendingClear(target.clearDepth, target.clearStencil);
                else record->Initialize(recorder.Commands(), target.clearDepth, target.clearStencil);
                record->SetHtileSaysCleared(true);
                Images::Depths().NoteCleared();
                retireSurfacesUnderDepthWrite(context, *record, record->Aspects());
                totals.depthHtileClears++;
            } else {
                totals.depthHtileOther++;
            }
        }
        if (!fresh) {
            const VkImageAspectFlags reseedAspects = (htileWritten && htile == Images::HtileState::Cleared) ? 0u : writtenAspects;
            if (reseedAspects == 0u || !seedsDepth()) return;
            writeBackStaleForDepth(context, *record, reseedAspects);
            if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
            std::string refusal;
            if (surfaceDetiler->SeedDepth(recorder, record, refusal, reseedAspects)) {
                if (totals.depthReseeds++ == 0u && seen.insert("depth reseed").second) std::fprintf(stderr, "[recode-depth] first record seeded again after a CPU write into its planes: 0x%llx %ux%u format %d\n", static_cast<unsigned long long>(record->Key().address), record->Key().width, record->Key().height, static_cast<int>(record->Key().format));
                return;
            }
            totals.depthSeedRefusals++;
            if (seen.insert("depth reseed: " + refusal).second) std::fprintf(stderr, "[recode-depth] first refused seed after a CPU write: %s (record 0x%llx %ux%u format %d)\n", refusal.c_str(), static_cast<unsigned long long>(record->Key().address), record->Key().width, record->Key().height, static_cast<int>(record->Key().format));
            if (Downgrades::Active() && program != 0u) {
                char detail[160];
                std::snprintf(detail, sizeof(detail), "depth record 0x%llx kept its content after a CPU write into its planes: %s", static_cast<unsigned long long>(record->Key().address), refusal.c_str());
                Downgrades::Note(program, Downgrades::Kind::DepthSeedRefused, 8u, detail);
            }
            return;
        }
        if (htile != Images::HtileState::Written || !seedsDepth()) {
            if (loadOpClearEnabled() && context.graphicsPipelineLibrary) record->SetPendingClear(target.clearDepth, target.clearStencil);
            else record->Initialize(recorder.Commands(), target.clearDepth, target.clearStencil);
            record->SetHtileSaysCleared(htile == Images::HtileState::Cleared);
            Images::Depths().NoteCleared();
            retireSurfacesUnderDepthWrite(context, *record, record->Aspects());
            return;
        }
        writeBackStaleForDepth(context, *record, record->Aspects());
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        std::string reason;
        if (surfaceDetiler->SeedDepth(recorder, record, reason)) {
            totals.depthSeeds++;
            return;
        }
        totals.depthSeedRefusals++;
        if (seen.insert("depth seed: " + reason).second) std::fprintf(stderr, "[recode-depth] first refused seed from memory: %s (record 0x%llx %ux%u format %d)\n", reason.c_str(), static_cast<unsigned long long>(record->Key().address), record->Key().width, record->Key().height, static_cast<int>(record->Key().format));
        if (Downgrades::Active() && program != 0u) {
            char detail[160];
            std::snprintf(detail, sizeof(detail), "depth record 0x%llx started from its clear value, not memory: %s", static_cast<unsigned long long>(record->Key().address), reason.c_str());
            Downgrades::Note(program, Downgrades::Kind::DepthSeedRefused, 8u, detail);
        }
        if (loadOpClearEnabled() && context.graphicsPipelineLibrary) record->SetPendingClear(target.clearDepth, target.clearStencil);
        else record->Initialize(recorder.Commands(), target.clearDepth, target.clearStencil);
        Images::Depths().NoteCleared();
        retireSurfacesUnderDepthWrite(context, *record, record->Aspects());
    }

    void writeBackDepthRecords(const Context& context, const std::vector<std::shared_ptr<Images::DepthRecord>>& records, std::uint64_t address, std::uint64_t bytes) {
        if (records.empty()) return;
        totals.depthBufferReads++;
        if (seen.insert("depth buffer read").second) std::fprintf(stderr, "[recode-depth] first buffer read of depth record memory: 0x%llx+0x%llx\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
        if (!writesBackDepth()) return;
        for (const auto& record : records) {
            if (!record->Initialized() || !record->TakeDrawn()) continue;
            if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
            std::vector<std::pair<std::uint64_t, std::uint64_t>> written;
            std::string reason;
            if (!surfaceDetiler->WriteBackDepth(*context.recorder, record, written, reason)) {
                record->MarkDrawn();
                totals.depthWriteBackRefusals++;
                if (seen.insert("depth write-back: " + reason).second) std::fprintf(stderr, "[recode-depth] first refused depth write-back: %s (record 0x%llx %ux%u format %d swizzle %u)\n", reason.c_str(), static_cast<unsigned long long>(record->Key().address), record->Key().width, record->Key().height, static_cast<int>(record->Key().format), record->Swizzle());
                continue;
            }
            if (totals.depthWriteBacks++ == 0u) std::fprintf(stderr, "[recode-depth] first depth write-back: record 0x%llx %ux%u format %d pipe-bank xor %u, %zu planes\n", static_cast<unsigned long long>(record->Key().address), record->Key().width, record->Key().height, static_cast<int>(record->Key().format), record->PipeBankXor(), written.size());
            for (const auto& [begin, size] : written) {
                noteWrittenBack(*context.recorder, begin, size, false, "depth write-backs for writers");
                keepColourOver(begin, size);
            }
        }
    }

    void writeBackDepthForReader(const Context& context, std::uint64_t address, std::uint64_t bytes) {
        writeBackDepthRecords(context, Images::Depths().Overlapping(address, bytes), address, bytes);
    }

    static void noteClashWrites(const Resolve::ResolvedDraw& work) {
        if ((!UploadClash::Active() && !MetadataWatch::Active()) || work.stages.empty()) return;
        const auto program = Downgrades::ProgramHash(work.stages.back().program.codeAddress);
        for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
            const auto& use = work.uses[index];
            if (!use.write || use.size == 0u || (index >= work.targetBegin && index < work.targetEnd)) continue;
            UploadClash::NoteWrite(use.address, use.size, program);
            MetadataWatch::CheckWrite(use.address, use.size, false, program);
        }
    }

    void noteMetadataWrites(const Resolve::ResolvedDraw& work) {
        const bool depth = Images::DepthRecordsOn() && Images::HtileClearsOn();
        if (metadataClears == nullptr && !depth) return;
        auto& writes = metadataWritesScratch;
        writes.clear();
        for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
            const auto& use = work.uses[index];
            if (!use.write || use.size == 0u || (index >= work.targetBegin && index < work.targetEnd) || wideWrite(use.size)) continue;
            writes.emplace_back(use.address, use.size);
        }
        if (writes.empty()) return;
        if (metadataClears != nullptr) metadataClears->NoteWrites(writes);
        if (depth && Images::Depths().NoteGpuHtileWritesIn(writes) != 0u) {
            static const bool traced = std::getenv("APS5_RECODE_TRACE_HTILE_CHECKS") != nullptr;
            static std::atomic<std::uint32_t> lines{0};
            if (traced && !work.stages.empty() && lines.fetch_add(1, std::memory_order_relaxed) < 60u) std::fprintf(stderr, "[recode-htile-write] program %016llx writes 0x%llx+0x%llx over a depth record's HTILE\n", static_cast<unsigned long long>(Downgrades::ProgramHash(work.stages.back().program.codeAddress)), static_cast<unsigned long long>(writes.front().first), static_cast<unsigned long long>(writes.front().second));
        }
    }

    void applyMetadataClear(const Context& context, const std::shared_ptr<Images::Surface>& record, std::uint64_t program) {
        if (metadataClears == nullptr || !metadataClears->AnyPending() || record == nullptr || context.recorder == nullptr || !metadataClears->Pending(record->key.address, record->key.bytes)) return;
        if (Images::WatchesRecords()) Images::WatchRecord("metadata clear pending", *record, std::to_string(program));
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        auto* table = Resolve::Surfaces();
        if (vulkan == nullptr || table == nullptr) return;
        if (!vulkan->SupportsStorage() && !metadataClears->CanApplyOptimal(record->key.address, *vulkan)) {
            promoteSurfaceToStorage(context, record, 0u);
            vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
            if (vulkan == nullptr) return;
        }
        if (vulkan->PendingClear()) vulkan->FlushPendingClear(context.recorder->Commands());
        drainSurfaces(context, *context.recorder);
        std::string reason;
        const bool applied = metadataClears->Apply(*context.recorder, record->key.address, *vulkan, reason);
        if (Images::WatchesRecords()) Images::WatchRecord(applied ? "metadata clear applied" : "metadata clear not applied", *record, reason);
        for (const auto& [begin, size] : metadataClears->TakeExpanded()) noteWrittenBack(*context.recorder, begin, size, false, "metadata expansions");
        if (applied || !reason.empty()) {
            context.recorder->Keep(record->device);
            context.recorder->Keep(record);
        }
        if (applied) {
            if (vulkan->OptimalLayout() && vulkan->CurrentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                noteColorInAttachmentLayout(record);
            }
            markRecordWritten(*context.recorder, *table, *record);
            totals.metadataClears++;
            return;
        }
        if (reason.empty()) return;
        if (seen.insert("metadata clear: " + reason).second) std::fprintf(stderr, "[recode-metadata] first refused clear: %s (record 0x%llx %ux%u format %u)\n", reason.c_str(), static_cast<unsigned long long>(record->key.address), record->key.width, record->key.height, record->key.format);
        if (Downgrades::Active() && program != 0u) {
            char detail[160];
            std::snprintf(detail, sizeof(detail), "fast clear of record 0x%llx not applied: %s", static_cast<unsigned long long>(record->key.address), reason.c_str());
            Downgrades::Note(program, Downgrades::Kind::MetadataClearRefused, 0u, detail);
        }
    }

    void writeBackForReaders(const Context& context, const Resolve::ResolvedDraw& work) {
        noteClashWrites(work);
        noteMetadataWrites(work);
        auto* table = Resolve::Surfaces();
        if (table == nullptr || context.recorder == nullptr || !ownsImages()) return;
        auto& readerRanges = readerRangesScratch;
        readerRanges.clear();
        readerRanges.reserve(std::min(work.uses.size(), static_cast<std::size_t>(work.imageBegin)));
        for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
            const auto& use = work.uses[index];
            if (use.write || use.size == 0u || (index >= work.targetBegin && index < work.targetEnd)) continue;
            readerRanges.emplace_back(use.address, use.size);
        }
        if (Images::DepthRecordsOn() && !readerRanges.empty()) {
            const auto depthRecords = Images::Depths().OverlappingIn(readerRanges);
            if (!depthRecords.empty()) writeBackDepthRecords(context, depthRecords, depthRecords.front()->Key().address, 0u);
        }
        triggerShadows(readerRanges, 0u);
        if (!pendingGhosts.empty()) {
            std::uint64_t unattributedProgram = 0u;
            bool anyUnattributedStore = false;
            for (const auto& stage : work.stages) {
                if (shaderHasUnattributedBdaStore(stage)) {
                    anyUnattributedStore = true;
                    unattributedProgram = Downgrades::ProgramHash(stage.program.codeAddress);
                    break;
                }
            }
            if (anyUnattributedStore) {
                const auto beforeCount = totals.pendingGhostsFlushCount[0];
                const auto beforeBytes = totals.pendingGhostsFlushBytes[0];
                static_cast<void>(flushAllPendingGhosts(context, *context.recorder, 0u));
                const auto addedCount = totals.pendingGhostsFlushCount[0] - beforeCount;
                const auto addedBytes = totals.pendingGhostsFlushBytes[0] - beforeBytes;
                if (addedCount != 0u) {
                    auto& entry = totals.pendingGhostsUnattributedPrograms[unattributedProgram];
                    entry.first += addedCount;
                    entry.second += addedBytes;
                }
            } else {
                if (!readerRanges.empty()) flushPendingGhostsIn(context, *context.recorder, readerRanges, 1u);
                if (!work.decodeReads.empty() && !pendingGhosts.empty()) flushPendingGhostsIn(context, *context.recorder, work.decodeReads, 1u);
            }
        }
        if (readerRanges.empty() || !table->OccupiedIn(readerRanges)) return;
        for (const auto& record : table->StaleOverlappingIn(readerRanges)) {
            if (record->retired) continue;
            if (table->ChangedSinceWrite(*record)) {
                table->MarkWrittenBack(*record);
                totals.readerStale++;
                continue;
            }
            applyMetadataClear(context, record, 0u);
            writeBackOlderFirst(context, *table, record);
            if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
            std::string reason;
            if (!surfaceDetiler->WriteBack(*context.recorder, record, reason)) {
                totals.readerWriteBackRefusals++;
                if (seen.insert("reader write-back: " + reason).second) std::fprintf(stderr, "[recode-record] first refused write-back for a buffer reader: %s\n", reason.c_str());
                continue;
            }
            const auto writtenAt = record->stamp;
            noteWrittenBack(*context.recorder, record->key.address, record->key.bytes, false, "reader write-backs");
            restampAfterWriteBack(*table, record, writtenAt, true);
            table->MarkWrittenBack(*record);
            totals.readerWriteBacks++;
            totals.readerWriteBackBytes += record->key.bytes;
        }
    }

    static bool wideWrite(std::uint64_t bytes) {
        static const std::uint64_t limit = [] {
            const char* text = std::getenv("APS5_RECODE_WIDE_WRITES_KEEP_IMAGES");
            return text != nullptr ? static_cast<std::uint64_t>(std::strtoull(text, nullptr, 10)) << 20u : std::uint64_t{0};
        }();
        return limit != 0u && bytes > limit;
    }

    static void keepNarrowRanges(std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) {
        std::erase_if(ranges, [](const auto& range) { return wideWrite(range.second - range.first); });
    }

    void handOverForWriters(const Context& context, const Resolve::ResolvedDraw& work) {
        auto* table = Resolve::Surfaces();
        if (table == nullptr || context.recorder == nullptr || !ownsImages() || !handsOverForWriters()) return;
        auto& writerRanges = writerRangesScratch;
        writerRanges.clear();
        for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
            const auto& use = work.uses[index];
            if (!use.write || use.size == 0u || (index >= work.targetBegin && index < work.targetEnd)) continue;
            if (wideWrite(use.size)) {
                totals.wideWritesKept++;
                continue;
            }
            writerRanges.emplace_back(use.address, use.size);
        }
        if (writerRanges.empty()) return;
        clobberShadows(writerRanges);
        const bool directDispatch = work.operation.kind == OpKind::Dispatch;
        if (!pendingGhosts.empty()) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> flushRanges;
            std::vector<std::pair<std::uint64_t, std::uint64_t>> writeOnlyClobbers;
            for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
                const auto& use = work.uses[index];
                if (!use.write || use.size == 0u || (index >= work.targetBegin && index < work.targetEnd)) continue;
                if (directDispatch && use.writeOnly && !wideWrite(use.size)) writeOnlyClobbers.emplace_back(use.address, use.size);
                else flushRanges.emplace_back(use.address, use.size);
            }
            for (const auto& [readBegin, readBytes] : work.decodeReads) {
                if (readBytes != 0u) flushRanges.emplace_back(readBegin, readBytes);
            }
            if (!flushRanges.empty()) flushPendingGhostsIn(context, *context.recorder, flushRanges, 2u);
            if (!writeOnlyClobbers.empty()) clobberPendingGhostsBounded(context, *context.recorder, writeOnlyClobbers);
        }
        if (Images::DepthRecordsOn() && depthHandOverForWriters()) {
            const auto depthRecords = Images::Depths().OverlappingAspectsIn(writerRanges);
            if (!depthRecords.empty()) {
                for (const auto& [record, aspectMask] : depthRecords) {
                    if (writesBackDepth() && record->Initialized() && record->Drawn()) {
                        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
                        std::vector<std::pair<std::uint64_t, std::uint64_t>> written;
                        std::string reason;
                        if (surfaceDetiler->WriteBackDepth(*context.recorder, record, written, reason, aspectMask)) {
                            if ((aspectMask & record->Aspects()) == record->Aspects()) static_cast<void>(record->TakeDrawn());
                            totals.depthWriteBacks++;
                            totals.depthWriterHandOvers++;
                            for (const auto& [begin, size] : written) {
                                noteWrittenBack(*context.recorder, begin, size, false, "depth write-backs for writers");
                                keepColourOver(begin, size);
                            }
                        } else {
                            totals.depthWriteBackRefusals++;
                        }
                    }
                    record->NotePlaneWrites(aspectMask);
                }
            }
        }
        if (!table->OccupiedIn(writerRanges)) return;
        for (const auto& record : table->GpuNewerOverlappingIn(writerRanges)) {
            if (Downgrades::Active() && !work.stages.empty()) {
                ShapeHandOverKey handOverKey;
                handOverKey.bufferWrite = true;
                handOverKey.programHash = Downgrades::ProgramHash(work.stages.back().program.codeAddress);
                handOverKey.address = record->key.address;
                handOverKey.bytes = record->key.bytes;
                handOverKey.heldWidth = record->key.width;
                handOverKey.heldHeight = record->key.height;
                handOverKey.heldDepth = record->key.depth;
                handOverKey.heldMips = record->key.mips;
                handOverKey.heldFormat = record->key.format;
                totals.shapeHandOvers[handOverKey]++;
            }
            std::string why;
            if (Images::WatchesRecords()) handOverAsk = "buffer write by " + std::to_string(Downgrades::ProgramHash(recordingProgram));
            askOrigin = "buffer write";
            askWrites = true;
            if (shadowsGhosts() && record->mirrorStale && record->gpuNewer) makeShadow(*record, writerRanges);
            const auto recBegin = record->key.address;
            const auto recEnd = recBegin + record->key.bytes;
            const auto maxCoverBytes = std::max(record->key.bytes * 2u, record->key.bytes + 65536u);
            bool writeOnlyCovered = directDispatch && work.uses.size() == 1u && work.uses[0].write && writerRanges.size() == 1u && writerRanges[0].first <= recBegin && writerRanges[0].first + writerRanges[0].second >= recEnd;
            if (writeOnlyCovered) {
                for (const auto& [readBegin, readBytes] : work.decodeReads) {
                    if (readBytes != 0u && readBegin < recEnd && readBegin + readBytes > recBegin) {
                        writeOnlyCovered = false;
                        break;
                    }
                }
            }
            bool hasOverlappingRead = false;
            std::vector<std::pair<std::uint64_t, std::uint64_t>> writeOnlySpans;
            if (!writeOnlyCovered && directDispatch) {
                bool hasCoveringWriteOnly = false;
                for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
                    const auto& use = work.uses[index];
                    if (use.size == 0u || (index >= work.targetBegin && index < work.targetEnd)) continue;
                    const auto useEnd = use.address + use.size;
                    if (use.address >= recEnd || useEnd <= recBegin) continue;
                    if (!use.writeOnly || use.size > maxCoverBytes) {
                        hasOverlappingRead = true;
                        break;
                    }
                    writeOnlySpans.emplace_back(use.address, use.size);
                    if (use.address <= recBegin && useEnd >= recEnd) hasCoveringWriteOnly = true;
                }
                if (!hasOverlappingRead) {
                    for (const auto& [readBegin, readBytes] : work.decodeReads) {
                        if (readBytes != 0u && readBegin < recEnd && readBegin + readBytes > recBegin) {
                            hasOverlappingRead = true;
                            break;
                        }
                    }
                }
                writeOnlyCovered = hasCoveringWriteOnly && !hasOverlappingRead;
            } else if (!writeOnlyCovered) {
                hasOverlappingRead = true;
            }
            if (writeOnlyCovered) {
                record->handedToWrite = true;
                table->Retire(record, "overwritten by write-only buffer dispatch");
                totals.shapesReplaced++;
            } else if (record->mirrorStale) {
                if (pendingGhostsEnabled() && !hasOverlappingRead && !writeOnlySpans.empty()) {
                    static_cast<void>(deferGhost(context, *table, record, writeOnlySpans));
                } else if (pendingGhostsEnabled()) {
                    std::vector<std::pair<std::uint64_t, std::uint64_t>> overlap;
                    const auto addOverlap = [&](std::uint64_t addr, std::uint64_t sz) {
                        if (sz == 0u) return;
                        const auto lo = std::max(recBegin, addr);
                        const auto hi = std::min(recEnd, addr + sz);
                        if (lo < hi) overlap.emplace_back(lo, hi);
                    };
                    for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
                        if (index >= work.targetBegin && index < work.targetEnd) continue;
                        addOverlap(work.uses[index].address, work.uses[index].size);
                    }
                    for (const auto& [readBegin, readBytes] : work.decodeReads) addOverlap(readBegin, readBytes);
                    if (overlap.size() > 1u) {
                        std::ranges::sort(overlap);
                        std::size_t out = 0;
                        for (const auto& span : overlap) {
                            if (out != 0u && span.first <= overlap[out - 1u].second) {
                                overlap[out - 1u].second = std::max(overlap[out - 1u].second, span.second);
                            } else {
                                overlap[out++] = span;
                            }
                        }
                        overlap.resize(out);
                    }
                    std::uint64_t overlapBytes = 0;
                    for (const auto& [lo, hi] : overlap) overlapBytes += hi - lo;
                    const bool unattributed = std::ranges::any_of(work.stages, [&](const Resolve::ResolvedStage& stage) {
                        return shaderHasUnattributedBdaStore(stage);
                    });
                    if (!unattributed && !overlap.empty() && overlapBytes * 4u <= record->key.bytes * 3u && handOverPartialAndDeferGhost(context, *table, record, overlap, why)) {
                    } else {
                        static_cast<void>(handOverShape(context, *table, record, why));
                    }
                } else {
                    static_cast<void>(handOverShape(context, *table, record, why));
                }
            } else {
                table->Retire(record, "buffer write over it");
            }
            totals.writerHandOvers++;
        }
    }

    bool record(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason) {
        noteDrawTargets(draw);
        writtenRecords.clear();
        stageStorageImages.clear();
        if (planned.active && planned.verify && planned.tapping && planned.plan != nullptr && planned.plan->taped && RecordPlans::RecordsCurrent(planned.plan->records)) predictDraw(context, draw, parameters, *planned.plan);
        const bool plainImages = std::ranges::all_of(draw.stages, [](const Resolve::ResolvedStage& stage) { return stage.deferredImages.empty() && !tableImagesDeferred(stage); });
        if (planned.tape) {
            if (tapeReadsPending(draw, &parameters)) flushRunNotes(RecordPlans::Flush::Reader);
            else if (!plainImages) flushRunNotes(RecordPlans::Flush::Images);
        }
        guardStream(draw, false);
        consumeForUses(draw);
        if (!pendingGhosts.empty() && context.recorder != nullptr) {
            std::array<std::pair<std::uint64_t, std::uint64_t>, 3> drawReadRanges{};
            std::size_t drawReadCount = 0;
            if (parameters.indirect.has_value()) {
                const auto argBytes = parameters.indirect->RangeBytes();
                if (parameters.indirect->arguments != 0u && argBytes != 0u) drawReadRanges[drawReadCount++] = {parameters.indirect->arguments, argBytes};
                if (parameters.indirect->countIndirect && parameters.indirect->countAddress != 0u) drawReadRanges[drawReadCount++] = {parameters.indirect->countAddress, sizeof(std::uint32_t)};
            }
            if (parameters.indexed && parameters.indexAddress != 0u && parameters.indexCount != 0u && parameters.indexSize != 0u) {
                drawReadRanges[drawReadCount++] = {parameters.indexAddress, static_cast<std::uint64_t>(parameters.indexCount) * parameters.indexSize};
            }
            if (drawReadCount != 0u) flushPendingGhostsIn(context, *context.recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>>(drawReadRanges.data(), drawReadCount));
        }
        auto preMark = TickClock::now();
        if (planned.tape && tapePreClear(context, draw) && tapeTargetsClear(context, draw)) {
            noteClashWrites(draw);
            noteMetadataWrites(draw);
            totals.preSplit[0] += elapsed(preMark);
        } else {
            if (planned.tape) {
                planned.partial = true;
                planned.emitting = false;
                flushRunNotes(RecordPlans::Flush::Partial);
            }
            if (planned.tapping) tapPre(context, draw);
            writeBackForReaders(context, draw);
            if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 5u);
            totals.preSplit[0] += elapsed(preMark);
            preMark = TickClock::now();
            handOverForWriters(context, draw);
            if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 6u);
            totals.preSplit[1] += elapsed(preMark);
        }
        if (Images::ColorOptimalLayoutEnabled() && draw.state != nullptr && !draw.state->colors.empty()) {
            if (auto* surfaceTable = Resolve::Surfaces(); surfaceTable != nullptr) {
                const bool anyMetaPending = metadataClears != nullptr && metadataClears->AnyPending();
                for (const auto& color : draw.state->colors) {
                    if (color.address == 0u || color.bytes == 0u) continue;
                    const auto colorEnd = color.address + color.bytes;
                    bool colorRead = false;
                    for (std::size_t idx = 0; idx < draw.uses.size(); ++idx) {
                        if (idx >= draw.targetBegin && idx < draw.targetEnd) continue;
                        const auto& use = draw.uses[idx];
                        if (!use.write && use.size != 0u && use.address < colorEnd && color.address < use.address + use.size) {
                            colorRead = true;
                            break;
                        }
                    }
                    if (!colorRead && !anyMetaPending) continue;
                    for (const auto& overlap : surfaceTable->Overlapping(color.address, color.bytes)) {
                        if (overlap == nullptr || overlap->retired || overlap->device == nullptr) continue;
                        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(overlap->device.get());
                        if (vulkan == nullptr || (vulkan->SupportsStorage() && vulkan->AllowsAllFormats())) continue;
                        const bool needsFormatPromote = !vulkan->AllowsFormat(color.format);
                        const bool needsMetaPromote = anyMetaPending && metadataClears->Pending(overlap->key.address, overlap->key.bytes) && !metadataClears->CanApplyOptimal(overlap->key.address, *vulkan);
                        if (colorRead || needsFormatPromote || needsMetaPromote) {
                            promoteSurfaceToStorage(context, overlap, colorRead ? 1u : needsFormatPromote ? 2u : 0u);
                        }
                    }
                }
            }
        }
        if (plainImages) {
            if (!recordWithSlots(context, draw, draw.stages, parameters, reason)) return false;
            tapDrawWrites({}, {});
            return true;
        }
        preMark = TickClock::now();
        emitDerived(RecordPlans::Piece::Images);
        if (stageOverridesScratch.size() < draw.stages.size()) stageOverridesScratch.resize(draw.stages.size());
        for (std::size_t index = 0; index < draw.stages.size(); ++index) {
            stageOverridesScratch[index].tableMap.reset();
            stageOverridesScratch[index].hasWords = false;
        }
        hasStageOverrides = true;
        struct ClearStageOverrides {
            bool& active;
            std::size_t count;
            std::vector<StageOverride>& overrides;
            ~ClearStageOverrides() {
                active = false;
                for (std::size_t index = 0; index < count; ++index) {
                    overrides[index].tableMap.reset();
                    overrides[index].hasWords = false;
                }
            }
        } clearOverrides{hasStageOverrides, draw.stages.size(), stageOverridesScratch};
        auto& written = writtenTexturesScratch;
        written.clear();
        struct ClearWrittenTextures {
            std::vector<std::shared_ptr<Graphics::StorageTexture>>& written;
            ~ClearWrittenTextures() { written.clear(); }
        } clearWritten{written};
        auto& writtenRanges = writtenRangesScratch;
        writtenRanges.clear();
        constexpr auto storageWrite = Heap::RequestFlag::Storage | Heap::RequestFlag::Written;
        std::uint64_t feedbackDepthAddress = 0;
        std::uint64_t feedbackStencilAddress = 0;
        if (Images::DepthOptimalLayoutEnabled() && draw.state != nullptr && draw.state->depth.has_value()) {
            bool activeDepthWritable = draw.state->depthWrite || (draw.state->stencilTest && writesStencil(*draw.state));
            if (!activeDepthWritable && Images::DepthRecordsOn()) {
                bool stencilPlane = false;
                if (auto liveDepth = Images::Depths().At(draw.state->depth->address, stencilPlane); liveDepth != nullptr && liveDepth->PendingClear()) {
                    activeDepthWritable = true;
                }
            }
            if (activeDepthWritable) {
                feedbackDepthAddress = draw.state->depth->address;
                feedbackStencilAddress = draw.state->depth->stencilAddress;
            }
        }
        for (std::size_t index = 0; index < draw.stages.size(); ++index) {
            const auto& stage = draw.stages[index];
            if (stage.deferredImages.empty()) continue;
            if (!bindDeferredImages(context, stage, stageOverridesScratch[index], written, reason, feedbackDepthAddress, feedbackStencilAddress)) return false;
            for (const auto& deferred : stage.deferredImages) {
                if ((deferred.request.flags & storageWrite) != storageWrite) continue;
                try {
                    const auto resource = Graphics::DecodeTextureResource(deferred.request.words);
                    writtenRanges.emplace_back(resource.baseAddress, resource.baseAddress + Graphics::SurfaceGuestBytes(resource));
                } catch (const std::exception&) {
                }
            }
        }
        for (std::size_t index = 0; index < draw.stages.size(); ++index) {
            const auto& stage = draw.stages[index];
            if (!bindTableImages(context, stage, stageOverridesScratch[index].tableMap, reason, feedbackDepthAddress, feedbackStencilAddress)) return false;
        }
        totals.deferredReads++;
        totals.preSplit[2] += elapsed(preMark);
        if (!recordWithSlots(context, draw, draw.stages, parameters, reason)) return false;
        if (planned.tape && (!written.empty() || !writtenRecords.empty())) flushRunNotes(RecordPlans::Flush::Records);
        if (!written.empty() || !writtenRecords.empty()) {
            noteStorageWrites(context, *context.recorder, written);
            totals.drawStorageWrites += written.size() + writtenRecords.size();
        }
        auto ownRecords = std::exchange(writtenRecords, {});
        if (Downgrades::Watching()) {
            for (const auto& [begin, end] : writtenRanges) Downgrades::WatchTouch("a draw storage write outside its records", begin, end - begin);
        }
        keepNarrowRanges(writtenRanges);
        tapDrawWrites(writtenRanges, ownRecords);
        if (!writtenRanges.empty()) {
            if (planned.tape && RecordPlans::RunNotesEnabled() && ownRecords.empty() && written.empty()) {
                deferRunNotes(writtenRanges, "draw writes");
            } else {
                if (planned.tape) RecordPlans::Note(RecordPlans::Count::NotesImmediate, writtenRanges.size());
                Events::NoteRanges(writtenRanges, 0, "draw writes");
            }
        }
        restampOwnRecords(ownRecords, writtenRanges);
        return true;
    }

    void reportForeignOverlap(const Resolve::ResolvedDraw& work, std::size_t index, std::uint64_t codeAddress) {
        static const bool reports = std::getenv("APS5_RECODE_NOTE_SOURCES") != nullptr;
        auto* table = Resolve::Surfaces();
        if (!reports || table == nullptr) return;
        const auto& use = work.uses[index];
        for (const auto& record : table->Overlapping(use.address, use.size)) {
            if (record->retired || !record->gpuNewer || std::ranges::any_of(writtenRecords, [&](const auto& own) { return own.get() == record.get(); })) continue;
            const char* kind = index >= work.targetBegin && index < work.targetEnd ? "target" : index >= work.imageBegin ? "image" : "buffer";
            totals.foreignOverlaps[kind]++;
            if (totals.foreignOverlapLines++ < 24u) std::fprintf(stderr, "[recode-images] dispatch %016llx %s write #%zu (image uses from #%zu) 0x%llx+0x%llx over live GPU-written record 0x%llx+0x%llx %ux%u format %u%s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), kind, index, static_cast<std::size_t>(work.imageBegin), static_cast<unsigned long long>(use.address), static_cast<unsigned long long>(use.size), static_cast<unsigned long long>(record->key.address), static_cast<unsigned long long>(record->key.bytes), record->key.width, record->key.height, record->key.format, wideWrite(use.size) ? " (wide, kept)" : "");
            break;
        }
    }

    void restampOwnRecords(const std::vector<std::shared_ptr<Images::Surface>>& records, const std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) {
        static const bool restamps = std::getenv("APS5_RECODE_OWN_WRITES_NO_RESTAMP") == nullptr;
        auto* table = Resolve::Surfaces();
        if (!restamps || table == nullptr || records.empty() || ranges.empty()) return;
        for (const auto& record : records) {
            if (record == nullptr || record->retired || !record->gpuNewer) continue;
            const auto begin = record->key.address;
            const auto end = begin + record->key.bytes;
            if (std::ranges::none_of(ranges, [&](const auto& range) { return range.first < end && range.second > begin; })) continue;
            table->MarkGpuWritten(*record);
            totals.ownRecordsRestamped++;
        }
    }

    bool recordWithSlots(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, const Pm4::DrawParameters& parameters, std::string& reason) {
        auto* recorder = context.recorder;
        const auto* heap = Resolve::HeapDevice();
        if (recorder == nullptr || heap == nullptr || draw.state == nullptr) {
            reason = "no recorder or heap";
            return false;
        }
        if (!attach(context, reason) || !precheck(draw, parameters, nullptr, reason)) return false;
        if (!prepareGpuImages(context, draw, false, reason)) return false;
        const auto& state = *draw.state;
        const bool isMesh = state.stages.mesh.has_value();
        const bool meshIndirect = isMesh && parameters.indirect.has_value();
        std::optional<Graphics::MeshGrid> meshGrid;
        if (isMesh && !meshIndirect) {
            const auto& mesh = *state.stages.mesh;
            const auto inputSize = mesh.inputPrimitive == 1u ? 1u : mesh.inputPrimitive == 2u ? 2u : 3u;
            if (parameters.indexCount < inputSize || parameters.instanceCount == 0u) {
                totals.meshEmpty++;
                return true;
            }
            const auto step = mesh.inputPrimitive == 5u || mesh.inputPrimitive == 6u ? 1u : inputSize;
            const auto primitives = (parameters.indexCount - inputSize) / step + 1u;
            meshGrid = Graphics::MeshGridFor(context, (primitives - 1u) / mesh.primitivesPerGroup + 1u, parameters.instanceCount);
            if (!meshGrid) {
                reason = "mesh: workgroup count past the device limits";
                return false;
            }
        }
        if (Downgrades::Active() && std::ranges::any_of(state.colors, [](const Graphics::ColorTarget& color) { return color.layers > 1u; }) && layeredTraceLines.fetch_add(1, std::memory_order_relaxed) < 8u) {
            std::string targets;
            for (const auto& color : state.colors) {
                char text[160];
                std::snprintf(text, sizeof(text), " [0x%llx %ux%u slice %u layers %u format %d]", static_cast<unsigned long long>(color.address), color.extent.width, color.extent.height, color.arraySlice, color.layers, static_cast<int>(color.format));
                targets += text;
            }
            std::fprintf(stderr, "[recode-layered] program %016llx render layers %u layer exports 0x%x depth %d:%s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(stages.back().program.codeAddress)), state.renderLayers, state.layerExports, state.depth ? 1 : 0, targets.c_str());
        }
        const bool splitTimers = splitTimersEnabled();
        auto phase = splitTimers ? TickClock::now() : TickClock::time_point{};
        drawingDepth = state.depth ? state.depth->address : 0u;
        drainSurfaces(context, *recorder);
        drawingDepth = 0u;
        if (splitTimers) totals.surfaceNanoseconds += elapsed(phase);
        auto& shaders = shadersScratch;
        shaders.clear();
        for (const auto& stage : stages) shaders.push_back({stage.program.stage, stage.program.result.get(), stage.program.pushOffset});
        auto splitMark = splitTimers ? TickClock::now() : TickClock::time_point{};
        const auto split = [&](std::size_t index) {
            if (!splitTimers) return;
            const auto now = TickClock::now();
            totals.recordSplit[index] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - splitMark).count());
            splitMark = now;
        };
        const auto& attributes = stages.front().program.vertexAttributes;
        Graphics::VertexInputLayout builtVertexInput;
        const Graphics::VertexInputLayout* vertexInputPtr = &builtVertexInput;
        auto& vertexBuffers = vertexBuffersScratch;
        auto& vertexOffsets = vertexOffsetsScratch;
        auto& inputCopies = inputCopiesScratch;
        auto& inputRanges = inputRangesScratch;
        vertexBuffers.clear();
        vertexOffsets.clear();
        inputCopies.clear();
        inputRanges.clear();
        planned.vertexAlignmentsValid = false;
        planned.vertexZeroNullMask = 0;
        planned.vertexFormatKey = 0;
        if (!attributes.empty()) {
            const bool canCacheInput = attributes.size() <= 16u;
            std::array<VertexInputAttrKey, 16> attrKeys{};
            std::size_t vertexSlot = 0;
            bool vertexCacheHit = false;
            std::uint32_t zeroNullMask = 0;
            if (!vertexCacheHit && canCacheInput) {
                std::uint64_t keyHash = static_cast<std::uint64_t>(attributes.size()) * 0x9e3779b97f4a7c15ull;
                for (std::size_t index = 0; index < attributes.size(); ++index) {
                    const auto& attribute = attributes[index];
                    const bool zero = Graphics::VertexFetchUsesZeroBuffer(attribute);
                    const bool nullDesc = Graphics::NullVertexDescriptor(attribute);
                    zeroNullMask |= (zero ? 1u : 0u) << (index * 2u);
                    zeroNullMask |= (nullDesc ? 2u : 0u) << (index * 2u);
                    const std::uint32_t meta = (static_cast<std::uint32_t>(attribute.fetchIndex) & 0xffu)
                        | ((static_cast<std::uint32_t>(attribute.components) & 0xffu) << 8u)
                        | ((static_cast<std::uint32_t>(attribute.formatComponents) & 0xffu) << 16u)
                        | (zero ? (1u << 24u) : 0u)
                        | (nullDesc ? (1u << 25u) : 0u);
                    const std::uint32_t word1High = attribute.resource.fields[1] & 0xffff0000u;
                    const std::uint32_t word3 = attribute.resource.fields[3];
                    attrKeys[index] = {attribute.location, meta, word1High, word3};
                    keyHash ^= static_cast<std::uint64_t>(attribute.location) * 0xbf58476d1ce4e5b9ull
                        ^ (static_cast<std::uint64_t>(meta) << 17u)
                        ^ (static_cast<std::uint64_t>(word1High) << 32u)
                        ^ word3;
                    keyHash *= 0x100000001b3ull;
                }
                vertexSlot = static_cast<std::size_t>(keyHash ^ (keyHash >> 16u)) & (vertexInputCache.size() - 1u);
                const auto& cached = vertexInputCache[vertexSlot];
                if (cached.device == context.device && cached.count == attributes.size() && std::equal(attrKeys.begin(), attrKeys.begin() + attributes.size(), cached.keys.begin())) {
                    bool aligned = true;
                    for (std::size_t index = 0; index < attributes.size(); ++index) {
                        const auto align = cached.alignments[index];
                        if (align != 0u) {
                            const auto addr = vertexAddress(attributes[index]);
                            if (addr == 0u || (addr % align) != 0u) {
                                aligned = false;
                                break;
                            }
                        }
                    }
                    if (aligned) {
                        if (cached.widened) {
                            reason = "widened vertex format";
                            return false;
                        }
                        vertexInputPtr = &cached.layout;
                        vertexCacheHit = true;
                        if (planned.learn) {
                            planned.vertexAlignments = cached.alignments;
                            planned.vertexAlignmentCount = static_cast<std::uint8_t>(attributes.size());
                            planned.vertexAlignmentsValid = true;
                            planned.vertexZeroNullMask = zeroNullMask;
                            planned.vertexFormatKey = stages.front().program.vertexKey;
                        }
                    }
                }
            }
            if (!vertexCacheHit) {
                builtVertexInput = Graphics::BuildVertexInputLayout(context, attributes);
                bool widened = false;
                for (std::size_t index = 0; index < attributes.size(); ++index) {
                    const auto& attribute = attributes[index];
                    if (builtVertexInput.attributes[index].format != Graphics::DecodeVertexFormat(attribute).format) {
                        widened = true;
                        break;
                    }
                }
                if (canCacheInput) {
                    auto& dst = vertexInputCache[vertexSlot];
                    dst.device = context.device;
                    dst.count = static_cast<std::uint32_t>(attributes.size());
                    dst.widened = widened;
                    for (std::size_t index = 0; index < attributes.size(); ++index) {
                        dst.keys[index] = attrKeys[index];
                        const bool zeroOrNull = (attrKeys[index].meta & (3u << 24u)) != 0u;
                        dst.alignments[index] = zeroOrNull ? 0u : static_cast<std::uint8_t>(Graphics::DecodeVertexFormat(attributes[index]).alignment);
                    }
                    dst.layout = builtVertexInput;
                    if (!widened && planned.learn) {
                        planned.vertexAlignments = dst.alignments;
                        planned.vertexAlignmentCount = static_cast<std::uint8_t>(attributes.size());
                        planned.vertexAlignmentsValid = true;
                        planned.vertexZeroNullMask = zeroNullMask;
                        planned.vertexFormatKey = stages.front().program.vertexKey;
                    }
                }
                if (widened) {
                    reason = "widened vertex format";
                    return false;
                }
            }
            for (std::size_t index = 0; index < attributes.size(); ++index) {
                const auto& attribute = attributes[index];
                const auto address = vertexAddress(attribute);
                const auto extentEnd = address + Graphics::VertexBufferExtent(attribute);
                inputRanges.push_back({address, streamClamped(address, extentEnd, unclampedInputEnd(attribute, address, extentEnd)), 0});
                if (static const char* listed = std::getenv("APS5_RECODE_TRACE_DRAW_STATE"); listed != nullptr && *listed != '\0' && Downgrades::ListedHash(listed, Downgrades::ProgramHash(stages.front().program.codeAddress))) {
                    static std::atomic<std::uint32_t> lines{0};
                    if (lines.fetch_add(1, std::memory_order_relaxed) < 400u) std::fprintf(stderr, "[recode-draw-input] program %016llx submission %llu attribute %zu address 0x%llx extent 0x%llx\n", static_cast<unsigned long long>(Downgrades::ProgramHash(stages.front().program.codeAddress)), static_cast<unsigned long long>(draw.operation.submission), index, static_cast<unsigned long long>(address), static_cast<unsigned long long>(Graphics::VertexBufferExtent(attribute)));
                }
            }
            auto& unions = inputUnionsScratch;
            mergeInputsInto(inputRanges, unions);
            auto& unionInputs = unionInputsScratch;
            auto& unionSources = unionSourcesScratch;
            unionInputs.clear();
            unionSources.clear();
            for (std::size_t index = 0; index < unions.size(); ++index) {
                const auto& [begin, end] = unions[index];
                InputSource source = InputSource::Refused;
                std::optional<DrawInput> input;
                if (!replaysInput(context, RecordPlans::Field::Vertex, static_cast<std::uint32_t>(index), begin, end - begin, draw.operation.submission, source, input)) {
                    input = drawInput(context, begin, end - begin, source, draw.operation.submission);
                }
                if (!input) {
                    std::uint64_t committed = 0;
                    for (const auto& [from, to] : GuestMemory::CommittedRanges(begin, static_cast<std::size_t>(end - begin))) committed += to - from;
                    auto& pages = MemoryCore::Get().Pages();
                    char range[192];
                    std::snprintf(range, sizeof(range), " 0x%llx+0x%llx (gpu pending %d, gpu owned %d, gpu written %d, committed 0x%llx, residency %d)", static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end - begin), gpuPending(begin, end - begin) ? 1 : 0, pages.GpuOwnedIn(begin, end - begin).empty() ? 0 : 1, pages.GpuWrittenIn(begin, end - begin) ? 1 : 0, static_cast<unsigned long long>(committed), ResidencyService::Get().Attached() ? 1 : 0);
                    reason = std::string("vertex buffer not imported") + range;
                    if (Downgrades::Active() && inputRefusalLines.fetch_add(1, std::memory_order_relaxed) < 16u) std::fprintf(stderr, "[recode-input] vertex buffer 0x%llx+0x%llx not imported: source %d, gpu pending %d, GPU-owned pages %zu, aliased %d, program %016llx\n", static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end - begin), static_cast<int>(source), gpuPending(begin, end - begin) ? 1 : 0, MemoryCore::Get().Pages().GpuOwnedIn(begin, end - begin).size(), DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(begin), static_cast<std::size_t>(end - begin)) ? 1 : 0, static_cast<unsigned long long>(Downgrades::ProgramHash(stages.back().program.codeAddress)));
                    return false;
                }
                if (source == InputSource::Written && copiesInputs() && end - begin <= writtenCopyLimit()) inputCopies.push_back({begin, end - begin, index});
                if (source != InputSource::Written) compareInput(context, *recorder, begin, end - begin, *input, 0, stages.front().program.codeAddress);
                recorder->NotePendingRead(begin, end - begin, Graphics::Recorder::ReadKind::DrawInput);
                unionInputs.push_back(*input);
                unionSources.push_back(source);
                if (planned.tapping) tapDecisions.Add(RecordPlans::Field::Vertex, static_cast<std::uint32_t>(index), static_cast<std::uint64_t>(source));
            }
            for (const auto& range : inputRanges) {
                countInput(totals, unionSources[range.merged]);
                vertexBuffers.push_back(unionInputs[range.merged].buffer);
                vertexOffsets.push_back(unionInputs[range.merged].offset + (range.begin - unions[range.merged].first));
            }
            totals.inputsMerged += inputRanges.size() - unions.size();
        }
        if (planned.tapping) tapDecisions.Cover(RecordPlans::Field::Vertex);
        split(0);
        auto& views = viewsScratch;
        auto& owners = ownersScratch;
        auto& residents = residentsScratch;
        auto& targetRecords = targetRecordsScratch;
        views.clear();
        owners.clear();
        residents.clear();
        targetRecords.clear();
        struct ClearDrawOwners {
            std::vector<std::shared_ptr<void>>& owners;
            std::vector<std::shared_ptr<Graphics::StorageTexture>>& residents;
            std::vector<std::shared_ptr<Images::Surface>>& targetRecords;
            ~ClearDrawOwners() {
                owners.clear();
                residents.clear();
                targetRecords.clear();
            }
        } clearDrawOwners{owners, residents, targetRecords};
        if (splitTimers) phase = TickClock::now();
        recordingProgram = stages.empty() ? 0u : stages.back().program.codeAddress;
        traceQueue("draw", recordingProgram, static_cast<std::uint32_t>(draw.operation.queue), draw.operation.submission);
        const bool tapeDraw = planned.active && !planned.dispatch && (planned.tape || planned.tapping);
        const bool passTracked = tapeDraw && tracksPass();
        const auto passBefore = passTracked ? tapePassId(*recorder) : RecordPlans::PassId{};
        const bool passOpenBefore = recorder->RenderPassOpen();
        const auto passGenBefore = passOpenBefore ? recorder->RenderPassGeneration() : std::uint64_t{0};
        const auto passSerialBefore = passOpenBefore ? recorder->OpenBatchSerial() : std::uint64_t{0};
        bool memoHit = false;
        const bool memoUsable = std::exchange(targetMemo.valid, false) && !recordsTargets();
        const bool recordMemoUsable = std::exchange(recordTargetMemo.valid, false) && recordsTargets() && memoizesTargets();
        std::shared_ptr<Images::DepthRecord> depthRecord;
        if (!recordMemoUsable) totals.targetMemoRefusals[0]++;
        if (recordMemoUsable && recordTargetsFromMemo(*recorder, state, views, owners, targetRecords, depthRecord)) {
            memoHit = true;
            totals.targetMemoHits++;
            if (!targetRecords.empty()) totals.recordTargetDraws++;
            if (depthRecord != nullptr) totals.depthRecordDraws++;
        } else if (crossPassTargetsFromCache(context, *recorder, state, views, owners, targetRecords, depthRecord)) {
            totals.targetMemoHits++;
        } else if (memoUsable && targetsFromMemo(context, *recorder, state, views, owners, residents)) {
            totals.targetMemoHits++;
        } else {
            if (memoizesTargets()) totals.targetMemoMisses++;
            views.clear();
            owners.clear();
            residents.clear();
            if (recordsTargets() && !state.colors.empty()) {
                std::vector<VkImageView> recordViews;
                for (const auto& color : state.colors) {
                    MetadataWatch::NoteTarget(color);
                    if (Images::MetadataClearsOn()) {
                        if (metadataClears == nullptr) metadataClears = std::make_unique<Images::MetadataClears>(context);
                        metadataClears->NoteTarget(color);
                    }
                    VkImageView view = VK_NULL_HANDLE;
                    auto record = targetRecord(context, color, view);
                    if (targetDetailOn() && !stages.empty() && tracedProgram(Downgrades::ProgramHash(stages.back().program.codeAddress)) && targetDetailLines.fetch_add(1, std::memory_order_relaxed) < 200u) {
                        const auto resource = Graphics::SurfaceForTarget(color);
                        std::fprintf(stderr, "[recode-target-detail] program %016llx slot %zu cb 0x%llx surface 0x%llx resource 0x%llx %ux%u bytes 0x%llx format %d tile %d element %u dcc 0x%llx cmask 0x%llx mip %u slice %u -> %s 0x%llx+0x%llx\n", static_cast<unsigned long long>(Downgrades::ProgramHash(stages.back().program.codeAddress)), static_cast<std::size_t>(&color - state.colors.data()), static_cast<unsigned long long>(color.address), static_cast<unsigned long long>(color.surfaceAddress), static_cast<unsigned long long>(resource.baseAddress), color.extent.width, color.extent.height, static_cast<unsigned long long>(color.bytes), static_cast<int>(color.format), static_cast<int>(color.tileMode), color.elementBytes, static_cast<unsigned long long>(color.dccAddress), static_cast<unsigned long long>(color.cmaskAddress), color.mip, color.arraySlice, record != nullptr ? "record" : "no record", static_cast<unsigned long long>(record != nullptr ? record->key.address : 0u), static_cast<unsigned long long>(record != nullptr ? record->key.bytes : 0u));
                    }
                    if (record != nullptr && !targetTraceList().empty() && !stages.empty() && tracedProgram(Downgrades::ProgramHash(stages.back().program.codeAddress)) && traceTargetRecord(record->key.address, record->key.bytes)) {
                        const auto resource = Graphics::SurfaceForTarget(color);
                        std::fprintf(stderr, "[recode-target] program %016llx color 0x%llx %ux%u mip %u tail %u slice %u extent %ux%u -> record 0x%llx+0x%llx %ux%u mips %u dimension %u\n", static_cast<unsigned long long>(Downgrades::ProgramHash(stages.back().program.codeAddress)), static_cast<unsigned long long>(resource.baseAddress), resource.width, resource.height, color.mip, color.mipTail ? 1u : 0u, color.arraySlice, color.extent.width, color.extent.height, static_cast<unsigned long long>(record->key.address), static_cast<unsigned long long>(record->key.bytes), record->key.width, record->key.height, record->key.mips, record->key.dimension);
                    }
                    if (record != nullptr && !stages.empty()) noteFlipTraceDraw(record.get(), record->key.address, Downgrades::ProgramHash(stages.back().program.codeAddress), draw.operation.queue, draw.operation.submission);
                    if (record == nullptr) break;
                    recordViews.push_back(view);
                    targetRecords.push_back(std::move(record));
                }
                if (targetRecords.size() == state.colors.size()) {
                    views = std::move(recordViews);
                    for (const auto& record : targetRecords) owners.push_back(record->device);
                    totals.recordTargetDraws++;
                } else {
                    targetRecords.clear();
                }
            }
            for (const auto& color : state.colors) {
                if (!targetRecords.empty()) break;
                if (Graphics::AttachmentProxyFormat(context, color.format) != VK_FORMAT_UNDEFINED) {
                    reason = "proxied color format";
                    return false;
                }
                noteRefusedImage(lastTargetRefusal.empty() ? std::string("colour target: not offered to records") : "colour target: " + lastTargetRefusal);
                reason = "colour target without a record: " + (lastTargetRefusal.empty() ? std::string("not offered to records") : lastTargetRefusal);
                return false;
            }
            if (splitTimers) totals.targetColorNanoseconds += elapsed(phase);
            const auto depthStarted = splitTimers ? TickClock::now() : TickClock::time_point{};
            if (state.depth && Images::DepthRecordsOn()) {
                std::string why;
                depthRecord = Images::Depths().Find(context, *state.depth, why);
                if (depthRecord == nullptr && seen.insert("depth: " + why).second) std::fprintf(stderr, "[recode-depth] first refusal: %s (0x%llx %ux%u format %d samples %u slices %u-%u)", why.c_str(), static_cast<unsigned long long>(state.depth->address), state.depth->extent.width, state.depth->extent.height, static_cast<int>(state.depth->format), state.depth->samples, state.depth->firstSlice, state.depth->lastSlice), std::fputc(10, stderr);
                if (depthRecord != nullptr) prepareDepth(context, *recorder, depthRecord, *state.depth, recordingProgram);
                if (depthRecord != nullptr) maybeDumpDepth(context, *recorder, depthRecord, Downgrades::ProgramHash(recordingProgram));
                if (frameCapture().ops != 0u) captureDrawDepth = depthRecord;
            }
            if (depthRecord != nullptr) {
                depthRecord->MarkDrawn();
                views.push_back(depthRecord->View());
                recorder->Keep(depthRecord);
                totals.depthRecordDraws++;
            } else if (state.depth) {
                reason = Images::DepthRecordsOn() ? "depth target without a record" : "depth records are off";
                return false;
            }
            if (splitTimers) totals.targetDepthNanoseconds += elapsed(depthStarted);
        }
        if (!tapeDraw && !memoHit && tapePass.IsOpen()) tapePass.Close();
        bool onPass = false;
        bool passReady = false;
        bool passSeeded = false;
        std::uint64_t seededValue = 0;
        auto passResult = RecordPlans::PassCheck::None;
        if (tapeDraw) {
            onPass = passTracked && memoHit && tapePass.Current(passBefore);
            if (onPass) {
                planned.facts = &tapePass.Facts();
                planned.factsValue = tapePass.Value();
            } else {
                passFactsOf(state, targetRecords, depthRecord, tapeFactsScratch);
                planned.facts = &tapeFactsScratch;
                planned.factsValue = RecordPlans::FactsValue(tapeFactsScratch);
            }
            if (planned.tape && planned.replay) {
                const auto& plan = *planned.plan;
                if (onPass) {
                    passResult = tapePass.Check(plan.targets, plan.targetsValue);
                } else {
                    passResult = plan.targetsValue == planned.factsValue ? RecordPlans::PassCheck::None : RecordPlans::CheckPass(plan.targets, *planned.facts);
                    passSeeded = passTracked;
                    seededValue = plan.targetsValue;
                    if (!passTracked) RecordPlans::NotePassCheck(passResult);
                }
                if (passResult != RecordPlans::PassCheck::None) {
                    plannedMiss(RecordPlans::Miss::Targets);
                    planned.tapeMiss = RecordPlans::Miss::Targets;
                } else {
                    passReady = onPass;
                }
            }
            if (planned.tapping) tapDecisions.Add(RecordPlans::Field::Targets, 0u, planned.factsValue);
        }
        if (depthRecord != nullptr && nanCensus().draws != 0u && !censusWriters().empty()) censusDepth(context, *recorder, depthRecord, Downgrades::ProgramHash(recordingProgram));
        if (!targetRecords.empty() || depthRecord != nullptr) {
            const auto drainStarted = splitTimers ? TickClock::now() : TickClock::time_point{};
            drawingDepth = state.depth ? state.depth->address : 0u;
            drainSurfaces(context, *recorder);
            drawingDepth = 0u;
            if (splitTimers) totals.targetDrainNanoseconds += elapsed(drainStarted);
        }
        const auto& vertexInput = *vertexInputPtr;
        Graphics::PipelineSetLayouts sets;
        sets.split = draw.layout.split;
        sets.heap = heap->Layout();
        std::shared_ptr<Graphics::Pipeline> pipeline;
        if (planned.replay) {
            const auto& plan = *planned.plan;
            const auto* input = static_cast<const Graphics::VertexInputLayout*>(plan.vertexInput.get());
            if (input == nullptr || (input != &vertexInput && !sameVertexInput(*input, vertexInput))) {
                plannedMiss(RecordPlans::Miss::Vertex);
            } else {
                sets.main = handleFrom<VkDescriptorSetLayout>(plan.mainLayout);
                if (sets.split) sets.fragment = handleFrom<VkDescriptorSetLayout>(plan.fragmentLayout);
                if (const auto kept = std::static_pointer_cast<Graphics::Pipeline>(plan.drawPipeline.lock()); kept != nullptr) pipeline = Graphics::TouchCachedPipeline(context, plan.pipelineHash, kept);
                if (pipeline == nullptr) plannedMiss(RecordPlans::Miss::Pipeline);
            }
        }
        std::vector<std::uint32_t> mainKey;
        std::vector<std::uint32_t> fragmentKey;
        std::uint64_t storeHash = 0;
        DrawPipelineFastEntry* fastPipeSlot = nullptr;
        std::uint64_t fastPipeVHash = 0;
        if (pipeline == nullptr && draw.state != nullptr && !stages.empty() && stages.size() <= 4u) {
            std::uint64_t h = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(draw.state.get())) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(sets.heap)) << 7u);
            for (const auto& st : stages) {
                h = (h ^ static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(st.program.result.get())) ^ (static_cast<std::uint64_t>(st.program.pushOffset) << 3u) ^ static_cast<std::uint64_t>(st.program.stage)) * 0x100000001b3ull;
            }
            fastPipeVHash = static_cast<std::uint64_t>(vertexInput.bindings.size()) ^ (static_cast<std::uint64_t>(vertexInput.attributes.size()) << 16u);
            for (const auto& b : vertexInput.bindings) fastPipeVHash = (fastPipeVHash ^ b.binding ^ (static_cast<std::uint64_t>(b.stride) << 8u) ^ (static_cast<std::uint64_t>(b.inputRate) << 32u)) * 0x100000001b3ull;
            for (const auto& a : vertexInput.attributes) fastPipeVHash = (fastPipeVHash ^ a.location ^ (static_cast<std::uint64_t>(a.binding) << 8u) ^ (static_cast<std::uint64_t>(a.format) << 16u) ^ (static_cast<std::uint64_t>(a.offset) << 32u)) * 0x100000001b3ull;
            h ^= fastPipeVHash;
            for (const auto word : draw.layout.keys[0]) h = (h ^ word) * 0x100000001b3ull;
            for (const auto word : draw.layout.keys[1]) h = (h ^ word) * 0x100000001b3ull;
            if (draw.layout.split) h ^= 0x9e3779b97f4a7c15ull;
            fastPipeSlot = &drawPipelineFastCache[static_cast<std::size_t>(h ^ (h >> 17u)) & (drawPipelineFastCache.size() - 1u)];
            if (fastPipeSlot->device == context.device && fastPipeSlot->heap == sets.heap && fastPipeSlot->stateRaw == draw.state.get() && fastPipeSlot->stageCount == stages.size() && fastPipeSlot->split == draw.layout.split && fastPipeSlot->vertexHash == fastPipeVHash && fastPipeSlot->key0 == draw.layout.keys[0] && fastPipeSlot->key1 == draw.layout.keys[1] && !fastPipeSlot->state.expired() && !fastPipeSlot->state.owner_before(draw.state) && !draw.state.owner_before(fastPipeSlot->state)) {
                bool match = sameVertexInput(fastPipeSlot->vertexInput, vertexInput);
                for (std::size_t i = 0; match && i < stages.size(); ++i) {
                    const auto& st = stages[i].program;
                    if (fastPipeSlot->resultRaws[i] != st.result.get() || fastPipeSlot->stages[i] != static_cast<std::uint32_t>(st.stage) || fastPipeSlot->pushOffsets[i] != st.pushOffset || fastPipeSlot->results[i].expired() || fastPipeSlot->results[i].owner_before(st.result) || st.result.owner_before(fastPipeSlot->results[i])) match = false;
                }
                if (match) {
                    if (auto kept = fastPipeSlot->pipeline.lock(); kept != nullptr) {
                        pipeline = Graphics::TouchCachedPipeline(context, fastPipeSlot->pipelineHash, kept);
                        if (pipeline != nullptr) {
                            sets.main = fastPipeSlot->mainLayout;
                            sets.fragment = fastPipeSlot->fragmentLayout;
                            storeHash = fastPipeSlot->pipelineHash;
                        }
                    }
                }
            }
        }
        if (pipeline == nullptr) {
            sets.main = setLayoutFast(context, draw, 0);
            if (sets.split) sets.fragment = setLayoutFast(context, draw, 1);
            mainKey = layoutKeyFor(draw, 0);
            fragmentKey = layoutKeyFor(draw, 1);
            sets.mainKey = mainKey;
            sets.fragmentKey = fragmentKey;
        }
        if (splitTimers) {
            totals.targetNanoseconds += elapsed(phase);
            phase = TickClock::now();
        }
        if (pipeline == nullptr) {
            pipeline = Graphics::CachedPipeline(context, state, vertexInput, sets, shaders, VK_IMAGE_LAYOUT_GENERAL, nullptr, &storeHash);
            if (pipeline != nullptr && fastPipeSlot != nullptr && storeHash != 0u) {
                fastPipeSlot->device = context.device;
                fastPipeSlot->heap = sets.heap;
                fastPipeSlot->stateRaw = draw.state.get();
                fastPipeSlot->state = draw.state;
                fastPipeSlot->stageCount = static_cast<std::uint32_t>(stages.size());
                fastPipeSlot->split = draw.layout.split;
                fastPipeSlot->vertexHash = fastPipeVHash;
                fastPipeSlot->vertexInput = vertexInput;
                fastPipeSlot->key0 = draw.layout.keys[0];
                fastPipeSlot->key1 = draw.layout.keys[1];
                fastPipeSlot->mainLayout = sets.main;
                fastPipeSlot->fragmentLayout = sets.fragment;
                fastPipeSlot->pipelineHash = storeHash;
                fastPipeSlot->pipeline = pipeline;
                for (std::size_t i = 0; i < stages.size(); ++i) {
                    const auto& st = stages[i].program;
                    fastPipeSlot->resultRaws[i] = st.result.get();
                    fastPipeSlot->results[i] = st.result;
                    fastPipeSlot->stages[i] = static_cast<std::uint32_t>(st.stage);
                    fastPipeSlot->pushOffsets[i] = st.pushOffset;
                }
            }
        }
        const auto pipelineSpent = splitTimers ? elapsed(phase) : std::uint64_t{0};
        totals.graphicsPipelineNanoseconds += pipelineSpent;
        if (pipelineSpent >= 1000000u && Downgrades::Active()) {
            for (const auto& stage : stages) Downgrades::NoteCompile(stage.program.codeAddress, pipelineSpent);
        }
        if (pipeline == nullptr) {
            reason = "no pipeline";
            return false;
        }
        const bool meshWindow = Graphics::UsesMeshWindow(shaders);
        if (meshWindow) Graphics::PrepareMeshWindow(context);
        passReady = passReady && planned.replay;
        const auto framebufferExtent = ((static_cast<std::uint64_t>(state.renderExtent.width) << 32u) | state.renderExtent.height) ^ (static_cast<std::uint64_t>(state.renderLayers) << 48u);
        std::shared_ptr<Graphics::Framebuffer> framebuffer;
        bool framebufferFromPass = false;
        if (passReady) {
            if (auto kept = tapePass.Framebuffer(reinterpret_cast<std::uintptr_t>(pipeline.get()), framebufferExtent); kept != nullptr) {
                framebuffer = std::static_pointer_cast<Graphics::Framebuffer>(std::move(kept));
                framebufferFromPass = true;
            }
        }
        if (framebuffer == nullptr) framebuffer = pipeline->AcquireFramebuffer(views, owners, state.renderExtent, state.renderLayers);
        std::optional<Graphics::State> maskedMade;
        const std::optional<Graphics::State>* maskedFrom = planned.replay ? static_cast<const std::optional<Graphics::State>*>(planned.plan->masked.get()) : nullptr;
        std::uint32_t outputMask = 0;
        if (maskedFrom == nullptr) {
            outputMask = fragmentOutputs(shaders);
            maskedMade = maskedOutputs(state, outputMask);
            maskedFrom = &maskedMade;
        }
        const auto& masked = *maskedFrom;
        if (plannedCaptures()) notePlannedDraw(sets, pipeline, storeHash, vertexInput, masked, outputMask);
        split(1);

        recorder->OpenBatch();
        const auto serial = recorder->OpenBatchSerial();
        const auto completed = recorder->CompletedThrough();
        split(2);
        auto& copiedInputs = copiedInputsScratch;
        copiedInputs.clear();
        for (const auto& copy : inputCopies) {
            auto input = copiedInput(copiedInputs, copy.address, copy.bytes, serial, completed);
            if (!input && copy.merged < unionInputsScratch.size() && unionInputsScratch[copy.merged].buffer == VK_NULL_HANDLE) {
                emitFallback(RecordPlans::EmitMiss::InputClass);
                InputSource source = InputSource::Refused;
                input = drawInput(context, copy.address, copy.bytes, source, draw.operation.submission);
                if (!input) {
                    reason = "vertex buffer not imported after a refused input copy";
                    return false;
                }
            }
            if (!input) {
                StreamMemory::Demote(copy.address, copy.bytes, StreamReason::CopyRefused);
                continue;
            }
            for (std::size_t index = 0; index < inputRanges.size(); ++index) {
                if (inputRanges[index].merged != copy.merged) continue;
                vertexBuffers[index] = input->buffer;
                vertexOffsets[index] = input->offset + (inputRanges[index].begin - copy.address);
                totals.inputsCopied++;
            }
        }
        std::array<VkDescriptorSet, 2> descriptorSets{};
        std::array<std::array<std::uint32_t, 8>, 2> setDynamicOffsets{};
        std::array<std::uint32_t, 2> setDynamicCounts{};
        VkBuffer pageTableHandle = VK_NULL_HANDLE;
        VkBuffer faultHandle = VK_NULL_HANDLE;
        const std::uint32_t setCount = sets.split ? 2u : 1u;
        bool anyWritten = false;
        for (std::uint32_t set = 0; set < setCount; ++set) {
            const auto layout = set == 0u ? sets.main : sets.fragment;
            StaticSetEntry* staticSlot = nullptr;
            StaticSetEntry staticKey;
            std::array<const Bindings::Binding*, 8> dynamicBindings{};
            std::uint32_t dynamicBindingCount = 0;
            const bool emittedSet = emitStaticSet(context, draw, stages, set, serial, completed, pageTableHandle, descriptorSets[set]);
            const bool reusedSet = emittedSet || tryReuseStaticSet(context, draw, stages, set, layout, serial, completed, pageTableHandle, faultHandle, descriptorSets[set], staticSlot, staticKey, &dynamicBindings, &dynamicBindingCount);
            if (!reusedSet) {
                descriptorSets[set] = staticSlot != nullptr ? allocateStaticSet(context, layout) : allocateSet(context, layout, serial, completed);
                if (!writeSet(context, draw, stages, set, descriptorSets[set], serial, completed, pageTableHandle, reason, !anyWritten, false, &faultHandle)) return false;
                anyWritten = true;
                if (staticSlot != nullptr) {
                    staticKey.set = descriptorSets[set];
                    *staticSlot = staticKey;
                }
            }
            if (!emittedSet) rememberStaticSet(context, draw, stages, set, serial, completed, pageTableHandle, descriptorSets[set], reusedSet || staticSlot != nullptr);
            if (dynamicWordsEnabled()) {
                const auto emitDynamic = [&](const Bindings::Binding& binding) {
                    if (setDynamicCounts[set] >= setDynamicOffsets[set].size()) {
                        reason = "too many dynamic word bindings";
                        return false;
                    }
                    if (!writeWordsToRing(context, stages, binding, serial, completed, setDynamicOffsets[set][setDynamicCounts[set]], reason)) {
                        emitFallback(RecordPlans::EmitMiss::RingFull);
                        return false;
                    }
                    noteEmitBlock(stages, binding, set * 8u + setDynamicCounts[set]);
                    ++setDynamicCounts[set];
                    return true;
                };
                if (reusedSet && !emittedSet) {
                    for (std::uint32_t dynIdx = 0; dynIdx < dynamicBindingCount; ++dynIdx) {
                        if (!emitDynamic(*dynamicBindings[dynIdx])) return false;
                    }
                } else {
                    for (const auto& binding : draw.layout.bindings) {
                        if (binding.set != set || !isDynamicWordsBinding(binding)) continue;
                        if (!emitDynamic(binding)) return false;
                    }
                }
            }
        }
        if (anyWritten && !writeSetWrites.empty()) {
            const auto updateFn = updateDescriptorSetsFn != nullptr ? updateDescriptorSetsFn : context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets");
            updateFn(context.device, static_cast<std::uint32_t>(writeSetWrites.size()), writeSetWrites.data(), 0u, nullptr);
        }
        split(3);

        std::array<std::byte, Graphics::PipelinePushConstantBytes> block{};
        for (std::size_t index = 0; index < stages.size(); ++index) {
            const auto& push = stageWords(index, stages[index]).pushConstants;
            if (push.empty()) continue;
            if (shaders[index].pushConstantOffset + push.size() > block.size()) {
                reason = "push data outside the block";
                return false;
            }
            std::memcpy(block.data() + shaders[index].pushConstantOffset, push.data(), push.size());
            servePushKnownBuffers(context, stages[index], std::span(block).subspan(shaders[index].pushConstantOffset), serial, completed);
        }
        VkShaderStageFlags pushStages = Graphics::PushConstantStages(shaders);
        if (draw.state->stages.tessellation) {
            for (const auto& shader : shaders) {
                const auto bytes = shader.program->pushConstants.size();
                if (bytes != 0u && shader.pushConstantOffset < Graphics::PipelinePushSlotBytes && shader.pushConstantOffset + bytes > ShaderRecompiler::TessellationLevelPushOffsetBytes) {
                    reason = "tessellation: stage push data overlaps the tessellation levels";
                    return false;
                }
            }
            const std::array<float, ShaderRecompiler::TessellationLevelPushBytes / 4> levels{draw.state->stages.minTessellationLevel, draw.state->stages.maxTessellationLevel};
            std::memcpy(block.data() + ShaderRecompiler::TessellationLevelPushOffsetBytes, levels.data(), sizeof(levels));
            totals.tessellationDraws++;
        }
        if (isMesh) {
            for (const auto& shader : shaders) {
                const auto bytes = shader.program->pushConstants.size();
                if (bytes != 0u && shader.pushConstantOffset < Graphics::PipelinePushSlotBytes && shader.pushConstantOffset + bytes > ShaderRecompiler::MeshDrawPushOffsetBytes) {
                    reason = "mesh: stage push data overlaps the mesh draw words";
                    return false;
                }
            }
            totals.meshDraws++;
        }

        VkBuffer argumentBuffer = VK_NULL_HANDLE;
        VkDeviceSize argumentOffset = 0;
        VkDeviceAddress meshArgDeviceAddress = 0;
        std::shared_ptr<Graphics::Buffer> meshArgumentOwned;
        const bool meshRestartWanted = isMesh && parameters.indexed && state.primitiveRestart && (state.stages.mesh->inputPrimitive == 5u || state.stages.mesh->inputPrimitive == 6u);
        bool meshRestartActive = false;
        struct MeshRestartDispatch {
            VkDeviceAddress source = 0;
            VkDeviceAddress destination = 0;
            std::uint32_t indexCount = 0;
            std::uint32_t indexSize = 0;
        };
        std::optional<MeshRestartDispatch> meshRestartPatch;
        std::vector<std::uint32_t> cpuRestartTable;
        VkDeviceAddress gpuRestartSource = 0;
        std::uint32_t restartIndexCount = parameters.indexCount;
        if (meshRestartWanted && parameters.indexCount != 0u && parameters.indexSize != 0u) {
            if (!context.bufferDeviceAddress) {
                reason = "mesh restart table requires buffer device address";
                return false;
            }
            auto indexBytes = static_cast<std::size_t>(restartIndexCount) * parameters.indexSize;
            static const bool clampsIndirectIndices = std::getenv("APS5_RECODE_NO_INDIRECT_INDEX_CLAMP") == nullptr;
            if (parameters.indirect && clampsIndirectIndices && !GuestMemory::Accessible(reinterpret_cast<const std::byte*>(parameters.indexAddress), indexBytes, false)) {
                const auto committed = GuestMemory::CommittedRanges(parameters.indexAddress, indexBytes);
                if (!committed.empty() && committed.front().first == parameters.indexAddress) {
                    const auto held = static_cast<std::size_t>(committed.front().second - committed.front().first) / parameters.indexSize * parameters.indexSize;
                    if (held != 0u && held < indexBytes) {
                        indexBytes = held;
                        restartIndexCount = static_cast<std::uint32_t>(held / parameters.indexSize);
                    }
                }
            }
            const auto* indexPtr = reinterpret_cast<const std::byte*>(parameters.indexAddress);
            if (!Graphics::Recorder::SnapshotWriteOverlaps(parameters.indexAddress, indexBytes) && recorder->PendingLeaseSerial(parameters.indexAddress, indexBytes) == 0u && !gpuPending(parameters.indexAddress, indexBytes) && MemoryCore::Get().Pages().GpuOwnedIn(parameters.indexAddress, indexBytes).empty() && !MemoryCore::Get().Pages().GpuWrittenIn(parameters.indexAddress, indexBytes) && GuestMemory::Accessible(indexPtr, indexBytes, false)) {
                cpuRestartTable = Graphics::MeshRestartTable(std::span<const std::byte>(indexPtr, indexBytes), parameters.indexSize);
            } else {
                const auto mirrored = ResidencyService::Get().MirrorSpan(parameters.indexAddress, indexBytes);
                if (!mirrored.has_value() || mirrored->address == 0u) {
                    reason = "mesh strip indices not in the mirror";
                    return false;
                }
                gpuRestartSource = mirrored->address;
                recorder->NotePendingRead(parameters.indexAddress, indexBytes, Graphics::Recorder::ReadKind::DrawInput);
            }
        }
        const auto allocateMeshArgumentBytes = [&](std::size_t totalBytes, std::byte*& hostBytesOut) -> bool {
            if (ringAddress != 0u && totalBytes <= (RingBytes >> 3u)) {
                if (const auto placed = space->Allocate(totalBytes, serial, completed); placed.has_value()) {
                    argumentBuffer = ring->Handle();
                    argumentOffset = *placed;
                    meshArgDeviceAddress = ringAddress + *placed;
                    hostBytesOut = ring->Bytes().data() + *placed;
                    return true;
                }
            }
            if (!context.bufferDeviceAddress) {
                reason = "mesh arguments require buffer device address";
                return false;
            }
            meshArgumentOwned = std::make_shared<Graphics::Buffer>(context, totalBytes, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
            argumentBuffer = meshArgumentOwned->Handle();
            argumentOffset = 0u;
            meshArgDeviceAddress = meshArgumentOwned->DeviceAddress();
            hostBytesOut = meshArgumentOwned->Bytes().data();
            return true;
        };
        std::optional<DrawInput> indirectCount;
        std::optional<ArgumentPatch> argumentPatch;
        struct MeshArgumentDispatch {
            VkDeviceAddress source = 0;
            VkDeviceAddress destination = 0;
            Graphics::MeshArgumentRules rules{};
        };
        std::optional<MeshArgumentDispatch> meshArgumentPatch;
        auto indirectClass = RecordPlans::Indirect::None;
        bool prepatched = false;
        if (parameters.indirect) {
            using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
            const auto& args = *parameters.indirect;
            const auto bytes = static_cast<std::size_t>(args.RangeBytes());
            const bool rewritten = args.vertexRule == Rule::Constant || args.instanceRule == Rule::Constant;
            const auto* source = reinterpret_cast<const std::byte*>(args.arguments);
            const bool drawsAnyCount = !indirectCountGuardEnabled();
            if (!meshIndirect && indirectPrepatchEnabled()) {
                const PrepatchedArgumentKey key{draw.operation.queue, draw.operation.submission, draw.operation.packetOffset};
                if (const auto found = prepatchedArguments.find(key); found != prepatchedArguments.end()) {
                    if (found->second.serial == serial && found->second.bytes == bytes) {
                        argumentBuffer = ring->Handle();
                        argumentOffset = found->second.ringOffset;
                        totals.mirrorArguments++;
                        prepatched = true;
                    }
                    prepatchedArguments.erase(found);
                }
            }
            if (prepatched) {
                indirectClass = RecordPlans::Indirect::Prepatched;
            } else if (meshIndirect) {
                indirectClass = RecordPlans::Indirect::Mesh;
                if (ringAddress == 0u && !context.bufferDeviceAddress) {
                    reason = "mesh indirect requires buffer device address";
                    return false;
                }
                const std::size_t extraRestartBytes = !cpuRestartTable.empty() ? sizeof(std::uint32_t) * (cpuRestartTable.size() + 1u) : gpuRestartSource != 0u ? sizeof(std::uint32_t) * (static_cast<std::size_t>(restartIndexCount) + 1u) : 0u;
                const auto rules = Graphics::MeshArgumentRulesFor(context, *state.stages.mesh, parameters);
                std::byte* hostBytes = nullptr;
                if (!Graphics::Recorder::SnapshotWriteOverlaps(args.arguments, bytes) && recorder->PendingLeaseSerial(args.arguments, bytes) == 0u && !gpuPending(args.arguments, bytes) && MemoryCore::Get().Pages().GpuOwnedIn(args.arguments, bytes).empty() && GuestMemory::Accessible(source, bytes, false)) {
                    const auto resolved = Graphics::ResolveMeshArguments(Pm4::ReadDrawArguments(args, 0), rules);
                    if (!allocateMeshArgumentBytes(sizeof(resolved) + extraRestartBytes, hostBytes)) return false;
                    std::memcpy(hostBytes, &resolved, sizeof(resolved));
                    totals.snapshotArguments++;
                } else {
                    const auto mirrored = ResidencyService::Get().MirrorSpan(args.arguments, bytes);
                    const VkDeviceAddress sourceDevice = mirrored.has_value() && mirrored->handle != 0u ? mirrored->address : 0u;
                    if (sourceDevice == 0u) {
                        reason = "mesh indirect arguments not in the mirror";
                        return false;
                    }
                    if (!allocateMeshArgumentBytes(sizeof(Graphics::MeshArguments) + extraRestartBytes, hostBytes)) return false;
                    recorder->NotePendingRead(args.arguments, bytes, Graphics::Recorder::ReadKind::Indirect);
                    meshArgumentPatch = MeshArgumentDispatch{sourceDevice, meshArgDeviceAddress, rules};
                    totals.mirrorArguments++;
                }
                if (!cpuRestartTable.empty()) {
                    const auto length = static_cast<std::uint32_t>(cpuRestartTable.size());
                    std::memcpy(hostBytes + ShaderRecompiler::MeshArgumentBytes, &length, sizeof(length));
                    std::memcpy(hostBytes + ShaderRecompiler::MeshArgumentBytes + sizeof(length), cpuRestartTable.data(), cpuRestartTable.size() * sizeof(std::uint32_t));
                    meshRestartActive = true;
                } else if (gpuRestartSource != 0u) {
                    meshRestartPatch = MeshRestartDispatch{gpuRestartSource, meshArgDeviceAddress, restartIndexCount, parameters.indexSize};
                    meshRestartActive = true;
                }
            } else if (!args.countIndirect && !Graphics::Recorder::SnapshotWriteOverlaps(args.arguments, bytes) && recorder->PendingLeaseSerial(args.arguments, bytes) == 0u && !gpuPending(args.arguments, bytes) && MemoryCore::Get().Pages().GpuOwnedIn(args.arguments, bytes).empty() && GuestMemory::Accessible(source, bytes, false)) {
                std::vector<std::byte> copy(source, source + bytes);
                for (std::uint32_t record = 0; record < args.count; ++record) {
                    const auto base = static_cast<std::size_t>(record) * args.stride;
                    if (args.vertexRule == Rule::Constant) std::memcpy(copy.data() + base + args.VertexDwordOffset(), &args.vertexConstant, 4);
                    if (args.instanceRule == Rule::Constant) std::memcpy(copy.data() + base + args.InstanceDwordOffset(), &args.instanceConstant, 4);
                    if (base + 8u <= copy.size()) {
                        std::uint32_t words[2] = {};
                        std::memcpy(words, copy.data() + base, sizeof(words));
                        const auto work = static_cast<std::uint64_t>(words[0]) * words[1];
                        lastHangDrawWork += work;
                        if (work > RefusedIndirectDrawWork && !drawsAnyCount) {
                            const std::uint32_t none = 0;
                            std::memcpy(copy.data() + base + 4u, &none, sizeof(none));
                            const auto program = stages.empty() ? 0u : stages.back().program.codeAddress;
                            char detail[160];
                            std::snprintf(detail, sizeof(detail), "record %u of %u at 0x%llx holds elements %u instances %u; drawn with no instances", record, args.count, static_cast<unsigned long long>(args.arguments), words[0], words[1]);
                            Downgrades::Note(program, Downgrades::Kind::IndirectCountRefused, 0u, detail);
                            static std::atomic<std::uint32_t> refusedShown{0};
                            if (refusedShown.fetch_add(1, std::memory_order_relaxed) < 32u) std::fprintf(stderr, "[recode-arguments] %016llx indirect draw refused: %s (queue 0x%x submission %llu, GPU-written page %d)\n", static_cast<unsigned long long>(Downgrades::ProgramHash(program)), detail, draw.operation.queue, static_cast<unsigned long long>(draw.operation.submission), MemoryCore::Get().Pages().GpuWrittenIn(args.arguments, bytes) ? 1 : 0);
                        }
                    }
                    if (argumentCensusOn() && Downgrades::Active() && base + 8u <= copy.size()) {
                        std::uint32_t elements = 0;
                        std::uint32_t instances = 0;
                        std::memcpy(&elements, copy.data() + base, 4);
                        std::memcpy(&instances, copy.data() + base + 4, 4);
                        noteArgumentCensus(stages.empty() ? 0u : stages.back().program.codeAddress, elements, instances, 1u);
                    }
                }
                const auto offset = ringWrite(copy, serial, completed);
                if (!offset.has_value()) {
                    reason = "ring full";
                    return false;
                }
                argumentBuffer = ring->Handle();
                argumentOffset = *offset;
                totals.snapshotArguments++;
                indirectClass = RecordPlans::Indirect::Snapshot;
            } else {
                indirectClass = args.countIndirect ? RecordPlans::Indirect::Count : RecordPlans::Indirect::Mirror;
                if (rewritten && !PatchableArguments(args)) {
                    reason = "constant rule on GPU-written arguments the patch does not take";
                    return false;
                }
                const auto readInput = [&](std::uint64_t address, std::uint64_t size, bool& mirrored) -> std::optional<DrawInput> {
                    mirrored = false;
                    if (mirrorPart("args")) {
                        if (auto input = mirrorInput(address, size)) {
                            mirrored = true;
                            return input;
                        }
                        if (gpuPending(address, size)) return std::nullopt;
                    }
                    return std::nullopt;
                };
                bool argumentsMirrored = false;
                const auto argumentInput = readInput(args.arguments, bytes, argumentsMirrored);
                if (!argumentInput) {
                    reason = "indirect arguments not in the mirror";
                    return false;
                }
                if (args.countIndirect) {
                    if (!context.drawIndirectCount) {
                        reason = "no indirect count";
                        return false;
                    }
                    bool countMirrored = false;
                    indirectCount = readInput(args.countAddress, sizeof(std::uint32_t), countMirrored);
                    if (!indirectCount) {
                        reason = "indirect count neither in the mirror nor imported";
                        return false;
                    }
                    if (!countMirrored) recorder->NotePendingRead(args.countAddress, sizeof(std::uint32_t), Graphics::Recorder::ReadKind::Indirect);
                }
                if (argumentsMirrored) totals.mirrorArguments++;
                else recorder->NotePendingRead(args.arguments, bytes, Graphics::Recorder::ReadKind::Indirect);
                argumentBuffer = argumentInput->buffer;
                argumentOffset = argumentInput->offset;
                const bool needsGpuPatch = (rewritten || minOneInstance() || !drawsAnyCount) && !args.countIndirect && ringAddress != 0u && PatchableArguments(args);
                const auto mirrored = needsGpuPatch ? ResidencyService::Get().MirrorSpan(args.arguments, bytes) : std::nullopt;
                const VkDeviceAddress sourceDevice = mirrored.has_value() && mirrored->handle == reinterpret_cast<std::uintptr_t>(argumentBuffer) && mirrored->offset == argumentOffset ? mirrored->address : 0u;
                if ((rewritten || sourceDevice != 0u) && bytes != 0u) {
                    const auto placed = space->Allocate(bytes, serial, completed);
                    if (!placed.has_value()) {
                        reason = "ring full";
                        return false;
                    }
                    argumentPatch = ArgumentPatch{argumentBuffer, argumentOffset, *placed, sourceDevice};
                    argumentBuffer = ring->Handle();
                    argumentOffset = *placed;
                    if (indirectClass == RecordPlans::Indirect::Mirror) indirectClass = RecordPlans::Indirect::Patched;
                }
            }
            totals.indirect++;
        }
        planned.indirect = indirectRulesOf(parameters, indirectClass, argumentPatch.has_value() && argumentPatch->sourceDevice != 0u);
        if (planned.plan != nullptr && ((planned.tape && planned.replay) || planned.verify) && RecordPlans::CheckIndirect(planned.plan->indirect, planned.indirect) != RecordPlans::IndirectCheck::Holds) {
            const bool taped = planned.tape;
            plannedMiss(RecordPlans::Miss::IndirectClass);
            passReady = false;
            if (taped) planned.tapeMiss = RecordPlans::Miss::IndirectClass;
        }
        if (isMesh && !meshIndirect && (!cpuRestartTable.empty() || gpuRestartSource != 0u)) {
            const std::size_t extraRestartBytes = !cpuRestartTable.empty() ? sizeof(std::uint32_t) * (cpuRestartTable.size() + 1u) : sizeof(std::uint32_t) * (static_cast<std::size_t>(restartIndexCount) + 1u);
            std::byte* hostBytes = nullptr;
            if (!allocateMeshArgumentBytes(ShaderRecompiler::MeshArgumentBytes + extraRestartBytes, hostBytes)) return false;
            const Graphics::MeshArguments resolved{0u, 0u, 0u, parameters.indexCount, 0u};
            std::memcpy(hostBytes, &resolved, sizeof(resolved));
            if (!cpuRestartTable.empty()) {
                const auto length = static_cast<std::uint32_t>(cpuRestartTable.size());
                std::memcpy(hostBytes + ShaderRecompiler::MeshArgumentBytes, &length, sizeof(length));
                std::memcpy(hostBytes + ShaderRecompiler::MeshArgumentBytes + sizeof(length), cpuRestartTable.data(), cpuRestartTable.size() * sizeof(std::uint32_t));
                meshRestartActive = true;
            } else {
                meshRestartPatch = MeshRestartDispatch{gpuRestartSource, meshArgDeviceAddress, restartIndexCount, parameters.indexSize};
                meshRestartActive = true;
            }
        }
        if (isMesh) {
            const auto firstVertex = parameters.indirect ? parameters.indirect->vertexConstant : parameters.firstVertex;
            const auto firstInstance = parameters.indirect ? parameters.indirect->instanceConstant : parameters.firstInstance;
            const std::uint32_t layerStride = meshGrid ? meshGrid->layerStride : 0u;
            const std::array<std::uint32_t, ShaderRecompiler::MeshDrawPushBytes / 4> words{parameters.indexCount, firstVertex, firstInstance, (parameters.indexed ? parameters.indexSize | (meshRestartActive ? ShaderRecompiler::MeshIndexRestartTable : 0u) : 0u) | layerStride << ShaderRecompiler::MeshLayerStrideShift, static_cast<std::uint32_t>(meshArgDeviceAddress), static_cast<std::uint32_t>(meshArgDeviceAddress >> 32u)};
            std::memcpy(block.data() + ShaderRecompiler::MeshDrawPushOffsetBytes, words.data(), sizeof(words));
            pushStages |= VK_SHADER_STAGE_MESH_BIT_EXT;
        }
        std::optional<DrawInput> indexInput;
        if (parameters.indexed && !isMesh) {
            auto bytes = static_cast<std::size_t>(parameters.indexCount) * parameters.indexSize;
            InputSource source = InputSource::Refused;
            bool indexReplayed = bytes != 0u && replaysInput(context, RecordPlans::Field::Index, 0u, parameters.indexAddress, bytes, draw.operation.submission, source, indexInput);
            if (indexReplayed && source == InputSource::Written) {
                indexInput = copiedInput(copiedInputs, parameters.indexAddress, bytes, serial, completed);
                if (indexInput) {
                    totals.inputsCopied++;
                } else {
                    indexReplayed = false;
                    emitFallback(RecordPlans::EmitMiss::InputClass);
                }
            }
            if (!indexReplayed && bytes != 0u) indexInput = drawInput(context, parameters.indexAddress, bytes, source, draw.operation.submission);
            static const bool clampsIndirectIndices = std::getenv("APS5_RECODE_NO_INDIRECT_INDEX_CLAMP") == nullptr;
            if (!indexInput && parameters.indirect && clampsIndirectIndices && bytes != 0u && parameters.indexSize != 0u) {
                const auto committed = GuestMemory::CommittedRanges(parameters.indexAddress, bytes);
                if (!committed.empty() && committed.front().first == parameters.indexAddress) {
                    const auto held = static_cast<std::size_t>(committed.front().second - committed.front().first) / parameters.indexSize * parameters.indexSize;
                    if (held != 0u && held < bytes) {
                        bytes = held;
                        indexInput = drawInput(context, parameters.indexAddress, bytes, source, draw.operation.submission);
                        if (indexInput) totals.indexRangesClamped++;
                    }
                }
            }
            if (!indexInput) {
                reason = bytes == 0u ? "indexed draw without indices" : "indices not imported";
                if (Downgrades::Active() && inputRefusalLines.fetch_add(1, std::memory_order_relaxed) < 16u) std::fprintf(stderr, "[recode-input] indices 0x%llx+0x%zx (%u of %u bytes) not imported: source %d, gpu pending %d, GPU-owned pages %zu, aliased %d, program %016llx\n", static_cast<unsigned long long>(parameters.indexAddress), bytes, parameters.indexCount, parameters.indexSize, static_cast<int>(source), bytes != 0u && gpuPending(parameters.indexAddress, bytes) ? 1 : 0, bytes != 0u ? MemoryCore::Get().Pages().GpuOwnedIn(parameters.indexAddress, bytes).size() : 0u, bytes != 0u && DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(parameters.indexAddress), bytes) ? 1 : 0, static_cast<unsigned long long>(Downgrades::ProgramHash(stages.back().program.codeAddress)));
                return false;
            }
            countInput(totals, source);
            if (source != InputSource::Written) compareInput(context, *recorder, parameters.indexAddress, bytes, *indexInput, 1, stages.front().program.codeAddress);
            if (!indexReplayed && source == InputSource::Written && copiesInputs() && bytes <= writtenCopyLimit()) {
                if (const auto copied = copiedInput(copiedInputs, parameters.indexAddress, bytes, serial, completed)) {
                    indexInput = copied;
                    totals.inputsCopied++;
                } else {
                    StreamMemory::Demote(parameters.indexAddress, bytes, StreamReason::CopyRefused);
                }
            }
            recorder->NotePendingRead(parameters.indexAddress, bytes, Graphics::Recorder::ReadKind::DrawInput);
            if (planned.tapping) tapDecisions.Add(RecordPlans::Field::Index, 0u, static_cast<std::uint64_t>(source));
        }
        if (planned.tapping) tapDecisions.Cover(RecordPlans::Field::Index);
        split(4);

        markHangPhase(context, *recorder, 1u);
        const auto storesStarted = TickClock::now();
        if (recorder->HasQueuedKeyStores()) recorder->FlushKeyStores();
        if (recorder->HasQueuedStores()) recorder->FlushStores();
        totals.storeFlushNanoseconds += elapsed(storesStarted);
        markHangPhase(context, *recorder, 2u);
        const auto readsStarted = TickClock::now();
        if (pageTableHandle != VK_NULL_HANDLE && !draw.decodeReads.empty()) {
            processDecodeReads(draw.decodeReads, draw.operation.submission, splitTimers);
        }
        if (RouteMemory::UploadsPending()) {
            phase = TickClock::now();
            std::vector<std::shared_ptr<void>> kept;
            const auto uploadCommands = recorder->Commands();
            const auto uploadTiming = recorder->BeginGpuTiming(UploadTimingKey);
            if (RouteMemory::RecordUploads(uploadCommands, kept) != 0u) totals.residencyLands++;
            recorder->EndGpuTiming(uploadTiming);
            for (auto& object : kept) recorder->Keep(std::move(object));
            const auto uploadSpent = elapsed(phase);
            totals.hotSplit[3] += uploadSpent;
            totals.uploadNanoseconds += uploadSpent;
            StageCosts::Note(StageCosts::Stage::HostCopy, uploadSpent);
        }
        totals.decodeReadNanoseconds += elapsed(readsStarted);
        const auto comparesStarted = TickClock::now();
        flushCompares(context, *recorder);
        totals.compareFlushNanoseconds += elapsed(comparesStarted);
        if (const auto watched = std::ranges::find_if(stages, [](const Resolve::ResolvedStage& stage) { return watchesReadsOf(stage.program.codeAddress); }); watched != stages.end()) {
            static std::set<std::uint64_t> listedStages;
            if (listedStages.insert(watched->program.codeAddress).second) {
                std::string text;
                for (const auto& stage : stages) {
                    char part[24];
                    std::snprintf(part, sizeof(part), " %016llx", static_cast<unsigned long long>(Downgrades::ProgramHash(stage.program.codeAddress)));
                    text += part;
                }
                std::fprintf(stderr, "[recode-gpu-watch] stages of a watched draw:%s\n", text.c_str());
            }
            watchOnGpu(context, *recorder, recorder->Commands(), Downgrades::ProgramHash(watched->program.codeAddress), draw.operation.queue, draw.operation.submission, true);
        }
        split(5);
        std::uint64_t keyShape = 0;
        if (tapeDraw) keyShape = (passReady && planned.plan != nullptr) ? planned.plan->keyShape : Graphics::DrawRenderPassKey(context, state, {});
        planned.keyShape = keyShape;
        std::optional<std::uint64_t> passKey;
        if (passReady) passKey = tapePass.Key(keyShape);
        else if (planned.predicted && planned.plan != nullptr && passTracked && memoHit && tapePass.Current(passBefore)) passKey = tapePass.Key(planned.plan->keyShape);
        if (planned.predicted && passKey.has_value()) predictedDecisions.Add(RecordPlans::Field::RenderPass, 0u, *passKey);
        const bool keyFromPass = passReady && passKey.has_value();
        const auto key = keyFromPass ? *passKey : Graphics::DrawRenderPassKey(context, state, views);
        if (keyFromPass && framebufferFromPass) RecordPlans::Note(RecordPlans::Count::PassDraws);
        if (planned.tapping) tapDecisions.Add(RecordPlans::Field::RenderPass, 0u, key);
        auto& passReads = passReadsScratch;
        auto& passWrites = passWritesScratch;
        auto& drawTargets = drawTargetsScratch;
        passReads.clear();
        passWrites.clear();
        drawTargets.clear();
        const bool depthWritten = state.depth.has_value() && state.depthWrite;
        const bool stencilWritten = state.depth.has_value() && state.stencilTest && writesStencil(state);
        for (std::size_t index = 0; index < draw.uses.size(); ++index) {
            const auto& use = draw.uses[index];
            if (use.size == 0u) continue;
            const std::pair range{use.address, use.address + use.size};
            if (use.write && Downgrades::Watching() && !stages.empty()) Downgrades::WatchProgramWrite(stages.back().program.codeAddress, use.address, use.size);
            if (index >= draw.targetBegin && index < draw.targetEnd) {
                const bool readOnlyDepth = state.depth.has_value() && (
                    (!depthWritten && state.depth->address != 0u && use.address == state.depth->address) ||
                    (!stencilWritten && state.depth->stencilAddress != 0u && use.address == state.depth->stencilAddress) ||
                    (!depthWritten && !stencilWritten && state.depth->htileAddress != 0u && use.address == state.depth->htileAddress));
                if (!readOnlyDepth) drawTargets.push_back(range);
            }
            else if (use.write) passWrites.push_back(range);
            else passReads.push_back(range);
        }
        if (parameters.indirect.has_value()) {
            const auto argBytes = parameters.indirect->RangeBytes();
            if (parameters.indirect->arguments != 0u && argBytes != 0u) passReads.emplace_back(parameters.indirect->arguments, parameters.indirect->arguments + argBytes);
            if (parameters.indirect->countIndirect && parameters.indirect->countAddress != 0u) passReads.emplace_back(parameters.indirect->countAddress, parameters.indirect->countAddress + sizeof(std::uint32_t));
        }
        if (!passWrites.empty()) RouteMemory::NoteGpuWrites(passWrites);
        const bool useOptimalDepth = Images::DepthOptimalLayoutEnabled() && depthRecord != nullptr && pipeline->DynamicRendering();
        const bool depthSampledExplicit = useOptimalDepth && std::ranges::any_of(passReads, [&](const auto& r) {
            return (depthRecord->PlaneBytes() != 0u && r.first < depthRecord->Key().address + depthRecord->PlaneBytes() && depthRecord->Key().address < r.second) ||
                   (depthRecord->Key().stencilAddress != 0u && depthRecord->StencilBytes() != 0u && r.first < depthRecord->Key().stencilAddress + depthRecord->StencilBytes() && depthRecord->Key().stencilAddress < r.second);
        });
        const bool depthWritable = depthWritten || stencilWritten || (depthRecord != nullptr && depthRecord->PendingClear());
        bool depthSampledBindless = false;
        if (useOptimalDepth && !depthWritable && !depthSampledExplicit && gpuImagesProgram(draw) != nullptr) {
            if (auto* gpuTable = GpuImages::Installed(); gpuTable != nullptr) {
                depthSampledBindless = (depthRecord->PlaneBytes() != 0u && gpuTable->OverlapsLive(depthRecord->Key().address, depthRecord->Key().address + depthRecord->PlaneBytes())) ||
                                       (depthRecord->Key().stencilAddress != 0u && depthRecord->StencilBytes() != 0u && gpuTable->OverlapsLive(depthRecord->Key().stencilAddress, depthRecord->Key().stencilAddress + depthRecord->StencilBytes()));
            }
        }
        const bool depthSampled = depthSampledExplicit || depthSampledBindless;
        const VkImageLayout desiredDepthLayout = !useOptimalDepth ? VK_IMAGE_LAYOUT_GENERAL
            : (depthSampled && depthWritable) ? VK_IMAGE_LAYOUT_GENERAL
            : depthSampled ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            : depthWritable ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
            : (depthRecord->CurrentLayout() == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        const bool depthLayoutMismatch = useOptimalDepth && depthRecord->CurrentLayout() != desiredDepthLayout;
        const bool useOptimalColor = Images::ColorOptimalLayoutEnabled() && pipeline->DynamicRendering() && !targetRecords.empty();
        std::array<VkImageLayout, 8> desiredColorLayouts{};
        desiredColorLayouts.fill(VK_IMAGE_LAYOUT_GENERAL);
        std::uint64_t colorLayoutBits = 0u;
        bool colorLayoutMismatch = false;
        for (std::size_t i = 0; i < targetRecords.size() && i < state.colors.size() && i < 8u; ++i) {
            if (state.colors[i].partialWriteMask != 0u) continue;
            auto* vulkan = dynamic_cast<Images::VulkanSurface*>(targetRecords[i]->device.get());
            if (vulkan == nullptr) continue;
            const VkImageLayout wanted = (useOptimalColor && vulkan->OptimalLayout()) ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
            desiredColorLayouts[i] = wanted;
            if (wanted == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) colorLayoutBits |= (std::uint64_t{1} << i);
            if (vulkan->CurrentLayout() != wanted) colorLayoutMismatch = true;
        }
        const std::uint64_t depthLayoutTag = desiredDepthLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ? 1u : desiredDepthLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ? 2u : 0u;
        const auto passDrawKey = (useOptimalDepth || useOptimalColor) ? (key ^ ((depthLayoutTag | (colorLayoutBits << 2u)) * 0x9e3779b97f4a7c15ull)) : key;
        auto& attachments = attachmentsScratch;
        attachments.clear();
        for (const auto& resident : residents) attachments.push_back({resident->Image(), true});
        Graphics::PassAccess access{passReads, passWrites, stageStorageImages, attachments};
        const bool storesImages = std::ranges::any_of(stageStorageImages, [](const std::pair<VkImage, bool>& image) { return image.second; });
        access.anyReads = pageTableHandle != VK_NULL_HANDLE || (GpuImages::CoalesceEnabled() && gpuImagesProgram(draw) != nullptr);
        access.anyWrites = pageTableHandle != VK_NULL_HANDLE && std::ranges::any_of(stages, [this](const Resolve::ResolvedStage& stage) { return shaderStoresThroughAddresses(stage.program.result.get()); });
        const bool feedback = RecordPlans::PassFeedback(recorder->RenderPassOpen(), passReads, passTargets);
        if (feedback) totals.passFeedback++;
        const bool snapshotArguments = parameters.indirect && (meshArgumentOwned != nullptr || (ring != nullptr && argumentBuffer == ring->Handle())) && !argumentPatch.has_value() && !meshArgumentPatch.has_value() && !meshRestartPatch.has_value();
        const bool needsIndirectProbe = parameters.indirect && !snapshotArguments && !meshIndirect && willProbeDrawArguments(*parameters.indirect, stages.empty() ? 0u : stages.back().program.codeAddress);
        RecordPlans::PassInputs passInputs;
        passInputs.merges = mergesPasses();
        passInputs.complete = draw.complete;
        passInputs.feedback = feedback;
        passInputs.storesImages = storesImages;
        passInputs.argumentPatch = argumentPatch.has_value();
        passInputs.meshPatch = meshArgumentPatch.has_value() || meshRestartPatch.has_value() || meshRestartActive;
        passInputs.indirectProbe = needsIndirectProbe;
        passInputs.indirect = parameters.indirect.has_value();
        passInputs.snapshot = snapshotArguments;
        passInputs.indirectCount = indirectCount.has_value();
        passInputs.depth = state.depth.has_value();
        passInputs.indirectClass = indirectClass;
        RecordPlans::PassDecision passDecision;
        if (planned.tape && planned.replay && planned.plan != nullptr && passInputs == planned.plan->passInputs) {
            passDecision = planned.plan->pass;
        } else {
            if (planned.tape && planned.replay) {
                planned.partial = true;
                emitFallback(RecordPlans::EmitMiss::Pass);
                RecordPlans::Note(RecordPlans::Count::PassInputsChanged);
            }
            passDecision = RecordPlans::DecidePass(passInputs, indirectPassContinueEnabled());
        }
        const bool forced = passDecision.forced;
        const bool fenced = passDecision.fenced;
        if (planned.tapping) {
            planned.passInputs = passInputs;
            planned.pass = passDecision;
            tapDecisions.Add(RecordPlans::Field::Pass, 0u, passInputs.Value());
            tapDecisions.Add(RecordPlans::Field::Pass, 1u, passDecision.Value());
            tapDecisions.Add(RecordPlans::Field::Pass, 2u, planned.indirect.Value());
        }
        if (feedback && runNotes.Pending()) flushRunNotes(RecordPlans::Flush::PassFeedback);
        split(6);
        if (hangMarking()) {
            const auto marked = recorder->Commands();
            Graphics::RecordMemoryBarrier(context, marked, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            markHang(context, *recorder, marked, stages.empty() ? 0u : Downgrades::ProgramHash(stages.back().program.codeAddress), 0u, draw);
        }
        if (auto* table = GpuImages::Installed(); table != nullptr && !recorder->RenderPassOpen()) table->PrepareBatch(*recorder);
        bool hasPendingTargetClear = depthRecord != nullptr && depthRecord->PendingClear();
        if (!hasPendingTargetClear) {
            for (std::size_t i = 0; i < targetRecords.size() && i < state.colors.size(); ++i) {
                if (targetRecords[i]->device != nullptr && targetRecords[i]->device->HasPendingClear()) {
                    hasPendingTargetClear = true;
                    break;
                }
            }
        }
        bool hasPendingDepthSamplingTransition = false;
        if (Images::DepthOptimalLayoutEnabled() && !depthsInAttachmentLayout.empty()) {
            const auto* keepDepth = desiredDepthLayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ? depthRecord.get() : nullptr;
            for (const auto& heldDepth : depthsInAttachmentLayout) {
                if (heldDepth == nullptr || heldDepth->Retired() || heldDepth.get() == keepDepth) continue;
                if (heldDepth->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED && heldDepth->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                    hasPendingDepthSamplingTransition = true;
                    break;
                }
            }
        }
        bool hasPendingColorSamplingTransition = false;
        if (Images::ColorOptimalLayoutEnabled() && !colorsInAttachmentLayout.empty()) {
            for (const auto& heldColor : colorsInAttachmentLayout) {
                if (heldColor == nullptr || heldColor->retired || heldColor->device == nullptr) continue;
                auto* vulkan = dynamic_cast<Images::VulkanSurface*>(heldColor->device.get());
                if (vulkan == nullptr || !vulkan->OptimalLayout() || vulkan->CurrentLayout() == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) continue;
                const bool isTarget = std::ranges::any_of(targetRecords, [&](const std::shared_ptr<Images::Surface>& target) { return target.get() == heldColor.get(); });
                if (!isTarget) {
                    hasPendingColorSamplingTransition = true;
                    break;
                }
            }
        }
        const auto start = recorder->StartDrawPass(passDrawKey, forced || hasPendingTargetClear || depthLayoutMismatch || colorLayoutMismatch || hasPendingDepthSamplingTransition || hasPendingColorSamplingTransition, fenced, access);
        split(7);
        if (recorder->OpenBatchSerial() != serial) totals.batchMoves++;
        const auto commands = start.commands;
        auto& recording = recorder->GraphicsState();
        if (start.continued) {
            totals.passesContinued++;
            for (const auto& range : drawTargets) {
                if (std::ranges::find(passTargets, range) == passTargets.end()) passTargets.push_back(range);
            }
        } else {
            totals.passesBegun++;
            totals.passBreaks[static_cast<std::size_t>(start.reason)]++;
            if (start.reason == Graphics::PassBreak::Forced) {
                if (!draw.complete) totals.forcedIncomplete++;
                if (storesImages) totals.forcedStores++;
                if (parameters.indirect && !snapshotArguments) totals.forcedIndirect++;
                if (indirectCount.has_value()) totals.forcedCount++;
            }
            passTargets.assign(drawTargets.begin(), drawTargets.end());
            recorder->PrepareSampleSlot();
        }
        if (start.barrier) {
            const VkPipelineStageFlags srcStages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | (context.meshShader ? VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT : 0u);
            Graphics::RecordMemoryBarrier(context, commands, srcStages, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_INDEX_READ_BIT);
        }
        const auto* maskedState = masked.has_value() ? &*masked : nullptr;
        if (start.continued) {
            if (parameters.indirect && !snapshotArguments && !meshIndirect && Downgrades::Active() && parameters.indirect->count != 0u && parameters.indirect->recordBytes <= 24u) {
                ++argumentProbes[stages.empty() ? 0u : stages.back().program.codeAddress];
            }
            pipeline->Continue(recording, state, maskedState);
        } else {
            const auto leadingPatches = planned.emitting ? planned.plan->list.Leading(RecordPlans::Op::ArgumentPatch) : 0u;
            if (planned.emitting && leadingPatches != (argumentPatch ? 1u : 0u)) emitFallback(RecordPlans::EmitMiss::List);
            bool argumentPatchBarrierEmitted = false;
            if (argumentPatch) {
                using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
                const auto& args = *parameters.indirect;
                const std::array<RecordPlans::Operand, ArgumentPatchOperands> patchOperands{
                    patchOperand(PatchArgumentPatch, handleBits(argumentPatch->source)), patchOperand(PatchArgumentPatch + 1u, argumentPatch->sourceOffset), patchOperand(PatchArgumentPatch + 2u, argumentPatch->sourceDevice), patchOperand(PatchArgumentPatch + 3u, argumentPatch->ringOffset),
                    patchOperand(PatchArgumentPatch + 4u, args.count), patchOperand(PatchArgumentPatch + 5u, args.stride), patchOperand(PatchArgumentPatch + 6u, args.recordBytes),
                    patchOperand(PatchArgumentPatch + 7u, args.vertexRule == Rule::Constant ? 1u : 0u), patchOperand(PatchArgumentPatch + 8u, args.vertexConstant), patchOperand(PatchArgumentPatch + 9u, args.instanceRule == Rule::Constant ? 1u : 0u), patchOperand(PatchArgumentPatch + 10u, args.instanceConstant),
                    fixedOperand(minOneInstance() ? 1u : 0u)};
                for (std::size_t index = 0; index + 1u < patchOperands.size(); ++index) emitPatch[PatchArgumentPatch + index] = patchOperands[index].value;
                const auto issuePatch = [&](const RecordPlans::Issued& command) -> bool {
                    if (command.op != RecordPlans::Op::ArgumentPatch || command.values.size() != ArgumentPatchOperands) return false;
                    const auto values = command.values;
                    auto patched = args;
                    patched.count = static_cast<std::uint32_t>(values[4]);
                    patched.stride = static_cast<std::uint32_t>(values[5]);
                    patched.recordBytes = static_cast<std::uint32_t>(values[6]);
                    patched.vertexRule = values[7] != 0u ? Rule::Constant : Rule::InPlace;
                    patched.vertexConstant = static_cast<std::uint32_t>(values[8]);
                    patched.instanceRule = values[9] != 0u ? Rule::Constant : Rule::InPlace;
                    patched.instanceConstant = static_cast<std::uint32_t>(values[10]);
                    const bool minOne = values[11] != 0u;
                    const auto source = handleFrom<VkBuffer>(values[0]);
                    const auto sourceOffset = static_cast<VkDeviceSize>(values[1]);
                    const auto sourceDevice = static_cast<VkDeviceAddress>(values[2]);
                    const auto ringOffset = static_cast<VkDeviceSize>(values[3]);
                    const std::uint32_t maxWork = indirectCountGuardEnabled() ? static_cast<std::uint32_t>(RefusedIndirectDrawWork) : 0xffffffffu;
                    const Graphics::Recorder::DrawArgumentRules rules{patched.count, patched.stride / 4u, patched.recordBytes / 4u, maxWork, patched.vertexRule == Rule::Constant ? 1u : 0u, patched.VertexDwordOffset() / 4u, patched.vertexConstant, (patched.instanceRule == Rule::Constant ? 1u : 0u) | (minOne ? 2u : 0u), patched.InstanceDwordOffset() / 4u, patched.instanceConstant};
                    if (sourceDevice != 0u && recorder->RecordDrawArguments(commands, sourceDevice, ringAddress + ringOffset, rules)) {
                        argumentPatchBarrierEmitted = true;
                        if (indirectCountGuardEnabled()) totals.checkedArguments++;
                    } else {
                        PatchIndirectArguments(context, commands, patched, source, sourceOffset, ring->Handle(), ringOffset);
                        if (minOne) {
                            const std::uint32_t one = 1u;
                            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                            for (std::uint32_t record = 0; record < patched.count; ++record) context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, ring->Handle(), ringOffset + static_cast<VkDeviceSize>(record) * patched.stride + 4u, 4, &one);
                            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
                        }
                    }
                    totals.patchedArguments++;
                    return true;
                };
                bool emittedPatch = false;
                if (planned.emitting) {
                    RecordPlans::FunctionSink sink(issuePatch);
                    const auto stop = RecordPlans::EmitList(planned.plan->list, {emitBatch, emitPatch, {}}, sink, 0u, leadingPatches);
                    if (stop == RecordPlans::EmitStop::Sink) {
                        reason = "emitted argument patch refused";
                        return false;
                    }
                    emittedPatch = stop == RecordPlans::EmitStop::None;
                    if (emittedPatch) listCommand(RecordPlans::Op::ArgumentPatch, patchOperands);
                    else emitFallback(RecordPlans::EmitMiss::List);
                }
                if (!emittedPatch && !issueCommand(issuePatch, RecordPlans::Op::ArgumentPatch, patchOperands)) {
                    reason = "argument patch refused";
                    return false;
                }
            }
            if (meshArgumentPatch) {
                const auto& rules = meshArgumentPatch->rules;
                const std::array<std::uint32_t, 10> words{rules.indexCount, rules.inputSize, rules.step, rules.primitivesPerGroup, rules.maxGroups, rules.maxInstances, rules.maxTotal, rules.firstIgnored, rules.maxLayers, rules.layerStride};
                if (!recorder->RecordMeshArguments(commands, meshArgumentPatch->source, meshArgumentPatch->destination, words)) {
                    reason = "mesh indirect argument dispatch failed";
                    return false;
                }
            }
            if (meshRestartPatch) {
                if (!recorder->RecordMeshRestartTable(commands, meshRestartPatch->source, meshRestartPatch->destination, meshRestartPatch->indexCount, meshRestartPatch->indexSize)) {
                    reason = "mesh restart table dispatch failed";
                    return false;
                }
            }
            if (parameters.indirect && !snapshotArguments && !meshIndirect) probeDrawArguments(context, *recorder, commands, *parameters.indirect, parameters.indexed, argumentPatch ? "patched copy" : "read in place", argumentBuffer, argumentOffset, indirectCount, stages.empty() ? 0u : stages.back().program.codeAddress, argumentPatch ? argumentPatch->source : VK_NULL_HANDLE, argumentPatch ? argumentPatch->sourceOffset : 0u);
            if (parameters.indirect || meshRestartActive) {
                if ((prepatched || argumentPatchBarrierEmitted) && !meshRestartActive) {
                } else if (snapshotArguments && !meshRestartActive) {
                    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
                } else if (argumentPatch.has_value() && !meshRestartActive) {
                    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
                } else {
                    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_HOST_BIT, (meshIndirect || meshRestartActive) ? (VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT) : VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, (meshIndirect || meshRestartActive) ? (VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT) : VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
                }
            }
            if (!depthsInAttachmentLayout.empty()) {
                transitionDepthsForSamplingCommands(commands, desiredDepthLayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ? depthRecord.get() : nullptr);
            }
            if (!colorsInAttachmentLayout.empty()) {
                transitionColorsForSamplingCommands(context, commands, targetRecords);
            }
            Graphics::Pipeline::BeginOps beginOps{};
            beginOps.colorLayouts.fill(VK_IMAGE_LAYOUT_GENERAL);
            bool hasBeginOps = false;
            if (hasPendingTargetClear) {
                for (std::size_t i = 0; i < targetRecords.size() && i < state.colors.size(); ++i) {
                    const bool partial = state.colors[i].partialWriteMask != 0u;
                    if (auto* vulkan = dynamic_cast<Images::VulkanSurface*>(targetRecords[i]->device.get()); vulkan != nullptr && vulkan->PendingClear()) {
                        if (!partial && i < 8u && pipeline->DynamicRendering() && !state.rasterizerDiscard && state.renderExtent.width == vulkan->Resource().width && state.renderExtent.height == vulkan->Resource().height && state.renderLayers == 1u) {
                            vulkan->TakePendingClear(beginOps.clearColors[i]);
                            vulkan->TransitionForAttachmentClear(commands, desiredColorLayouts[i]);
                            beginOps.clearColorMask |= (1u << i);
                            hasBeginOps = true;
                        } else {
                            vulkan->FlushPendingClear(commands);
                        }
                    }
                }
                if (depthRecord != nullptr && depthRecord->PendingClear()) {
                    if (pipeline->DynamicRendering() && !state.rasterizerDiscard && state.renderExtent.width == depthRecord->Key().width && state.renderExtent.height == depthRecord->Key().height && state.renderLayers == 1u) {
                        float clearDepth = 1.0f;
                        std::uint8_t clearStencil = 0u;
                        depthRecord->TakePendingClear(clearDepth, clearStencil);
                        depthRecord->TransitionForAttachmentClear(commands, desiredDepthLayout);
                        beginOps.clearDepth = (depthRecord->Aspects() & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u;
                        beginOps.clearStencil = (depthRecord->Aspects() & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u;
                        beginOps.clearDepthStencil = {clearDepth, clearStencil};
                        hasBeginOps = true;
                    } else {
                        depthRecord->FlushPendingClear(commands);
                    }
                }
            }
            for (std::size_t i = 0; i < targetRecords.size() && i < state.colors.size() && i < 8u; ++i) {
                if (state.colors[i].partialWriteMask != 0u) continue;
                auto* vulkan = dynamic_cast<Images::VulkanSurface*>(targetRecords[i]->device.get());
                if (vulkan == nullptr) continue;
                vulkan->EnsureLayout(commands, desiredColorLayouts[i]);
                if (desiredColorLayouts[i] == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) noteColorInAttachmentLayout(targetRecords[i]);
                if (pipeline->DynamicRendering()) {
                    beginOps.colorLayouts[i] = desiredColorLayouts[i];
                    beginOps.hasColorLayouts = true;
                    hasBeginOps = true;
                }
            }
            if (depthRecord != nullptr && Images::DepthOptimalLayoutEnabled()) {
                depthRecord->EnsureLayout(commands, desiredDepthLayout);
                if (desiredDepthLayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) noteDepthInAttachmentLayout(depthRecord);
                if (desiredDepthLayout != VK_IMAGE_LAYOUT_GENERAL) {
                    beginOps.depthLayout = desiredDepthLayout;
                    hasBeginOps = true;
                }
            }
            pipeline->Begin(recording, *framebuffer, state.renderExtent, state, maskedState, false, VK_IMAGE_LAYOUT_GENERAL, hasBeginOps ? &beginOps : nullptr);
            lastGraphicsHeapLayout = VK_NULL_HANDLE;
            lastGraphicsHeapSet = VK_NULL_HANDLE;
        }

        const auto bind = context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets");
        const VkDescriptorSet heapSet = heap->Set();
        std::uint64_t timedProgram = 0;
        for (const auto& one : stages) {
            if (timedProgram == 0 || one.program.stage == ShaderRecompiler::ShaderStage::Fragment) timedProgram = one.program.codeAddress;
        }
        const auto beforeDraw = [&]() {
            noteFaultToken(context, *recorder, commands, stages, FaultStage::graphics, parameters.indirect ? "indirect" : (parameters.indexed ? "indexed" : "draw"), parameters.indexCount, parameters.instanceCount);
            if (countsSamples()) recorder->NoteSampledDraw(commands);
            return recorder->BeginInPassGpuTiming(DrawTimingKey | (std::uint64_t{0x7ec} << 48u) | (timedProgram & 0xffffffffffffull));
        };
        const auto issueDraw = [&](const RecordPlans::Issued& command) -> bool {
            const auto values = command.values;
            switch (command.op) {
                case RecordPlans::Op::Sets: return bindSets(bind, commands, serial, true, values);
                case RecordPlans::Op::Push:
                    if (values.size() != 1u || command.bytes.size() < Graphics::PipelinePushConstantBytes) return false;
                    if (meshWindow) Graphics::BindMeshWindow(context, commands, pipeline->Layout());
                    pipeline->PushConstants(commands, static_cast<VkShaderStageFlags>(values[0]), std::span<const std::byte, Graphics::PipelinePushConstantBytes>(command.bytes.data(), Graphics::PipelinePushConstantBytes));
                    return true;
                case RecordPlans::Op::Vertex: {
                    if (values.empty() || values[0] > EmitVertexBuffers || values.size() != 1u + 2u * values[0]) return false;
                    const auto count = static_cast<std::uint32_t>(values[0]);
                    for (std::uint32_t index = 0; index < count; ++index) {
                        emitBuffers[index] = handleFrom<VkBuffer>(values[1u + index]);
                        emitOffsets[index] = static_cast<VkDeviceSize>(values[1u + count + index]);
                    }
                    context.Resolved(&Graphics::DeviceFunctions::cmdBindVertexBuffers, "vkCmdBindVertexBuffers")(commands, 0, count, emitBuffers.data(), emitOffsets.data());
                    return true;
                }
                case RecordPlans::Op::Index:
                    if (values.size() != 3u) return false;
                    context.Resolved(&Graphics::DeviceFunctions::cmdBindIndexBuffer, "vkCmdBindIndexBuffer")(commands, handleFrom<VkBuffer>(values[0]), static_cast<VkDeviceSize>(values[1]), static_cast<VkIndexType>(values[2]));
                    return true;
                case RecordPlans::Op::Draw: {
                    if (values.size() != 4u) return false;
                    const auto timing = beforeDraw();
                    context.Resolved(&Graphics::DeviceFunctions::cmdDraw, "vkCmdDraw")(commands, static_cast<std::uint32_t>(values[0]), static_cast<std::uint32_t>(values[1]), static_cast<std::uint32_t>(values[2]), static_cast<std::uint32_t>(values[3]));
                    recorder->EndGpuTiming(timing);
                    return true;
                }
                case RecordPlans::Op::DrawIndexed: {
                    if (values.size() != 5u) return false;
                    const auto timing = beforeDraw();
                    context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexed, "vkCmdDrawIndexed")(commands, static_cast<std::uint32_t>(values[0]), static_cast<std::uint32_t>(values[1]), static_cast<std::uint32_t>(values[2]), static_cast<std::int32_t>(static_cast<std::uint32_t>(values[3])), static_cast<std::uint32_t>(values[4]));
                    recorder->EndGpuTiming(timing);
                    return true;
                }
                case RecordPlans::Op::DrawIndirect:
                case RecordPlans::Op::DrawIndexedIndirect: {
                    if (values.size() != 4u) return false;
                    const auto timing = beforeDraw();
                    const auto buffer = handleFrom<VkBuffer>(values[0]);
                    const auto offset = static_cast<VkDeviceSize>(values[1]);
                    if (command.op == RecordPlans::Op::DrawIndexedIndirect) context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexedIndirect, "vkCmdDrawIndexedIndirect")(commands, buffer, offset, static_cast<std::uint32_t>(values[2]), static_cast<std::uint32_t>(values[3]));
                    else context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndirect, "vkCmdDrawIndirect")(commands, buffer, offset, static_cast<std::uint32_t>(values[2]), static_cast<std::uint32_t>(values[3]));
                    recorder->EndGpuTiming(timing);
                    return true;
                }
                default: return false;
            }
        };
        const bool loopedIndirect = parameters.indirect && (indirectCount.has_value() || (parameters.indirect->count > 1u && !context.multiDrawIndirect));
        const bool listable = !isMesh && !meshGrid && !meshIndirect && !loopedIndirect && vertexBuffers.size() <= EmitVertexBuffers;
        if (!listable) {
            planned.listing = false;
            emitFallback(RecordPlans::EmitMiss::List);
        }
        const auto indexType = parameters.indexSize == 2u ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        planned.emitShape = (std::uint64_t{1} << 40u) | static_cast<std::uint64_t>(setDynamicCounts[0]) | (static_cast<std::uint64_t>(setDynamicCounts[1]) << 8u) | (static_cast<std::uint64_t>(vertexBuffers.size()) << 16u) | (sets.split ? std::uint64_t{1} << 32u : 0u) | (indexInput ? std::uint64_t{1} << 33u : 0u) | (parameters.indirect ? std::uint64_t{1} << 34u : 0u) | (parameters.indexed ? std::uint64_t{1} << 35u : 0u) | (argumentPatch ? std::uint64_t{1} << 36u : 0u);
        emitBatch[BatchSet0] = handleBits(descriptorSets[0]);
        emitBatch[BatchSet0 + 1u] = sets.split ? handleBits(descriptorSets[1]) : 0u;
        emitBatch[BatchHeap] = handleBits(heapSet);
        for (std::uint32_t set = 0; set < 2u; ++set) {
            for (std::uint32_t index = 0; index < setDynamicCounts[set]; ++index) emitPatch[PatchDynamic + set * 8u + index] = setDynamicOffsets[set][index];
        }
        if (listable) {
            for (std::size_t index = 0; index < vertexBuffers.size(); ++index) {
                emitPatch[PatchVertexBuffer + index] = handleBits(vertexBuffers[index]);
                emitPatch[PatchVertexOffset + index] = vertexOffsets[index];
            }
        }
        if (indexInput) {
            emitPatch[PatchIndexBuffer] = handleBits(indexInput->buffer);
            emitPatch[PatchIndexBuffer + 1u] = indexInput->offset;
            emitPatch[PatchIndexBuffer + 2u] = static_cast<std::uint64_t>(indexType);
        }
        if (parameters.indirect) {
            emitPatch[PatchParameters] = parameters.indirect->count;
            emitPatch[PatchParameters + 1u] = parameters.indirect->stride;
            emitPatch[PatchArguments] = handleBits(argumentBuffer);
            emitPatch[PatchArguments + 1u] = argumentOffset;
        } else {
            emitPatch[PatchParameters] = parameters.indexCount;
            emitPatch[PatchParameters + 1u] = parameters.instanceCount;
            emitPatch[PatchParameters + 2u] = parameters.firstVertex;
            emitPatch[PatchParameters + 3u] = parameters.firstInstance;
        }
        bool issued = false;
        if (planned.emitting && planned.plan->emitShape != planned.emitShape) emitFallback(RecordPlans::EmitMiss::List);
        if (planned.emitting) {
            RecordPlans::FunctionSink sink(issueDraw);
            const auto stop = RecordPlans::EmitList(planned.plan->list, {emitBatch, emitPatch, std::span<const std::byte>(block)}, sink, planned.plan->list.Leading(RecordPlans::Op::ArgumentPatch));
            if (stop == RecordPlans::EmitStop::Sink) {
                reason = "emitted draw command refused";
                return false;
            }
            issued = stop == RecordPlans::EmitStop::None;
            if (!issued) emitFallback(RecordPlans::EmitMiss::List);
            planned.emitted = issued;
        }
        if (!issued) {
            setsOperands(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->Layout(), ShaderRecompiler::RuntimeAbi::DescriptorSet, BatchSet0, descriptorSets[0], std::span<const std::uint32_t>(setDynamicOffsets[0].data(), setDynamicCounts[0]), PatchDynamic);
            bool ok = issueCommand(issueDraw, RecordPlans::Op::Sets, emitOperands);
            if (sets.split) {
                setsOperands(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->Layout(), ShaderRecompiler::RuntimeAbi::FragmentDescriptorSet, BatchSet0 + 1u, descriptorSets[1], std::span<const std::uint32_t>(setDynamicOffsets[1].data(), setDynamicCounts[1]), PatchDynamic + 8u);
                ok = ok && issueCommand(issueDraw, RecordPlans::Op::Sets, emitOperands);
            }
            setsOperands(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->Layout(), ShaderRecompiler::RuntimeAbi::DirectHeapSet, BatchHeap, heapSet, {}, PatchDynamic);
            ok = ok && issueCommand(issueDraw, RecordPlans::Op::Sets, emitOperands);
            const std::array pushOperands{fixedOperand(static_cast<std::uint64_t>(pushStages))};
            ok = ok && issueCommand(issueDraw, RecordPlans::Op::Push, pushOperands, std::span<const std::byte>(block));
            if (!vertexBuffers.empty()) {
                if (listable) {
                    emitOperands.clear();
                    emitOperands.push_back(fixedOperand(vertexBuffers.size()));
                    for (std::size_t index = 0; index < vertexBuffers.size(); ++index) emitOperands.push_back(patchOperand(static_cast<std::uint16_t>(PatchVertexBuffer + index), handleBits(vertexBuffers[index])));
                    for (std::size_t index = 0; index < vertexBuffers.size(); ++index) emitOperands.push_back(patchOperand(static_cast<std::uint16_t>(PatchVertexOffset + index), vertexOffsets[index]));
                    ok = ok && issueCommand(issueDraw, RecordPlans::Op::Vertex, emitOperands);
                } else {
                    context.Resolved(&Graphics::DeviceFunctions::cmdBindVertexBuffers, "vkCmdBindVertexBuffers")(commands, 0, static_cast<std::uint32_t>(vertexBuffers.size()), vertexBuffers.data(), vertexOffsets.data());
                }
            }
            if (indexInput) {
                const std::array indexOperands{patchOperand(PatchIndexBuffer, handleBits(indexInput->buffer)), patchOperand(PatchIndexBuffer + 1u, indexInput->offset), patchOperand(PatchIndexBuffer + 2u, static_cast<std::uint64_t>(indexType))};
                ok = ok && issueCommand(issueDraw, RecordPlans::Op::Index, indexOperands);
            }
            if (listable && parameters.indirect) {
                const std::array indirectOperands{patchOperand(PatchArguments, handleBits(argumentBuffer)), patchOperand(PatchArguments + 1u, argumentOffset), patchOperand(PatchParameters, parameters.indirect->count), patchOperand(PatchParameters + 1u, parameters.indirect->stride)};
                ok = ok && issueCommand(issueDraw, parameters.indexed ? RecordPlans::Op::DrawIndexedIndirect : RecordPlans::Op::DrawIndirect, indirectOperands);
            } else if (listable && parameters.indexed) {
                const std::array drawOperands{patchOperand(PatchParameters, parameters.indexCount), patchOperand(PatchParameters + 1u, parameters.instanceCount), fixedOperand(0u), patchOperand(PatchParameters + 2u, parameters.firstVertex), patchOperand(PatchParameters + 3u, parameters.firstInstance)};
                ok = ok && issueCommand(issueDraw, RecordPlans::Op::DrawIndexed, drawOperands);
            } else if (listable) {
                const std::array drawOperands{patchOperand(PatchParameters, parameters.indexCount), patchOperand(PatchParameters + 1u, parameters.instanceCount), patchOperand(PatchParameters + 2u, parameters.firstVertex), patchOperand(PatchParameters + 3u, parameters.firstInstance)};
                ok = ok && issueCommand(issueDraw, RecordPlans::Op::Draw, drawOperands);
            }
            if (!ok) {
                reason = "draw command refused";
                return false;
            }
        }
        if (!listable) {
            const auto drawTiming = beforeDraw();
            if (meshIndirect) {
                if (!meshDrawsSkipped()) context.Function<PFN_vkCmdDrawMeshTasksIndirectEXT>("vkCmdDrawMeshTasksIndirectEXT")(commands, argumentBuffer, argumentOffset, 1, sizeof(VkDrawMeshTasksIndirectCommandEXT));
            } else if (meshGrid) {
                if (Downgrades::Active() && meshTraceLines.fetch_add(1, std::memory_order_relaxed) < 40u) {
                    std::string stagesText;
                    for (std::size_t index = 0; index < stages.size(); ++index) {
                        const auto& stage = stages[index];
                        char text[200];
                        std::snprintf(text, sizeof(text), " [%016llx stage %d push %u+%zu attributes %zu known %zu window %d]", static_cast<unsigned long long>(Downgrades::ProgramHash(stage.program.codeAddress)), static_cast<int>(stage.program.stage), shaders[index].pushConstantOffset, stage.program.result->pushConstants.size(), stage.program.vertexAttributes.size(), stage.program.variant != nullptr ? stage.program.variant->info.info.knownBuffers.size() : 0u, stage.program.result->meshWindowBuffer ? 1 : 0);
                        stagesText += text;
                    }
                    std::size_t meshBindings = 0;
                    for (const auto& binding : draw.layout.bindings) meshBindings += binding.stage == 0u ? 1u : 0u;
                    std::fprintf(stderr, "[recode-mesh] groups %u layers %u stride %u instances %u indices %u size %u indexed %d at 0x%llx first vertex %u input %u per group %u; bindings %zu (%zu mesh), uses %zu; push stages 0x%x;%s\n", meshGrid->groups, meshGrid->layers, meshGrid->layerStride, parameters.instanceCount, parameters.indexCount, parameters.indexSize, parameters.indexed ? 1 : 0, static_cast<unsigned long long>(parameters.indexAddress), parameters.firstVertex, state.stages.mesh->inputPrimitive, state.stages.mesh->primitivesPerGroup, draw.layout.bindings.size(), meshBindings, draw.uses.size(), static_cast<unsigned>(pushStages), stagesText.c_str());
                }
                if (!meshDrawsSkipped()) context.Function<PFN_vkCmdDrawMeshTasksEXT>("vkCmdDrawMeshTasksEXT")(commands, meshGrid->groups, parameters.instanceCount, meshGrid->layers);
            } else if (parameters.indirect) {
                const auto& args = *parameters.indirect;
                if (indirectCount) {
                    if (parameters.indexed) context.Function<PFN_vkCmdDrawIndexedIndirectCountKHR>("vkCmdDrawIndexedIndirectCountKHR")(commands, argumentBuffer, argumentOffset, indirectCount->buffer, indirectCount->offset, args.count, args.stride);
                    else context.Function<PFN_vkCmdDrawIndirectCountKHR>("vkCmdDrawIndirectCountKHR")(commands, argumentBuffer, argumentOffset, indirectCount->buffer, indirectCount->offset, args.count, args.stride);
                } else if (args.count <= 1u || context.multiDrawIndirect) {
                    if (parameters.indexed) context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexedIndirect, "vkCmdDrawIndexedIndirect")(commands, argumentBuffer, argumentOffset, args.count, args.stride);
                    else context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndirect, "vkCmdDrawIndirect")(commands, argumentBuffer, argumentOffset, args.count, args.stride);
                } else {
                    for (std::uint32_t record = 0; record < args.count; ++record) {
                        const auto offset = argumentOffset + static_cast<VkDeviceSize>(record) * args.stride;
                        if (parameters.indexed) context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexedIndirect, "vkCmdDrawIndexedIndirect")(commands, argumentBuffer, offset, 1, args.stride);
                        else context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndirect, "vkCmdDrawIndirect")(commands, argumentBuffer, offset, 1, args.stride);
                    }
                }
            } else if (parameters.indexed) {
                context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexed, "vkCmdDrawIndexed")(commands, parameters.indexCount, parameters.instanceCount, 0, static_cast<std::int32_t>(parameters.firstVertex), parameters.firstInstance);
            } else {
                context.Resolved(&Graphics::DeviceFunctions::cmdDraw, "vkCmdDraw")(commands, parameters.indexCount, parameters.instanceCount, parameters.firstVertex, parameters.firstInstance);
            }
            recorder->EndGpuTiming(drawTiming);
        }
        split(8);

        if (plannedCaptures()) {
            plannedEmit(RecordPlans::Step::Sets, 0u, setDynamicCounts[0] + setDynamicCounts[1], setCount);
            plannedEmit(RecordPlans::Step::Push, static_cast<std::uint64_t>(pushStages), 0u, 0u);
            plannedEmit(RecordPlans::Step::Draw, 0u, 0u, 0u);
        }
        recorder->LeaveRenderPassOpen(passDrawKey, 0, fenced, access);
        const auto keepSerial = recorder->OpenBatchSerial();
        const auto pipelineHandle = reinterpret_cast<std::uintptr_t>(pipeline.get());
        const bool planKeeps = planned.tape && planned.replay && planned.plan != nullptr;
        if (!planKeeps || planned.plan->keptSerial != keepSerial || planned.plan->keptHandle != pipelineHandle) recorder->Keep(pipeline);
        if (planKeeps) {
            planned.plan->keptSerial = keepSerial;
            planned.plan->keptHandle = pipelineHandle;
        }
        if (!framebufferFromPass || keepSerial != passBefore.serial) recorder->Keep(framebuffer);
        std::uint32_t keeps = 2u;
        std::uint32_t stageOwners = 0;
        if (meshArgumentOwned != nullptr) {
            recorder->Keep(meshArgumentOwned);
            ++keeps;
        }
        for (std::size_t index = 0; index < stages.size(); ++index) {
            const auto& stage = stages[index];
            for (const auto& owner : stage.owners) recorder->Keep(std::const_pointer_cast<void>(owner));
            stageOwners += static_cast<std::uint32_t>(stage.owners.size());
            if (const auto& tableMap = stageTableMap(index, stage); tableMap != nullptr) {
                recorder->Keep(std::const_pointer_cast<Tables::Mirror>(tableMap));
                ++keeps;
            }
        }
        keeps += stageOwners;
        if (pageTableHandle != VK_NULL_HANDLE && cachedMirrorTable != nullptr) {
            recorder->Keep(cachedMirrorTable);
            ++keeps;
        }
        if (planned.tapping) {
            tapDecisions.Add(RecordPlans::Field::Layout, 0u, handleBits(sets.main));
            tapDecisions.Add(RecordPlans::Field::Layout, 1u, sets.split ? handleBits(sets.fragment) : 0u);
            tapDecisions.Add(RecordPlans::Field::Pipeline, 0u, handleBits(pipeline.get()));
            tapDecisions.Add(RecordPlans::Field::Sets, 0u, static_cast<std::uint64_t>(setDynamicCounts[0] + setDynamicCounts[1]) | (static_cast<std::uint64_t>(setCount) << 8u));
            tapDecisions.Add(RecordPlans::Field::Push, 0u, static_cast<std::uint64_t>(pushStages));
            tapDecisions.Add(RecordPlans::Field::Barrier, 0u, (parameters.indirect || meshRestartActive) ? 2u : 0u);
            tapDecisions.Add(RecordPlans::Field::Draw, 0u, drawValueOf(parameters));
            tapDecisions.Add(RecordPlans::Field::Keep, 0u, keeps + static_cast<std::uint32_t>(targetRecords.size()) + (depthRecord != nullptr ? 1u : 0u));
            tapDecisions.Cover(RecordPlans::Field::Slots);
            for (std::size_t index = 0; index < stages.size(); ++index) {
                if (hasStageOverrides && index < stageOverridesScratch.size() && stageOverridesScratch[index].hasWords) tapDecisions.Add(RecordPlans::Field::Slots, static_cast<std::uint32_t>(index), slotsValue(stageOverridesScratch[index].slots));
            }
            planned.keeps = keeps + static_cast<std::uint32_t>(targetRecords.size()) + (depthRecord != nullptr ? 1u : 0u);
            planned.owners = stageOwners;
        }
        const bool continuedSamePass = memoHit && passOpenBefore && recorder->RenderPassOpen() && recorder->RenderPassGeneration() == passGenBefore && keepSerial == passSerialBefore;
        const bool sameNotedPass = continuedSamePass && lastNotedPassRecorder == recorder->Id() && lastNotedPassGen == passGenBefore && lastNotedPassSerial == keepSerial;
        const auto writeSerialBeforeDepth = Events::GpuWrites().Serial();
        const auto sharedSerialBeforeDepth = Events::Shared().Serial();
        VkImageAspectFlags notedDepthAspects = sameNotedPass && lastNotedDepthRecord == depthRecord.get() ? lastNotedDepthAspects : VkImageAspectFlags{0};
        if (depthRecord != nullptr && state.depth) {
            const VkImageAspectFlags writtenDepthAspects = (state.depthWrite ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) | ((state.stencilTest && writesStencil(state)) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);
            if (writtenDepthAspects != 0u) {
                const bool skipDepthRetire = sameNotedPass && lastNotedDepthRecord == depthRecord.get() && (lastNotedDepthAspects & writtenDepthAspects) == writtenDepthAspects && writeSerialBeforeDepth == lastNotedWriteSerial && sharedSerialBeforeDepth == lastNotedSharedSerial;
                if (!skipDepthRetire) {
                    retireSurfacesUnderDepthWrite(context, *depthRecord, writtenDepthAspects);
                    notedDepthAspects |= writtenDepthAspects;
                }
            }
        }
        if (depthRecord != nullptr && (!sameNotedPass || lastNotedDepthRecord != depthRecord.get())) recorder->Keep(depthRecord);
        if (!targetRecords.empty()) {
            auto* surfaceTable = Resolve::Surfaces();
            const bool diagnosticsOn = nanCensus().draws != 0u || frameCapture().ops != 0u || dumpsRecords();
            const bool canCoalesceTargets = sameNotedPass && !diagnosticsOn;
            const auto writeSerialNow = Events::GpuWrites().Serial();
            const auto sharedSerialNow = Events::Shared().Serial();
            const auto depthGenNow = Images::DepthRecordsOn() ? Images::Depths().Generation() : std::uint64_t{0};
            const bool skipEvents = canCoalesceTargets && writeSerialNow == lastNotedWriteSerial && sharedSerialNow == lastNotedSharedSerial;
            const bool skipMarkBase = skipEvents && depthGenNow == lastNotedDepthGen && !shadowsGhosts() && !censusWatched().any.load(std::memory_order_acquire);
            for (std::size_t index = 0; index < targetRecords.size(); ++index) {
                const auto& record = targetRecords[index];
                if (!skipEvents) {
                    const auto owner = Images::OwnerOf(*record);
                    static_cast<void>(Events::GpuWrites().Note(record->key.address, record->key.bytes, owner));
                    static_cast<void>(Events::Shared().Note(record->key.address, record->key.bytes, owner));
                }
                if (surfaceTable != nullptr) {
                    if (skipMarkBase && record->gpuNewer && record->mirrorStale && !record->retired && record->state == Images::State::Ready && !record->refreshing && record->stamp == sharedSerialNow && record->imageStamp == writeSerialNow) {
                        record->lastWriter = Downgrades::ProgramHash(recordingProgram);
                    } else {
                        markRecordWritten(*recorder, *surfaceTable, *record);
                    }
                }
                if (diagnosticsOn) {
                    if (nanCensus().draws != 0u && (censusReads().empty() || !censusWriters().empty())) censusRecord(context, *recorder, record, stages.empty() ? std::uint64_t{0} : Downgrades::ProgramHash(stages.back().program.codeAddress));
                    if (frameCapture().ops != 0u) captureRecord(context, *recorder, record, stages.empty() ? std::uint64_t{0} : Downgrades::ProgramHash(stages.back().program.codeAddress), false);
                    if (dumpsRecords()) maybeDumpRecord(context, *recorder, record, stages.empty() ? std::uint64_t{0} : Downgrades::ProgramHash(stages.back().program.codeAddress), index < state.colors.size() ? state.colors[index].mip : 0u);
                }
                if (!canCoalesceTargets && record->device != nullptr) recorder->Keep(record->device);
            }
        }
        if (recorder->RenderPassOpen()) {
            lastNotedPassRecorder = recorder->Id();
            lastNotedPassGen = recorder->RenderPassGeneration();
            lastNotedPassSerial = keepSerial;
            lastNotedWriteSerial = Events::GpuWrites().Serial();
            lastNotedSharedSerial = Events::Shared().Serial();
            lastNotedDepthGen = Images::DepthRecordsOn() ? Images::Depths().Generation() : std::uint64_t{0};
            lastNotedDepthRecord = depthRecord.get();
            lastNotedDepthAspects = depthRecord != nullptr ? notedDepthAspects : VkImageAspectFlags{0};
        } else {
            lastNotedPassGen = 0;
            lastNotedDepthRecord = nullptr;
            lastNotedDepthAspects = 0;
        }
        if (frameCapture().ops != 0u) captureOpEnd(context, *recorder, "draw", draw, stages.empty() ? std::uint64_t{0} : Downgrades::ProgramHash(stages.back().program.codeAddress), {parameters.instanceCount, parameters.indexCount, 0u});
        std::vector<bool> storeNow(residents.size(), false);
        for (std::size_t index = 0; index < residents.size(); ++index) {
            auto& resident = residents[index];
            if (!resident->Cached()) recorder->KeepBytes(resident.get(), static_cast<std::size_t>(resident->BudgetBytes()));
            if (resident->Descriptor().tileMode == Graphics::TextureTileMode::kLinear) storeNow[index] = !resident->MarkDrawn(state.colors[index].arraySlice, 1u, state.scissor) || !resident->Cached();
            else resident->MarkSliceDirty(state.colors[index].arraySlice, 1u);
            recorder->Keep(resident);
            if (dumpsRecords()) maybeDumpUpstream(context, *recorder, resident, stages.empty() ? std::uint64_t{0} : Downgrades::ProgramHash(stages.back().program.codeAddress), state.colors[index].mip);
        }
        for (std::size_t index = 0; index < residents.size(); ++index) {
            if (storeNow[index]) Graphics::StorageTexture::FlushPending(residents[index]->Descriptor().baseAddress, static_cast<std::size_t>(residents[index]->GuestBytes()), nullptr, "linear target");
        }
        totals.linearStores += static_cast<std::uint64_t>(std::ranges::count(storeNow, true));
        if (memoizesTargets()) {
            if (recordsTargets()) {
                auto* surfaceTable = Resolve::Surfaces();
                bool retiredAny = false;
                if (continuedSamePass && surfaceTable != nullptr && surfaceTable->Retirements() != recordTargetMemo.surfaceRetirements) {
                    for (const auto& record : targetRecords) {
                        if (record == nullptr || record->retired) {
                            retiredAny = true;
                            break;
                        }
                    }
                }
                if (continuedSamePass && !retiredAny && surfaceTable != nullptr && recordTargetMemo.recorder == recorder->Id() && recordTargetMemo.generation == passGenBefore) {
                    recordTargetMemo.surfaceRetirements = surfaceTable->Retirements();
                    recordTargetMemo.depthGeneration = Images::DepthRecordsOn() ? Images::Depths().Generation() : std::uint64_t{0};
                    recordTargetMemo.valid = true;
                } else {
                    rememberRecordTargets(*recorder, state, views, targetRecords, depthRecord);
                }
            } else {
                rememberTargets(*recorder, state, views, residents);
            }
        }
        if (passTracked) rememberPass(*recorder, onPass, passSeeded ? std::optional<std::uint64_t>(seededValue) : std::nullopt, passResult, keyShape, key, pipelineHandle, framebufferExtent, framebuffer);
        return true;
    }

    void rememberPass(Graphics::Recorder& recorder, bool onPass, std::optional<std::uint64_t> seeded, RecordPlans::PassCheck result, std::uint64_t keyShape, std::uint64_t key, std::uintptr_t pipelineHandle, std::uint64_t framebufferExtent, const std::shared_ptr<Graphics::Framebuffer>& framebuffer) {
        if (!recordTargetMemo.valid || !recorder.RenderPassOpen()) {
            tapePass.Close();
            if (seeded.has_value()) RecordPlans::NotePassCheck(result);
            return;
        }
        const auto after = tapePassId(recorder);
        if (onPass) {
            tapePass.Follow(after);
        } else if (planned.facts != nullptr) {
            tapePass.Open(after, *planned.facts);
            planned.facts = &tapePass.Facts();
        }
        if (seeded.has_value()) tapePass.Seed(*seeded, result);
        tapePass.RememberKey(keyShape, key);
        tapePass.RememberFramebuffer(pipelineHandle, framebufferExtent, framebuffer);
    }

    std::shared_ptr<Images::Surface> targetRecord(const Context& context, const Graphics::ColorTarget& color, VkImageView& view) {
        const auto refuse = [&](const std::string& why) {
            lastTargetRefusal = why;
            totals.recordTargetRefusals++;
            if (recordTargetReasons.size() < 24u || recordTargetReasons.contains(why)) {
                if (recordTargetReasons[why]++ == 0u) std::fprintf(stderr, "[recode-record] first target record refusal: %s\n", why.c_str());
            }
            return std::shared_ptr<Images::Surface>{};
        };
        auto* table = Resolve::Surfaces();
        if (table == nullptr) return refuse("no surface table");
        if (ownsImages()) {
            if (color.samples != 1u) return refuse("multisampled target");
            if ((color.dccAddress != 0u || color.cmaskAddress != 0u) && !Images::MetadataRecords()) return refuse("target with DCC or CMASK metadata");
            if (color.staged) return refuse("staged target");
            if (color.depthSlice != 0u) return refuse("target slice of a volume");
        } else if (color.samples != 1u || color.mipTail || color.dccAddress != 0u || color.cmaskAddress != 0u || color.staged || color.depthSlice != 0u) {
            return refuse("target needs metadata, samples, a mip tail or a slice");
        }
        if (ownsImages()) {
            if (!ownsTargets()) return refuse("target records are off");
            std::string ownedWhy;
            const auto ownedResource = Graphics::SurfaceForTarget(color);
            const auto ownedKey = Images::KeyOf(ownedResource, ownedWhy);
            if (!ownedKey.has_value()) return refuse("target key: " + ownedWhy);
            if ((ownedKey->surface.mips > 1u || color.mipTail) && (!recordsMipChains() || ownedKey->surface.width < mipChainMinWidth())) return refuse("target with a mip chain");
            std::uint32_t containingLayer = 0;
            Absorbed absorbed;
            bool replaced = false;
            askOrigin = "target";
            auto owned = ownedRecord(context, *table, ownedKey->surface, ownedWhy, &containingLayer, &absorbed, &replaced);
            if (owned == nullptr && ownedWhy.empty()) {
                const bool needStorage = !Images::ColorOptimalLayoutEnabled() || storageSurfaceAddresses.contains(ownedKey->surface.address);
                auto adopted = table->CreateResource(ownedKey->surface, ownedResource, ownedWhy, needStorage);
                poisonRecord(context, adopted.get());
                if ((replaced || (clearsTransientWrites() && Events::GpuWrites().ChangedSince(ownedKey->surface.address, ownedKey->surface.bytes, 0u))) && adopted != nullptr && context.recorder != nullptr) startCleared(context, *context.recorder, *table, *adopted, true);
                if (adopted != nullptr && (ownedKey->surface.mips > 1u || zeroesAllNewTargets()) && zeroesNewChains() && context.recorder != nullptr) zeroRecord(context, *context.recorder, *table, *adopted);
                owned = table->Seed(adopted);
                absorbLayers(context, *table, owned, absorbed);
            }
            if (owned == nullptr) return refuse("target surface: " + ownedWhy);
            applyMetadataClear(context, owned, recordingProgram);
            auto* ownedVulkan = dynamic_cast<Images::VulkanSurface*>(owned->device.get());
            if (ownedVulkan == nullptr) return refuse("target surface without a Vulkan image");
            if (!ownedVulkan->AllowsFormat(color.format)) {
                promoteSurfaceToStorage(context, owned, 2u);
                ownedVulkan = dynamic_cast<Images::VulkanSurface*>(owned->device.get());
                if (ownedVulkan == nullptr) return refuse("target surface without a Vulkan image");
            }
            view = ownedVulkan->AttachmentView(color.format, color.mip, containingLayer + ownedResource.baseArray + color.arraySlice, std::max(color.layers, 1u), ownedWhy);
            if (view == VK_NULL_HANDLE) return refuse(ownedWhy);
            return owned;
        }
        std::string why;
        const auto resource = Graphics::SurfaceForTarget(color);
        const auto key = Images::KeyOf(resource, why);
        if (!key.has_value()) return refuse("target key: " + why);
        const auto found = table->FindResource(key->surface, resource, why);
        if (!found.has_value()) return refuse("target surface: " + why);
        auto record = found->surface;
        if (record == nullptr) return refuse("target written by another owner");
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan == nullptr) return refuse("target surface without a Vulkan image");
        view = vulkan->AttachmentView(color.format, color.mip, resource.baseArray + color.arraySlice, std::max(color.layers, 1u), why);
        if (view == VK_NULL_HANDLE) return refuse(why);
        return record;
    }

    static bool layered(std::uint32_t dimension) {
        return dimension == static_cast<std::uint32_t>(Graphics::TextureDimension::k2D) || dimension == static_cast<std::uint32_t>(Graphics::TextureDimension::k2DArray) || dimension == static_cast<std::uint32_t>(Graphics::TextureDimension::kCube);
    }

    static std::shared_ptr<Images::Surface> layersOfRecord(std::span<const std::shared_ptr<Images::Surface>> overlapping, const Images::SurfaceKey& key, std::uint32_t& layer) {
        if (!layered(key.dimension) || key.bytes == 0u) return nullptr;
        for (const auto& record : overlapping) {
            if (!record->seeded || record->retired) continue;
            const auto& held = record->key;
            if (!layered(held.dimension) || held.format != key.format || held.tileMode != key.tileMode || held.width != key.width || held.height != key.height || held.mips != key.mips || held.pitch != key.pitch) continue;
            auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
            if (vulkan == nullptr) continue;
            const auto layers = std::max(vulkan->Geometry().imageLayers, 1u);
            if (layers < 2u || held.bytes % layers != 0u) continue;
            const auto stride = held.bytes / layers;
            if (key.address < held.address || (key.address - held.address) % stride != 0u) continue;
            const auto first = (key.address - held.address) / stride;
            const auto asked = (key.bytes + stride - 1u) / stride;
            if (first + asked > layers) continue;
            layer = static_cast<std::uint32_t>(first);
            return record;
        }
        return nullptr;
    }

    using Absorbed = std::vector<std::pair<std::shared_ptr<Images::Surface>, std::uint32_t>>;

    static bool keepsOverwrittenTableImages() {
        static const bool keeps = std::getenv("APS5_RECODE_TABLE_OVERWRITTEN_REBIND") == nullptr;
        return keeps;
    }

    static bool keepsOverwrittenAcrossTables() {
        static const bool keeps = std::getenv("APS5_RECODE_TABLE_OVERWRITTEN_PER_TABLE") == nullptr;
        return keeps && keepsOverwrittenTableImages();
    }

    static std::uint64_t shapeHash(const Images::SurfaceKey& key) {
        std::uint64_t hash = key.address * 0x9e3779b97f4a7c15ull;
        const std::uint64_t parts[] = {key.bytes, std::uint64_t{key.width} | (std::uint64_t{key.height} << 20u) | (std::uint64_t{key.depth} << 40u), std::uint64_t{key.format} | (std::uint64_t{key.mips} << 16u) | (std::uint64_t{key.tileMode} << 32u) | (std::uint64_t{key.dimension} << 48u), std::uint64_t{key.pitch} | (std::uint64_t{key.pipeBankXor} << 32u)};
        for (const auto part : parts) hash = (hash ^ part) * 0x100000001b3ull;
        return hash;
    }

    void noteOverwrittenShape(const Images::SurfaceKey& key) {
        if (!keepsOverwrittenAcrossTables()) return;
        if (overwrittenShapes.size() >= 65536u) overwrittenShapes.clear();
        overwrittenShapes[shapeHash(key)] = Events::Shared().Serial();
    }

    bool overwrittenShapeKept(const Heap::SlotRequest& request, Images::SurfaceTable* table, std::uint64_t& address, const Images::ImageKey* predecoded = nullptr) {
        if (overwrittenShapes.empty() || table == nullptr) return false;
        std::string why;
        std::optional<Images::ImageKey> decoded;
        const Images::ImageKey* keyPtr = predecoded;
        if (keyPtr == nullptr) {
            decoded = Images::KeyOf(request.words, why);
            if (!decoded.has_value()) return false;
            keyPtr = &*decoded;
        }
        const auto& key = *keyPtr;
        if (key.surface.bytes == 0u) return false;
        const auto found = overwrittenShapes.find(shapeHash(key.surface));
        if (found == overwrittenShapes.end()) return false;
        const bool seeded = table->HoldsSeededBacking(key.surface);
        if (seeded || Events::Shared().ChangedByCpuSince(key.surface.address, key.surface.bytes, found->second)) {
            const auto* source = seeded ? "a record of the shape" : Events::Shared().SourceWithoutOwner(key.surface.address, key.surface.bytes, found->second);
            totals.overwrittenDropSources[source != nullptr ? source : "untracked"]++;
            overwrittenShapes.erase(found);
            totals.overwrittenShapesDropped++;
            return false;
        }
        address = key.surface.address;
        totals.overwrittenShapesKept++;
        return true;
    }

    static void markOverwritten(TableImages& held, std::size_t position) {
        if (held.overwritten.size() < held.records.size()) held.overwritten.resize(held.records.size(), 0u);
        held.overwritten[position] = 1u;
    }

    bool keepsOverwritten(const Heap::SlotRequest& request, Images::SurfaceTable* table, std::uint8_t& flag, std::uint64_t& address) {
        if (table == nullptr) return false;
        std::string why;
        const auto key = Images::KeyOf(request.words, why);
        if (!key.has_value() || key->surface.bytes == 0u) {
            flag = 0u;
            return false;
        }
        if (table->HoldsSeededBacking(key->surface)) {
            flag = 0u;
            totals.tableOverwrittenRevived++;
            return false;
        }
        address = key->surface.address;
        return true;
    }

    static bool layerRunIn(const Images::Surface& record, const Images::SurfaceKey& key, std::uint32_t& first) {
        const auto& held = record.key;
        if (!layered(key.dimension) || !layered(held.dimension) || held.format != key.format || held.tileMode != key.tileMode || held.width != key.width || held.height != key.height || held.mips != key.mips || held.pitch != key.pitch) return false;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record.device.get());
        if (vulkan == nullptr) return false;
        const auto layers = std::max(vulkan->Geometry().imageLayers, 1u);
        if (held.bytes % layers != 0u || held.address < key.address || held.address + held.bytes > key.address + key.bytes) return false;
        const auto stride = held.bytes / layers;
        if ((held.address - key.address) % stride != 0u) return false;
        first = static_cast<std::uint32_t>((held.address - key.address) / stride);
        return true;
    }

    void absorbLayers(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, const Absorbed& absorbed) {
        if (absorbed.empty() || record == nullptr) return;
        auto* target = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        bool copied = false;
        if (target != nullptr && context.recorder != nullptr) {
            drainSurfaces(context, *context.recorder);
            const auto targetLevels = static_cast<std::uint32_t>(std::max<std::size_t>(target->Geometry().mips.size(), 1u));
            const auto targetLayers = std::max(target->Geometry().imageLayers, 1u);
            for (const auto& [held, first] : absorbed) {
                auto* source = dynamic_cast<Images::VulkanSurface*>(held->device.get());
                if (!held->gpuNewer || source == nullptr) continue;
                const auto layers = std::max(source->Geometry().imageLayers, 1u);
                if (first + layers > targetLayers) continue;
                const auto commands = context.recorder->Commands();
                const auto levels = std::min(targetLevels, static_cast<std::uint32_t>(std::max<std::size_t>(source->Geometry().mips.size(), 1u)));
                Images::CopySurfaceContent(context, commands, *source, *target, levels, layers, first);
                context.recorder->Keep(held);
                if (table.ChangedSinceWrite(*held)) totals.layersAbsorbedOverChanges++;
                totals.layersAbsorbed++;
                copied = true;
            }
        }
        for (const auto& [held, first] : absorbed) table.Retire(held, "absorbed as a layer");
        if (copied) markRecordWritten(*context.recorder, table, *record);
    }

    bool replacesWrittenShapes(Images::SurfaceTable& table, const std::vector<std::shared_ptr<Images::Surface>>& overlapping, const Images::SurfaceKey& key) {
        bool any = false;
        for (const auto& record : overlapping) {
            if (!record->seeded || record->retired) continue;
            std::uint32_t first = 0;
            if (layerRunIn(*record, key, first)) {
                totals.shapesKeptForLayers++;
                return false;
            }
            if (!record->gpuNewer) {
                totals.shapesKeptCpuContent++;
                return false;
            }
            if (table.ChangedWithoutOwnerSinceWrite(*record)) {
                totals.shapesKeptChanged++;
                return false;
            }
            static const bool replacesPartial = std::getenv("APS5_RECODE_REPLACE_PARTIAL_SHAPES") != nullptr;
            if (!replacesPartial && (record->key.address < key.address || record->key.address + record->key.bytes > key.address + key.bytes)) {
                totals.shapesKeptPartial++;
                return false;
            }
            any = true;
        }
        return any;
    }

    void noteNewestRecord(const std::vector<std::shared_ptr<Images::Surface>>& overlapping, const Images::SurfaceKey& key) {
        const Images::Surface* first = nullptr;
        const Images::Surface* newest = nullptr;
        std::size_t backings = 0;
        for (const auto& record : overlapping) {
            if (!record->seeded || record->retired) continue;
            if (Images::SameBacking(record->key, key)) {
                backings++;
                if (first == nullptr) first = record.get();
            }
            if (record->gpuNewer && (newest == nullptr || record->imageStamp > newest->imageStamp)) newest = record.get();
        }
        if (backings > 1u) totals.sameBackingSeveral++;
        if (first == nullptr || newest == nullptr || newest == first || newest->imageStamp <= first->imageStamp) return;
        totals.newerOverlapping++;
        if (totals.newerOverlapping > 24u) return;
        const auto& a = first->key;
        const auto& b = newest->key;
        std::fprintf(stderr, "[recode-newest] %s by %016llx asked 0x%llx %ux%u fmt %u: same-backing record %ux%u fmt %u tile %u (gpu %d stamp %llu) is older than overlapping 0x%llx %ux%u fmt %u tile %u (stamp %llu)\n", askOrigin, static_cast<unsigned long long>(Downgrades::ProgramHash(recordingProgram)), static_cast<unsigned long long>(key.address), key.width, key.height, key.format, a.width, a.height, a.format, a.tileMode, first->gpuNewer ? 1 : 0, static_cast<unsigned long long>(first->imageStamp), static_cast<unsigned long long>(b.address), b.width, b.height, b.format, b.tileMode, static_cast<unsigned long long>(newest->imageStamp));
    }

    std::shared_ptr<Images::Surface> ownedRecord(const Context& context, Images::SurfaceTable& table, const Images::SurfaceKey& key, std::string& why, std::uint32_t* layer = nullptr, Absorbed* absorbed = nullptr, bool* replaced = nullptr, bool deferDrain = false) {
        auto ownedMark = TickClock::now();
        thread_local std::vector<std::shared_ptr<Images::Surface>> overlapping;
        struct OverlapGuard {
            std::vector<std::shared_ptr<Images::Surface>>& v;
            ~OverlapGuard() { v.clear(); }
        } overlapGuard{overlapping};
        table.OverlappingInto(key.address, key.bytes, overlapping);
        totals.ownedSplit[0] += elapsed(ownedMark);
        totals.ownedCounts[0] += overlapping.size();
        ownedMark = TickClock::now();
        const auto noteOwned = [&](std::size_t part) {
            totals.ownedSplit[part] += elapsed(ownedMark);
            totals.ownedCounts[part]++;
        };
        askWrites = replaced != nullptr;
        static const bool checksNewest = std::getenv("APS5_RECODE_CHECK_NEWEST_RECORD") != nullptr;
        if (checksNewest) noteNewestRecord(overlapping, key);
        for (const auto& record : overlapping) {
            if (!record->seeded || record->retired || !Images::SameBacking(record->key, key)) continue;
            table.Touch(*record);
            if (refreshesRecords() && table.RefreshIfChanged(record)) {
                totals.recordsRefreshed++;
                if (context.recorder != nullptr && !deferDrain) drainSurfaces(context, *context.recorder);
            }
            noteOwned(1);
            return record;
        }
        if (layer != nullptr) {
            if (auto containing = layersOfRecord(overlapping, key, *layer)) {
                table.Touch(*containing);
                if (replaced == nullptr && refreshesRecords() && refreshesLayerReads()) {
                    if (table.RefreshIfChanged(containing)) {
                        totals.recordsRefreshed++;
                        if (context.recorder != nullptr && !deferDrain) drainSurfaces(context, *context.recorder);
                    }
                }
                totals.layerTargets++;
                noteOwned(2);
                return containing;
            }
        }
        if (replaced == nullptr) totals.shapesReadFirst++;
        if (replaced != nullptr && !handsOverThroughMemory() && replacesWrittenShapes(table, overlapping, key)) {
            if (!pendingGhosts.empty()) {
                const std::pair<std::uint64_t, std::uint64_t> clobber{key.address, key.bytes};
                clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&clobber, 1u));
            }
            for (const auto& record : overlapping) {
                if (!record->seeded || record->retired) continue;
                record->handedToWrite = true;
                table.Retire(record, "replaced by another shape");
                totals.shapesReplaced++;
            }
            *replaced = true;
            noteOwned(3);
            return nullptr;
        }
        const bool willStartCleared = replaced != nullptr && !handsOverThroughMemory() && clearsTransientWrites() && Events::GpuWrites().ChangedSince(key.address, key.bytes, 0u);
        if (willStartCleared && !pendingGhosts.empty()) {
            const std::pair<std::uint64_t, std::uint64_t> clobber{key.address, key.bytes};
            clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&clobber, 1u));
        }
        for (const auto& record : overlapping) {
            if (!record->seeded || record->retired) continue;
            std::uint32_t first = 0;
            if (absorbed != nullptr && layerRunIn(*record, key, first)) {
                absorbed->emplace_back(record, first);
                continue;
            }
            if (willStartCleared && record->gpuNewer && record->key.address >= key.address && record->key.address + record->key.bytes <= key.address + key.bytes) {
                record->handedToWrite = true;
                table.Retire(record, "replaced by cleared shape");
                *replaced = true;
                totals.shapesReplaced++;
                continue;
            }
            if (pendingGhostsEnabled() && willStartCleared && record->gpuNewer && record->mirrorStale && context.recorder != nullptr) {
                const std::pair<std::uint64_t, std::uint64_t> clobber{key.address, key.bytes};
                if (deferGhost(context, table, record, std::span<const std::pair<std::uint64_t, std::uint64_t>>(&clobber, 1u))) {
                    *replaced = true;
                    continue;
                }
            }
            if (!record->gpuNewer && Graphics::IsBlockCompressed(key.format) && Graphics::IsBlockCompressed(record->key.format)) {
                totals.compressedAliases++;
                continue;
            }
            if (replaced == nullptr && keepsReadShapes() && !record->gpuNewer && !record->mirrorStale) {
                totals.readShapesKept++;
                continue;
            }
            if (replaced == nullptr && keepsWrittenSizesForReads() && record->gpuNewer && record->key.width != key.width && record->key.height != key.height) {
                totals.readSizesKeptOverWrites++;
                continue;
            }
            if (replaced == nullptr && keepsWrittenOffsetsForReads() && record->gpuNewer && unrelatedPlacement(record->key, key)) {
                totals.readOffsetsKeptOverWrites++;
                continue;
            }
            if (replaced == nullptr && record->gpuNewer && overlapsDrawTargets(*record)) {
                totals.targetsKeptForReads++;
                continue;
            }
            if (Downgrades::Active() && firstShapePair(key, record->key)) {
                const auto& held = record->key;
                std::fprintf(stderr, "[recode-images] another shape: asked 0x%llx+0x%llx %ux%u depth %u mips %u format %u tile %u dimension %u pitch %u xor %u; record 0x%llx+0x%llx %ux%u depth %u mips %u format %u tile %u dimension %u pitch %u xor %u layers %u%s\n", static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.depth, key.mips, key.format, key.tileMode, key.dimension, key.pitch, key.pipeBankXor, static_cast<unsigned long long>(held.address), static_cast<unsigned long long>(held.bytes), held.width, held.height, held.depth, held.mips, held.format, held.tileMode, held.dimension, held.pitch, held.pipeBankXor, record->device != nullptr && dynamic_cast<Images::VulkanSurface*>(record->device.get()) != nullptr ? dynamic_cast<Images::VulkanSurface*>(record->device.get())->Geometry().imageLayers : 0u, record->gpuNewer ? " (GPU-written: written back)" : "");
            }
            if (Downgrades::Active()) {
                const auto& held = record->key;
                ShapeHandOverKey handOverKey;
                handOverKey.origin = askOrigin;
                handOverKey.programHash = Downgrades::ProgramHash(recordingProgram);
                handOverKey.width = key.width;
                handOverKey.height = key.height;
                handOverKey.depth = key.depth;
                handOverKey.mips = key.mips;
                handOverKey.format = key.format;
                handOverKey.dimension = key.dimension;
                handOverKey.heldWidth = held.width;
                handOverKey.heldHeight = held.height;
                handOverKey.heldDepth = held.depth;
                handOverKey.heldMips = held.mips;
                handOverKey.heldFormat = held.format;
                handOverKey.heldDimension = held.dimension;
                handOverKey.sameShape = key.width == held.width && key.height == held.height && key.format == held.format && key.mips == held.mips;
                if (handOverKey.sameShape) {
                    handOverKey.delta = static_cast<std::int64_t>(key.address) - static_cast<std::int64_t>(held.address);
                    handOverKey.bytes = key.bytes;
                    handOverKey.heldBytes = held.bytes;
                    handOverKey.tileMode = key.tileMode;
                    handOverKey.heldTileMode = held.tileMode;
                    handOverKey.pitch = key.pitch;
                    handOverKey.heldPitch = held.pitch;
                    handOverKey.pipeBankXor = key.pipeBankXor;
                    handOverKey.heldPipeBankXor = held.pipeBankXor;
                }
                totals.shapeHandOvers[handOverKey]++;
            }
            if (Images::WatchesRecords()) {
                char asked[200];
                std::snprintf(asked, sizeof(asked), "%s 0x%llx+0x%llx %ux%u mips %u format %u tile %u by %016llx", askOrigin, static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.mips, key.format, key.tileMode, static_cast<unsigned long long>(Downgrades::ProgramHash(recordingProgram)));
                handOverAsk = asked;
            }
            askKey = &key;
            const bool handed = handOverShape(context, table, record, why);
            askKey = nullptr;
            if (!handed) {
                noteOwned(4);
                return nullptr;
            }
        }
        noteOwned(5);
        return nullptr;
    }

    std::string writeBacksByAskText() const {
        struct Entry {
            std::uint64_t bytes = 0;
            std::uint64_t count = 0;
            const WriteBackAskKey* key = nullptr;
        };
        std::vector<Entry> top;
        top.reserve(totals.writeBacksByAsk.size());
        for (const auto& [ask, tally] : totals.writeBacksByAsk) top.push_back({tally.second, tally.first, &ask});
        std::ranges::sort(top, [](const Entry& a, const Entry& b) {
            return a.bytes != b.bytes ? a.bytes > b.bytes : a.count > b.count;
        });
        std::string text = "largest by ask:";
        for (std::size_t index = 0; index < top.size() && index < 40u; ++index) {
            const auto& key = *top[index].key;
            char askBuf[256];
            if (!key.hasAsk) {
                std::snprintf(askBuf, sizeof(askBuf), "%s %s of %ux%u mips %u format %u by %016llx", key.origin != nullptr ? key.origin : "", key.writes ? "write" : "read", key.recWidth, key.recHeight, key.recMips, key.recFormat, static_cast<unsigned long long>(key.programHash));
            } else {
                std::snprintf(askBuf, sizeof(askBuf), "%s %s of %ux%u mips %u format %u asked %ux%u mips %u format %u at +%lld bytes %llu/%llu by %016llx", key.origin != nullptr ? key.origin : "", key.writes ? "write" : "read", key.recWidth, key.recHeight, key.recMips, key.recFormat, key.askWidth, key.askHeight, key.askMips, key.askFormat, static_cast<long long>(key.delta), static_cast<unsigned long long>(key.askBytes), static_cast<unsigned long long>(key.recBytes), static_cast<unsigned long long>(key.programHash));
            }
            text += " [" + std::string(askBuf) + " x" + std::to_string(top[index].count) + " " + std::to_string(top[index].bytes >> 20u) + " MiB]";
        }
        return text;
    }

    bool overlapsDrawTargets(const Images::Surface& record) const {
        static const bool handsOver = std::getenv("APS5_RECODE_READS_HAND_OVER_TARGETS") != nullptr;
        if (handsOver) return false;
        const auto begin = record.key.address;
        const auto end = begin + record.key.bytes;
        return std::ranges::any_of(drawTargets, [&](const auto& range) { return range.first < end && range.second > begin; });
    }

    void noteDrawTargets(const Resolve::ResolvedDraw& work) {
        drawTargets.clear();
        for (std::size_t index = work.targetBegin; index < work.targetEnd && index < work.uses.size(); ++index) {
            const auto& use = work.uses[index];
            if (use.size != 0u) drawTargets.emplace_back(use.address, use.address + use.size);
        }
    }

    static bool keepsWrittenSizesForReads() {
        static const bool keeps = [] {
            const char* value = std::getenv("APS5_RECODE_READS_KEEP_WRITTEN_SIZES");
            return value == nullptr || std::strcmp(value, "0") != 0;
        }();
        return keeps;
    }

    static bool keepsWrittenOffsetsForReads() {
        static const bool keeps = [] {
            const char* value = std::getenv("APS5_RECODE_READS_KEEP_WRITTEN_OFFSETS");
            return value == nullptr || std::strcmp(value, "0") != 0;
        }();
        return keeps;
    }

    static bool unrelatedPlacement(const Images::SurfaceKey& held, const Images::SurfaceKey& asked) {
        if (held.address == asked.address) return false;
        if (held.width == asked.width && held.height == asked.height && held.mips == asked.mips) return true;
        const auto heldEnd = held.address + held.bytes;
        const auto askedEnd = asked.address + asked.bytes;
        return (held.address < asked.address && heldEnd < askedEnd) || (held.address > asked.address && heldEnd > askedEnd);
    }

    static bool keepsReadShapes() {
        static const bool keeps = [] {
            const char* value = std::getenv("APS5_RECODE_SHAPES_KEEP_READS");
            return value == nullptr || std::strcmp(value, "0") != 0;
        }();
        return keeps;
    }

    bool handOverShape(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, std::string& why) {
        Images::RaiseGeneration(*record);
        applyMetadataClear(context, record, recordingProgram);
        static const bool dropsChangedByLive = std::getenv("APS5_RECODE_DROP_CHANGED_BY_LIVE") != nullptr;
        const bool changed = record->gpuNewer && table.ChangedSinceWrite(*record);
        const bool writesBackAnyway = changed && !dropsChangedByLive && table.ChangedOnlyByLiveRecords(*record);
        if (writesBackAnyway) totals.writtenBackUnderLive++;
        if (censusWatched().any.load(std::memory_order_acquire)) watchRecordEvent(changed && !writesBackAnyway ? "dropped at hand-over" : record->gpuNewer ? "written back at hand-over" : "retired at hand-over", *record, Downgrades::ProgramHash(recordingProgram), changed ? table.ChangeOf(*record) : std::string());
        const bool watches = Images::WatchesRecords();
        std::string outcome;
        if (watches) outcome = std::string("handed over to another shape for a ") + askOrigin + (askWrites ? " write" : " read");
        if (changed && !writesBackAnyway) {
            if (watches) outcome += ", dropped (" + table.ChangeOf(*record) + ")";
            if (Downgrades::Active() && totals.staleShapes < 16u) {
                const auto& held = record->key;
                std::fprintf(stderr, "[recode-images] not written back: record 0x%llx+0x%llx %ux%u depth %u mips %u format %u dimension %u; %s\n", static_cast<unsigned long long>(held.address), static_cast<unsigned long long>(held.bytes), held.width, held.height, held.depth, held.mips, held.format, held.dimension, table.ChangeOf(*record).c_str());
            }
            totals.staleShapes++;
            if (const auto* source = Events::Shared().SourceWithoutOwner(record->key.address, record->key.bytes, record->stamp); source != nullptr) totals.dropSources[source]++;
            if (Downgrades::Watching()) Downgrades::WatchTouch(("a GPU-written record dropped at a hand-over, " + table.ChangeOf(*record)).c_str(), record->key.address, record->key.bytes);
        } else if (record->gpuNewer) {
            std::string reason = "no recorder";
            if (context.recorder != nullptr) {
                writeBackOlderFirst(context, table, record);
                if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
                if (surfaceDetiler->WriteBack(*context.recorder, record, reason)) reason.clear();
            }
            if (Images::WatchesRecords()) outcome += reason.empty() ? ", written back" : ", unwritten (" + reason + ")";
            if (!reason.empty()) {
                totals.writeBacksUnserved++;
                if (seen.insert("unwritten hand-over: " + reason).second) std::fprintf(stderr, "[recode-images] first record retired unwritten at a hand-over: %s\n", reason.c_str());
                if (Downgrades::Watching()) Downgrades::WatchTouch(("a GPU-written record retired unwritten at a hand-over, " + reason).c_str(), record->key.address, record->key.bytes);
            } else {
                const auto writtenAt = record->stamp;
                noteWrittenBack(*context.recorder, record->key.address, record->key.bytes, writesBackAnyway, "hand-over write-backs");
                restampAfterWriteBack(table, record, writtenAt, false);
                totals.writeBacks++;
                totals.writeBackBytes += record->key.bytes;
                if (Downgrades::Active()) {
                    WriteBackAskKey askKeyData;
                    askKeyData.origin = askOrigin;
                    askKeyData.writes = askWrites;
                    askKeyData.programHash = Downgrades::ProgramHash(recordingProgram);
                    askKeyData.recWidth = record->key.width;
                    askKeyData.recHeight = record->key.height;
                    askKeyData.recMips = record->key.mips;
                    askKeyData.recFormat = record->key.format;
                    if (askKey != nullptr) {
                        askKeyData.hasAsk = true;
                        askKeyData.askWidth = askKey->width;
                        askKeyData.askHeight = askKey->height;
                        askKeyData.askMips = askKey->mips;
                        askKeyData.askFormat = askKey->format;
                        askKeyData.delta = static_cast<std::int64_t>(askKey->address) - static_cast<std::int64_t>(record->key.address);
                        askKeyData.askBytes = askKey->bytes;
                        askKeyData.recBytes = record->key.bytes;
                    }
                    auto& tally = totals.writeBacksByAsk[askKeyData];
                    tally.first++;
                    tally.second += record->key.bytes;
                }
            }
        }
        if (watches) {
            outcome += ", asked " + handOverAsk;
            handOverAsk.clear();
        }
        if (askWrites) {
            record->handedToWrite = true;
            noteOverwrittenShape(record->key);
        }
        table.Retire(record, watches ? outcome.c_str() : "handed over to another shape");
        totals.shapesHandedOver++;
        return true;
    }

    void writeBackOlderFirst(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record) {
        static const bool orders = std::getenv("APS5_RECODE_WRITE_BACK_UNORDERED") == nullptr;
        if (!orders || context.recorder == nullptr) return;
        for (const auto& other : table.Overlapping(record->key.address, record->key.bytes)) {
            if (other.get() == record.get() || other->retired || !other->gpuNewer || !other->mirrorStale || other->stamp >= record->stamp) continue;
            if (table.ChangedSinceWrite(*other)) continue;
            if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
            std::string reason;
            if (!surfaceDetiler->WriteBack(*context.recorder, other, reason)) continue;
            const auto writtenAt = other->stamp;
            noteWrittenBack(*context.recorder, other->key.address, other->key.bytes, false, "older-first write-backs");
            restampAfterWriteBack(table, other, writtenAt, true);
            table.MarkWrittenBack(*other);
            totals.olderWrittenBackFirst++;
        }
    }

    void keepColourOver(std::uint64_t begin, std::uint64_t size) {
        static const bool drops = std::getenv("APS5_RECODE_DEPTH_WRITE_BACK_DROPS") != nullptr;
        auto* table = Resolve::Surfaces();
        if (drops || table == nullptr || size == 0u) return;
        for (const auto& record : table->Overlapping(begin, size)) {
            if (record->retired || !record->gpuNewer || !record->mirrorStale) continue;
            table->MarkGpuWritten(*record);
            totals.colourKeptOverDepth++;
        }
    }

    void restampAfterWriteBack(Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, std::uint64_t writtenAt, bool stays) {
        static const bool restamps = std::getenv("APS5_RECODE_WRITE_BACK_NO_RESTAMP") == nullptr;
        if (!restamps) return;
        if (stays && !record->retired && record->gpuNewer) {
            table.MarkGpuWritten(*record);
            totals.writeBackSelfRestamps++;
        }
        for (const auto& other : table.Overlapping(record->key.address, record->key.bytes)) {
            if (other.get() == record.get() || other->retired || !other->gpuNewer || other->stamp <= writtenAt) continue;
            table.MarkGpuWritten(*other);
            totals.writeBackNewerRestamps++;
        }
    }

    void noteWrittenBack(Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes, bool beneathLive = false, const char* source = "record write-backs") {
        if (!Mirror::WritesEnabled()) return;
        if (notesRecordRanges()) {
            UploadClash::NoteTracked(address, bytes);
            const auto mark = MemoryCore::Get().NoteGpuWrite(address, bytes, recorder.OpenBatchSerial());
            if (!mark.upload.empty()) ResidencyService::Get().NoteDirty(mark.upload);
        }
        Downgrades::WatchTouch(beneathLive ? "a record written back beneath a live newer record" : "a record written back", address, bytes);
        if (beneathLive) return;
        const std::array written{std::pair{address, address + bytes}};
        Events::NoteRanges(written, 0, source);
    }

    static std::string& lastRefusedImage() {
        thread_local std::string why;
        return why;
    }

    static void noteRefusedImage(std::string_view why) {
        lastRefusedImage() = why;
        if (auto* table = Resolve::Surfaces(); table != nullptr && ownsImages()) table->NoteRefused(why);
    }

    std::shared_ptr<Images::Surface> ownedStorage(const Context& context, const Heap::SlotRequest& request, std::uint32_t& slot, std::uint64_t program, VkImage* imageOut = nullptr, bool* keptOut = nullptr, const SampledHoist* hoist = nullptr) {
        auto* table = hoist != nullptr ? hoist->table : Resolve::Surfaces();
        if (table == nullptr) return nullptr;
        const bool memoizes = hoist != nullptr ? (hoist->memoizes && ownsStorage()) : (memoizesSampled() && ownsStorage() && targetTraceList().empty() && !Downgrades::Watching());
        const SampledMemoKey memoKey{request.kind, request.words, request.flags};
        const std::size_t fastSlot = static_cast<std::size_t>((SampledMemoHash{}(memoKey) * 11400714819323198485ull) >> 53u) & (storageFastPtrs.size() - 1u);
        if (memoizes) {
            SampledMemo* memoEntry = nullptr;
            if (storageFastPtrs[fastSlot] != nullptr && storageFastKeys[fastSlot] == memoKey) {
                memoEntry = storageFastPtrs[fastSlot];
            } else if (const auto found = storageMemos.find(memoKey); found != storageMemos.end()) {
                memoEntry = &found->second;
                storageFastKeys[fastSlot] = memoKey;
                storageFastPtrs[fastSlot] = memoEntry;
            }
            if (memoEntry == nullptr) totals.storageMemoMisses[0]++;
            if (memoEntry != nullptr) {
                auto held = memoEntry->record.lock();
                const auto heldLayer = memoEntry->layer;
                if (held == nullptr) totals.storageMemoMisses[1]++;
                else if (held->retired) totals.storageMemoMisses[2]++;
                else if (!held->seeded) totals.storageMemoMisses[3]++;
                else if (held->device == nullptr) totals.storageMemoMisses[4]++;
                if (held != nullptr && held->seeded && !held->retired && held->device != nullptr && held->device->SupportsStorage() && memoEntry->surfaceGeneration == held->generation) {
                    const auto currentFrame = hoist != nullptr ? hoist->currentFrame : ResidencyService::Get().Frame();
                    if (memoEntry->touchedFrame != currentFrame) {
                        table->Touch(*held);
                        memoEntry->touchedFrame = currentFrame;
                    }
                    const auto currentShared = hoist != nullptr ? hoist->currentShared : Events::Shared().Serial();
                    const bool refreshes = hoist != nullptr ? hoist->refreshes : refreshesRecords();
                    if (refreshes && !held->gpuNewer && !held->mirrorStale && memoEntry->sharedStamp != currentShared) {
                        if (memoEntry->cleanStamp != 0u && !Events::Shared().ChangedSince(held->key.address, held->key.bytes, memoEntry->cleanStamp, Images::OwnerOf(*held))) {
                            memoEntry->cleanStamp = currentShared;
                        } else if (table->RefreshIfChanged(held)) {
                            totals.recordsRefreshed++;
                            if (context.recorder != nullptr) drainSurfaces(context, *context.recorder);
                            memoEntry->cleanStamp = Events::Shared().Serial();
                        } else {
                            memoEntry->cleanStamp = currentShared;
                        }
                    } else if (held->gpuNewer || held->mirrorStale) {
                        memoEntry->cleanStamp = 0u;
                    }
                    memoEntry->sharedStamp = currentShared;
                    const auto genBefore = held->generation;
                    if (hoist == nullptr || hoist->anyMetadataClears) applyMetadataClear(context, held, program);
                    if (held->generation != genBefore) {
                        memoEntry = nullptr;
                    } else {
                        flushPendingSurfaceClear(context, held);
                        if (!held->retired) {
                            const auto* currentHeap = hoist != nullptr ? hoist->currentHeap : Resolve::HeapDevice();
                            const auto setOutputs = [&]() {
                                if (imageOut != nullptr) *imageOut = memoEntry->image;
                                if (keptOut != nullptr && context.recorder != nullptr) {
                                    const auto batchSerial = hoist != nullptr ? hoist->batchSerial : context.recorder->OpenBatchSerial();
                                    if (batchSerial != 0u && memoEntry->keptSerial == batchSerial) {
                                        *keptOut = true;
                                    } else {
                                        memoEntry->keptSerial = batchSerial;
                                        *keptOut = false;
                                    }
                                }
                            };
                            if (memoEntry->slot != Heap::NoSlot && memoEntry->heap == currentHeap) {
                                slot = memoEntry->slot;
                                totals.storageMemoHits++;
                                setOutputs();
                                return held;
                            }
                            if (auto bound = Resolve::BindRecordSlot(request, std::move(held), slot, heldLayer)) {
                                memoEntry->slot = slot;
                                memoEntry->heap = currentHeap;
                                totals.storageMemoHits++;
                                setOutputs();
                                return bound;
                            }
                            totals.storageMemoMisses[6]++;
                        } else {
                            totals.storageMemoMisses[5]++;
                        }
                    }
                }
                if (memoEntry != nullptr) {
                    storageFastPtrs[fastSlot] = nullptr;
                    storageMemos.erase(memoKey);
                }
            }
        }
        auto missMark = TickClock::now();
        std::string why;
        const auto key = Images::KeyOf(request.words, why);
        if (!key.has_value()) {
            noteRefusedImage("storage: " + why);
            return nullptr;
        }
        const auto& surface = key->surface;
        if (!ownsStorage()) {
            noteRefusedImage("storage records are off");
            return nullptr;
        }
        if (!Resolve::StorageRecordShape(request)) {
            noteRefusedImage("storage with a typed view, atomics or another shape");
            return nullptr;
        }
        std::uint32_t layer = 0;
        Absorbed absorbed;
        bool replaced = false;
        askOrigin = "storage";
        totals.storageSplit[0] += elapsed(missMark);
        missMark = TickClock::now();
        auto record = ownedRecord(context, *table, surface, why, &layer, &absorbed, (request.flags & Heap::RequestFlag::Written) != 0u ? &replaced : nullptr);
        totals.storageSplit[1] += elapsed(missMark);
        missMark = TickClock::now();
        bool created = false;
        if (record == nullptr && why.empty()) {
            layer = 0;
            record = table->Create(surface, request.words, why, true);
            created = record != nullptr;
            poisonRecord(context, record.get());
            if ((replaced || ((request.flags & Heap::RequestFlag::Written) != 0u && clearsTransientWrites() && Events::GpuWrites().ChangedSince(surface.address, surface.bytes, 0u))) && record != nullptr && context.recorder != nullptr) startCleared(context, *context.recorder, *table, *record);
            record = table->Seed(record);
            if (record != nullptr) {
                if (seedsStorageRecords() && context.recorder != nullptr) {
                    drainSurfaces(context, *context.recorder);
                    totals.storageRecordsSeeded++;
                }
                absorbLayers(context, *table, record, absorbed);
            }
        }
        if (record != nullptr && record->device != nullptr && !record->device->SupportsStorage()) {
            promoteSurfaceToStorage(context, record, 3u);
        }
        applyMetadataClear(context, record, program);
        flushPendingSurfaceClear(context, record);
        if (created && (request.flags & Heap::RequestFlag::Written) != 0u && metadataClears != nullptr) metadataClears->Forget(surface.address);
        const std::weak_ptr<Images::Surface> asked = record;
        totals.storageSplit[2] += elapsed(missMark);
        missMark = TickClock::now();
        if (record != nullptr) record = Resolve::BindRecordSlot(request, std::move(record), slot, layer);
        totals.storageSplit[3] += elapsed(missMark);
        missMark = TickClock::now();
        if (record == nullptr) {
            noteRefusedImage("storage: " + (why.empty() ? std::string("no view") : why));
            return nullptr;
        }
        if (memoizes && !(record == asked.lock() && record->seeded && !record->retired)) totals.storageMemoMisses[7]++;
        if (memoizes && record == asked.lock() && record->seeded && !record->retired) {
            if (storageMemos.size() >= SampledMemosKept) {
                totals.storageMemoMisses[8]++;
                storageMemos.clear();
                storageFastPtrs.fill(nullptr);
            }
            VkImage cachedImage = VK_NULL_HANDLE;
            if (record->device != nullptr) cachedImage = reinterpret_cast<VkImage>(record->device->NativeImageHandle());
            const auto batchSerial = context.recorder != nullptr ? context.recorder->OpenBatchSerial() : 0u;
            const auto sharedNow = Events::Shared().Serial();
            const auto cleanNow = (!record->gpuNewer && !record->mirrorStale) ? sharedNow : 0u;
            auto [inserted, _] = storageMemos.insert_or_assign(memoKey, SampledMemo{record, 0, 0, layer, sharedNow, ResidencyService::Get().Frame(), slot, Resolve::HeapDevice(), {}, 0, false, batchSerial, cachedImage, cleanNow, record->generation});
            storageFastKeys[fastSlot] = memoKey;
            storageFastPtrs[fastSlot] = &inserted->second;
            if (imageOut != nullptr) *imageOut = cachedImage;
        }
        totals.storageSplit[4] += elapsed(missMark);
        return record;
    }

    void noteStaleRecordRead(const Resolve::ResolvedStage& stage, const Heap::DeferredImage& deferred) {
        auto* table = Resolve::Surfaces();
        if (table == nullptr) return;
        try {
            const auto resource = Graphics::DecodeTextureResource(deferred.request.words);
            const auto bytes = Graphics::SurfaceGuestBytes(resource);
            for (const auto& record : table->StaleOverlapping(resource.baseAddress, bytes)) {
                char detail[160];
                const auto& held = record->key;
                std::snprintf(detail, sizeof(detail), "existing cache reads 0x%llx %ux%u fmt %u over record 0x%llx+0x%llx %ux%u fmt %u", static_cast<unsigned long long>(resource.baseAddress), resource.width, resource.height, resource.format, static_cast<unsigned long long>(held.address), static_cast<unsigned long long>(held.bytes), held.width, held.height, held.format);
                Downgrades::Note(stage.program.codeAddress, Downgrades::Kind::SampledStaleRecord, deferred.index, detail);
                break;
            }
        } catch (const std::exception&) {
        }
    }

    static const Resolve::StageProgram* gpuImagesProgram(const Resolve::ResolvedDraw& work) {
        if (GpuImages::Installed() == nullptr) return nullptr;
        for (const auto& stage : work.stages) {
            if (stage.program.result != nullptr && stage.program.result->bindlessHeap) return &stage.program;
        }
        return nullptr;
    }

    bool bindGpuImage(const Context& context, const Resolve::StageProgram& program, const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal, const SampledHoist* hoist = nullptr) {
        if ((requests.image.flags & Heap::RequestFlag::Inactive) == 0u) {
            std::shared_ptr<const void> owner;
            std::shared_ptr<Images::Surface> record;
            std::shared_ptr<Images::DepthRecord> depthRecord;
            bool depthStencil = false;
            const Heap::DeferredImage deferred{0u, requests.image};
            if (ownsImages()) {
                if (!ownedSampledSlot(context, program, deferred, out.slot, &owner, &record, hoist, requests.creates, true, nullptr, &depthRecord, 0, 0, &depthStencil)) {
                    refusal = "no record";
                    return false;
                }
                out.owner = std::move(owner);
                if (record != nullptr) {
                    const auto generation = record->generation;
                    out.current = [held = std::weak_ptr<Images::Surface>(record), generation, heap = Resolve::HeapDevice()] {
                        const auto surface = held.lock();
                        return surface != nullptr && Images::Current(*surface, generation) && Resolve::HeapDevice() == heap;
                    };
                    out.refresh = [held = std::weak_ptr<Images::Surface>(record)] {
                        const auto surface = held.lock();
                        auto* surfaces = Resolve::Surfaces();
                        if (surface == nullptr || surfaces == nullptr || !refreshesRecords() || surface->retired || surface->gpuNewer || surface->mirrorStale) return false;
                        return surfaces->RefreshIfChanged(surface);
                    };
                    out.source = record.get();
                    out.address = record->key.address;
                    out.bytes = record->key.bytes;
                } else if (depthRecord != nullptr) {
                    out.current = [held = std::weak_ptr<Images::DepthRecord>(depthRecord), heap = Resolve::HeapDevice()] {
                        const auto live = held.lock();
                        return live != nullptr && !live->Retired() && Resolve::HeapDevice() == heap;
                    };
                    if (depthStencil && depthRecord->Key().stencilAddress != 0u && depthRecord->StencilBytes() != 0u) {
                        out.address = depthRecord->Key().stencilAddress;
                        out.bytes = depthRecord->StencilBytes();
                    } else {
                        out.address = depthRecord->Key().address;
                        out.bytes = depthRecord->PlaneBytes();
                    }
                } else if (Images::DepthRecordsOn()) {
                    const auto depthGeneration = Images::Depths().Generation();
                    out.current = [depthGeneration, heap = Resolve::HeapDevice()] {
                        return Images::Depths().Generation() == depthGeneration && Resolve::HeapDevice() == heap;
                    };
                }
            } else if (!Resolve::BindImageSlot(requests.image, out.slot, out.owner)) {
                refusal = "image";
                return false;
            }
        }
        if (requests.sampled && !Resolve::BindSamplerSlot(requests.sampler, out.samplerSlot, out.samplerOwner)) {
            refusal = "sampler";
            return false;
        }
        return true;
    }

    bool prepareGpuImages(const Context& context, const Resolve::ResolvedDraw& work, bool dispatch, std::string& reason) {
        const auto* program = gpuImagesProgram(work);
        if (program == nullptr || context.recorder == nullptr) return true;
        auto* table = GpuImages::Installed();
        if (planned.tape) flushRunNotes(RecordPlans::Flush::Images);
        SampledHoist hoist;
        const bool hasHoist = ownsImages();
        if (hasHoist) {
            hoist.table = Resolve::Surfaces();
            hoist.memoizes = memoizesSampled() && targetTraceList().empty() && !Downgrades::Watching();
            hoist.refreshes = refreshesRecords();
            hoist.hasSampledHooks = sourcesOfProgram() != 0u || dumpsSampledEnabled() || nanCensus().draws != 0u || frameCapture().ops != 0u;
            hoist.anyMetadataClears = metadataClears != nullptr && metadataClears->AnyPending();
            hoist.depthGeneration = Images::DepthRecordsOn() ? Images::Depths().Generation() : std::uint64_t{0};
            hoist.currentFrame = ResidencyService::Get().Frame();
            hoist.currentShared = Events::Shared().Serial();
            hoist.currentHeap = Resolve::HeapDevice();
            hoist.batchSerial = context.recorder->OpenBatchSerial();
            hoist.deferDrain = false;
        }
        const SampledHoist* hoistPtr = hasHoist ? &hoist : nullptr;
        GpuImages::PrepareNotes notes;
        const GpuImages::Directory::Binder binder = [&](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal) { return bindGpuImage(context, *program, requests, out, refusal, hoistPtr); };
        std::array<GpuImages::OrderedKeys, 8> ordered{};
        std::size_t orderedCount = 0;
        for (const auto& stage : work.stages) {
            if (stage.program.gpuKeys == nullptr || stage.program.result == nullptr || !stage.program.result->bindlessHeap) continue;
            if (orderedCount >= ordered.size()) break;
            ordered[orderedCount++] = {stage.program.gpuKeys.get(), [&, served = &stage.program](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal) { return bindGpuImage(context, *served, requests, out, refusal, hoistPtr); }};
        }
        bool overflowed = false;
        const auto changed = Images::HasChangedSurfaces() ? Images::TakeChangedSurfaces(overflowed) : std::vector<const void*>{};
        if (!table->Prepare(*context.recorder, binder, std::span<const GpuImages::OrderedKeys>(ordered.data(), orderedCount), changed, overflowed, notes, reason, hasHoist ? hoist.depthGeneration : std::uint64_t{0}, hasHoist ? static_cast<const void*>(hoist.currentHeap) : nullptr)) return false;
        if (notes.refreshed != 0u) drainSurfaces(context, *context.recorder);
        table->Served();
        if (notes.refused != 0u) Downgrades::Note(program->codeAddress, Downgrades::Kind::GpuImageRefused, 0u, "a T# the GPU table cannot bind samples zero");
        if (notes.unbound != 0u) Downgrades::Note(program->codeAddress, Downgrades::Kind::GpuImageUnbound, 0u, "a missed T# stays a miss until it binds");
        if (notes.full != 0u) Downgrades::Note(program->codeAddress, Downgrades::Kind::GpuImageTableFull, 0u, "the GPU image table is full");
        if (!dispatch && !GpuImages::CoalesceEnabled() && !context.recorder->RenderPassOpen()) {
            Graphics::RecordMemoryBarrier(context, context.recorder->Commands(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
        return true;
    }

    bool bindOwnedSampled(const Context& context, const Resolve::ResolvedStage& stage, std::vector<std::uint32_t>& slots, const Heap::DeferredImage& deferred, const SampledHoist* hoist = nullptr, std::uint64_t feedbackDepthAddress = 0, std::uint64_t feedbackStencilAddress = 0) {
        std::uint32_t slot = 0;
        if (!ownedSampledSlot(context, stage.program, deferred, slot, nullptr, nullptr, hoist, true, true, nullptr, nullptr, feedbackDepthAddress, feedbackStencilAddress)) return false;
        slots[deferred.index] = slot;
        return true;
    }

    static bool depthSampleCompatible(const Images::DepthKey& depth, const Images::SurfaceKey& surface, bool stencilPlane) {
        if (surface.width != depth.width || surface.height != depth.height) return false;
        if (surface.dimension != static_cast<std::uint32_t>(Graphics::TextureDimension::k2D) && surface.dimension != static_cast<std::uint32_t>(Graphics::TextureDimension::k2DArray)) return false;
        const auto sampled = Graphics::ResolveTextureFormat(surface.format);
        if (stencilPlane) return sampled == VK_FORMAT_R8_UINT || sampled == VK_FORMAT_R8_UNORM;
        if (depth.format == VK_FORMAT_D16_UNORM || depth.format == VK_FORMAT_D16_UNORM_S8_UINT) return sampled == VK_FORMAT_R16_UNORM || sampled == VK_FORMAT_R16_UINT || sampled == VK_FORMAT_R16_SFLOAT;
        if (depth.format == VK_FORMAT_D32_SFLOAT || depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT) return sampled == VK_FORMAT_R32_SFLOAT || sampled == VK_FORMAT_R32_UINT;
        if (depth.format == VK_FORMAT_D24_UNORM_S8_UINT) return sampled == VK_FORMAT_D24_UNORM_S8_UINT || sampled == VK_FORMAT_R32_SFLOAT || sampled == VK_FORMAT_R32_UINT;
        return false;
    }

    std::shared_ptr<Images::Surface> heldRecord(const Context& context, Images::SurfaceTable& table, const Images::SurfaceKey& key, std::uint32_t& layer) {
        thread_local std::vector<std::shared_ptr<Images::Surface>> overlapping;
        struct OverlapGuard {
            std::vector<std::shared_ptr<Images::Surface>>& v;
            ~OverlapGuard() { v.clear(); }
        } overlapGuard{overlapping};
        table.OverlappingInto(key.address, key.bytes, overlapping);
        for (const auto& record : overlapping) {
            if (!record->seeded || record->retired || !Images::SameBacking(record->key, key)) continue;
            table.Touch(*record);
            if (refreshesRecords() && table.RefreshIfChanged(record)) {
                totals.recordsRefreshed++;
                if (context.recorder != nullptr) drainSurfaces(context, *context.recorder);
            }
            return record;
        }
        auto containing = layersOfRecord(overlapping, key, layer);
        if (containing != nullptr) table.Touch(*containing);
        return containing;
    }

    bool trySampledMemoHit(const Context& context, const Resolve::StageProgram& program, const Heap::DeferredImage& deferred, std::uint32_t& boundSlot, std::shared_ptr<const void>* bound = nullptr, std::shared_ptr<Images::Surface>* boundRecord = nullptr, const SampledHoist* hoist = nullptr, std::shared_ptr<Images::DepthRecord>* boundDepth = nullptr, std::uint64_t feedbackDepthAddress = 0, std::uint64_t feedbackStencilAddress = 0, bool* boundDepthStencil = nullptr) {
        const bool memoizes = hoist != nullptr ? hoist->memoizes : (memoizesSampled() && targetTraceList().empty() && !Downgrades::Watching());
        if (!memoizes) return false;
        auto* table = hoist != nullptr ? hoist->table : Resolve::Surfaces();
        if (table == nullptr) return false;
        const auto codeAddress = program.codeAddress;
        const SampledMemoKey memoKey{deferred.request.kind, deferred.request.words};
        const auto depthGeneration = hoist != nullptr ? hoist->depthGeneration : (Images::DepthRecordsOn() ? Images::Depths().Generation() : std::uint64_t{0});
        const std::size_t fastSlot = static_cast<std::size_t>((SampledMemoHash{}(memoKey) * 11400714819323198485ull) >> 50u) & (sampledFastPtrs.size() - 1u);
        SampledMemo* memoEntry = nullptr;
        if (sampledFastPtrs[fastSlot] != nullptr && sampledFastKeys[fastSlot] == memoKey) {
            memoEntry = sampledFastPtrs[fastSlot];
        } else if (const auto found = sampledMemos.find(memoKey); found != sampledMemos.end()) {
            memoEntry = &found->second;
            sampledFastKeys[fastSlot] = memoKey;
            sampledFastPtrs[fastSlot] = memoEntry;
        }
        if (memoEntry == nullptr) return false;
        if (memoEntry->depthAddress != 0u) {
            const auto depthRecord = memoEntry->depth.lock();
            bool depthOk = memoEntry->depths == depthGeneration;
            if (!depthOk && depthRecord != nullptr) {
                bool stencilPlane = false;
                if (Images::Depths().At(memoEntry->depthAddress, stencilPlane) == depthRecord && stencilPlane == memoEntry->stencil) {
                    memoEntry->depths = depthGeneration;
                    depthOk = true;
                }
            }
            if (depthRecord != nullptr && depthOk) {
                if ((feedbackDepthAddress != 0u && memoEntry->depthAddress == feedbackDepthAddress) || (feedbackStencilAddress != 0u && memoEntry->depthAddress == feedbackStencilAddress)) return false;
                if (depthRecord->PendingClear() && context.recorder != nullptr) {
                    const auto clearCmd = context.recorder->Commands();
                    depthRecord->FlushPendingClear(clearCmd);
                    if (Images::DepthOptimalLayoutEnabled()) depthRecord->EnsureLayout(clearCmd, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
                }
                if (Images::DepthOptimalLayoutEnabled() && depthRecord->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                    noteDepthInAttachmentLayout(depthRecord);
                }
                const auto* currentHeap = hoist != nullptr ? hoist->currentHeap : Resolve::HeapDevice();
                std::uint32_t slot = memoEntry->slot;
                bool boundSlotOk = false;
                const VkImageLayout depthSampleLayout = Images::DepthOptimalLayoutEnabled() ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                if (slot != Heap::NoSlot && memoEntry->heap == currentHeap) {
                    boundSlotOk = true;
                } else if (Resolve::BindViewSlot(deferred.request, memoEntry->view, depthSampleLayout, depthRecord, slot)) {
                    memoEntry->slot = slot;
                    memoEntry->heap = currentHeap;
                    boundSlotOk = true;
                }
                if (boundSlotOk) {
                    boundSlot = slot;
                    if (bound != nullptr) *bound = depthRecord;
                    if (boundRecord != nullptr) boundRecord->reset();
                    if (boundDepth != nullptr) *boundDepth = depthRecord;
                    if (boundDepthStencil != nullptr) *boundDepthStencil = depthRecord->Key().stencilAddress != 0u && memoEntry->depthAddress == depthRecord->Key().stencilAddress;
                    if (context.recorder != nullptr) {
                        const auto batchSerial = hoist != nullptr ? hoist->batchSerial : context.recorder->OpenBatchSerial();
                        if (batchSerial == 0u || memoEntry->keptSerial != batchSerial) {
                            context.recorder->Keep(depthRecord);
                            memoEntry->keptSerial = batchSerial;
                        }
                    }
                    totals.depthRecordsSampled++;
                    totals.sampledMemoHits++;
                    return true;
                }
            }
            sampledFastPtrs[fastSlot] = nullptr;
            sampledMemos.erase(memoKey);
        } else {
            const auto record = memoEntry->record.lock();
            const auto memoView = memoEntry->view;
            bool depthOk = memoEntry->depths == depthGeneration;
            if (!depthOk && record != nullptr) {
                if (!Images::Depths().Overlaps(record->key.address, record->key.bytes)) {
                    memoEntry->depths = depthGeneration;
                    depthOk = true;
                }
            }
            if (record != nullptr && record->seeded && !record->retired && record->device != nullptr && memoEntry->surfaceGeneration == record->generation && depthOk) {
                const auto currentFrame = hoist != nullptr ? hoist->currentFrame : ResidencyService::Get().Frame();
                if (memoEntry->touchedFrame != currentFrame) {
                    table->Touch(*record);
                    memoEntry->touchedFrame = currentFrame;
                }
                const auto currentShared = hoist != nullptr ? hoist->currentShared : Events::Shared().Serial();
                const bool refreshes = hoist != nullptr ? hoist->refreshes : refreshesRecords();
                if (refreshes && !record->gpuNewer && !record->mirrorStale && memoEntry->sharedStamp != currentShared) {
                    if (memoEntry->cleanStamp != 0u && !Events::Shared().ChangedSince(record->key.address, record->key.bytes, memoEntry->cleanStamp, Images::OwnerOf(*record))) {
                        memoEntry->cleanStamp = currentShared;
                    } else if (table->RefreshIfChanged(record)) {
                        totals.recordsRefreshed++;
                        if (context.recorder != nullptr && (hoist == nullptr || !hoist->deferDrain)) drainSurfaces(context, *context.recorder);
                        memoEntry->cleanStamp = Events::Shared().Serial();
                    } else {
                        memoEntry->cleanStamp = currentShared;
                    }
                } else if (record->gpuNewer || record->mirrorStale) {
                    memoEntry->cleanStamp = 0u;
                }
                memoEntry->sharedStamp = currentShared;
                const auto genBefore = record->generation;
                if (hoist == nullptr || hoist->anyMetadataClears) applyMetadataClear(context, record, codeAddress);
                if (record->generation != genBefore) return false;
                flushPendingSurfaceClear(context, record);
                const auto* currentHeap = hoist != nullptr ? hoist->currentHeap : Resolve::HeapDevice();
                std::uint32_t slot = memoEntry->slot;
                bool boundSlotOk = false;
                if (!record->retired && record->device != nullptr) {
                    if (slot != Heap::NoSlot && memoEntry->heap == currentHeap) {
                        boundSlotOk = true;
                    } else if (Resolve::BindViewSlot(deferred.request, memoView, record->device->Layout(), record->device, slot)) {
                        memoEntry->slot = slot;
                        memoEntry->heap = currentHeap;
                        boundSlotOk = true;
                    }
                }
                if (boundSlotOk) {
                    if (auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get()); vulkan != nullptr && vulkan->OptimalLayout() && vulkan->CurrentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                        noteColorInAttachmentLayout(record);
                    }
                    const bool hasHooks = hoist != nullptr ? hoist->hasSampledHooks : (sourcesOfProgram() != 0u || dumpsSampledEnabled() || nanCensus().draws != 0u || frameCapture().ops != 0u);
                    if (hasHooks) {
                        if (sourcesOfProgram() != 0u) noteSampledSource(Downgrades::ProgramHash(codeAddress), record->key.address, record->key.bytes);
                        if (dumpsSampledEnabled() && context.recorder != nullptr) maybeDumpSampled(context, *context.recorder, record, Downgrades::ProgramHash(codeAddress));
                        if (context.recorder != nullptr && nanCensus().draws != 0u && censusReadsOf(Downgrades::ProgramHash(codeAddress))) censusRecord(context, *context.recorder, record, Downgrades::ProgramHash(codeAddress), true);
                        if (context.recorder != nullptr && frameCapture().ops != 0u) captureRecord(context, *context.recorder, record, Downgrades::ProgramHash(codeAddress), true);
                    }
                    boundSlot = slot;
                    if (bound != nullptr) *bound = record->device;
                    if (boundRecord != nullptr) *boundRecord = record;
                    if (context.recorder != nullptr) {
                        const auto batchSerial = hoist != nullptr ? hoist->batchSerial : context.recorder->OpenBatchSerial();
                        if (batchSerial == 0u || memoEntry->keptSerial != batchSerial) {
                            context.recorder->Keep(record->device);
                            memoEntry->keptSerial = batchSerial;
                        }
                    }
                    totals.recordSampled++;
                    totals.sampledMemoHits++;
                    return true;
                }
            }
            sampledFastPtrs[fastSlot] = nullptr;
            sampledMemos.erase(memoKey);
        }
        return false;
    }

    bool ownedSampledSlot(const Context& context, const Resolve::StageProgram& program, const Heap::DeferredImage& deferred, std::uint32_t& boundSlot, std::shared_ptr<const void>* bound = nullptr, std::shared_ptr<Images::Surface>* boundRecord = nullptr, const SampledHoist* hoist = nullptr, bool creates = true, bool checkMemo = true, const Images::ImageKey* predecoded = nullptr, std::shared_ptr<Images::DepthRecord>* boundDepth = nullptr, std::uint64_t feedbackDepthAddress = 0, std::uint64_t feedbackStencilAddress = 0, bool* boundDepthStencil = nullptr) {
        const auto codeAddress = program.codeAddress;
        auto* table = hoist != nullptr ? hoist->table : Resolve::Surfaces();
        if (table == nullptr) return false;
        if (checkMemo && trySampledMemoHit(context, program, deferred, boundSlot, bound, boundRecord, hoist, boundDepth, feedbackDepthAddress, feedbackStencilAddress, boundDepthStencil)) return true;
        const bool memoizes = hoist != nullptr ? hoist->memoizes : (memoizesSampled() && targetTraceList().empty() && !Downgrades::Watching());
        const SampledMemoKey memoKey{deferred.request.kind, deferred.request.words};
        const auto depthGeneration = hoist != nullptr ? hoist->depthGeneration : (Images::DepthRecordsOn() ? Images::Depths().Generation() : std::uint64_t{0});
        const std::size_t fastSlot = static_cast<std::size_t>((SampledMemoHash{}(memoKey) * 11400714819323198485ull) >> 50u) & (sampledFastPtrs.size() - 1u);
        std::string why;
        std::optional<Images::ImageKey> decoded;
        const Images::ImageKey* key = predecoded;
        if (key == nullptr) {
            decoded = Images::KeyOf(deferred.request.words, why);
            if (!decoded.has_value()) {
                noteRefusedImage("sampled: " + why);
                return false;
            }
            key = &*decoded;
        }
        const auto& surface = key->surface;
        if (!Resolve::SampledRecordsAll() && !table->Holds(surface.address, surface.bytes)) return false;
        if (Images::DepthRecordsOn()) {
            const auto layers = key->view.lastArray + 1u;
            if (creates && gathersDepthArrays() && layers > 1u && key->view.baseArray == 0u && surface.bytes != 0u && surface.bytes % layers == 0u && surface.tileMode == static_cast<std::uint32_t>(Graphics::TextureTileMode::kZ64KBX) && (surface.format == 7u || surface.format == 20u || surface.format == 22u)) {
                std::vector<std::shared_ptr<Images::DepthRecord>> sources;
                if (auto array = Images::Depths().ArrayAt(context, surface.address, layers, surface.width, surface.height, surface.bytes / layers, sources)) {
                    std::uint32_t arraySlot = 0;
                    if (Resolve::BindViewSlot(deferred.request, reinterpret_cast<std::uint64_t>(array->View()), VK_IMAGE_LAYOUT_GENERAL, array, arraySlot)) {
                        boundSlot = arraySlot;
                        if (bound != nullptr) *bound = array;
                        if (boundRecord != nullptr) boundRecord->reset();
                        if (context.recorder != nullptr) context.recorder->Keep(array);
                        totals.depthRecordsSampled++;
                        totals.depthArraysSampled++;
                        return true;
                    }
                }
            }
            bool stencilPlane = false;
            if (auto depth = Images::Depths().At(surface.address, stencilPlane); depth != nullptr && depthSampleCompatible(depth->Key(), surface, stencilPlane)) {
                if (depthSampledLines < 64u && seen.insert("depth sampled " + std::to_string(surface.address) + "/" + std::to_string(key->view.baseArray) + "-" + std::to_string(layers) + " by " + std::to_string(Downgrades::ProgramHash(codeAddress))).second && ++depthSampledLines != 0u) std::fprintf(stderr, "[recode-depth] sampled read of record 0x%llx by %016llx: view layers %u-%u, surface 0x%llx bytes %ux%u depth %u dimension %u format %u, stencil %d\n", static_cast<unsigned long long>(depth->Key().address), static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), key->view.baseArray, key->view.lastArray, static_cast<unsigned long long>(surface.bytes), surface.width, surface.height, surface.depth, surface.dimension, surface.format, stencilPlane ? 1 : 0);
                const bool arrayKind = deferred.request.kind >= ShaderRecompiler::RuntimeAbi::FirstImageBinding && (deferred.request.kind - ShaderRecompiler::RuntimeAbi::FirstImageBinding) % 7u == 3u;
                if (creates && !stencilPlane && gathersDepthArrays() && layers > 1u && key->view.baseArray == 0u) {
                    std::vector<std::shared_ptr<Images::DepthRecord>> sources;
                    if (auto array = Images::Depths().ArrayAt(context, surface.address, layers, sources)) {
                        std::uint32_t arraySlot = 0;
                        if (Resolve::BindViewSlot(deferred.request, reinterpret_cast<std::uint64_t>(array->View()), VK_IMAGE_LAYOUT_GENERAL, array, arraySlot)) {
                            boundSlot = arraySlot;
                            if (bound != nullptr) *bound = array;
                            if (boundRecord != nullptr) boundRecord->reset();
                            if (context.recorder != nullptr) context.recorder->Keep(array);
                            totals.depthRecordsSampled++;
                            totals.depthArraysSampled++;
                            return true;
                        }
                    }
                }
                if (!stencilPlane && gathersDepthArrays() && key->view.baseArray != 0u && key->view.baseArray == key->view.lastArray) {
                    auto layer = Images::Depths().LayerAt(surface.address, key->view.baseArray);
                    if (seen.insert("depth layer " + std::to_string(surface.address) + "/" + std::to_string(key->view.baseArray)).second) std::fprintf(stderr, "[recode-depth] layer %u of 0x%llx: %s\n", key->view.baseArray, static_cast<unsigned long long>(surface.address), layer != nullptr ? "record found" : "no record");
                    if (layer != nullptr) {
                        depth = std::move(layer);
                        totals.depthLayersSampled++;
                    }
                }
                const bool depthFeedback = (feedbackDepthAddress != 0u && surface.address == feedbackDepthAddress) || (feedbackStencilAddress != 0u && surface.address == feedbackStencilAddress);
                if (depth->PendingClear() && context.recorder != nullptr) {
                    const auto clearCmd = context.recorder->Commands();
                    depth->FlushPendingClear(clearCmd);
                    if (Images::DepthOptimalLayoutEnabled() && !depthFeedback) depth->EnsureLayout(clearCmd, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
                }
                const auto depthView = !stencilPlane && arrayKind && gathersDepthArrays() ? depth->SampledArrayView() : depth->SampledView(stencilPlane);
                const VkImageLayout depthSampleLayout = (Images::DepthOptimalLayoutEnabled() && !depthFeedback) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                if (depthSampleLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL && depth->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                    noteDepthInAttachmentLayout(depth);
                }
                std::uint32_t depthSlot = 0;
                if (depthView != VK_NULL_HANDLE && Resolve::BindViewSlot(deferred.request, reinterpret_cast<std::uint64_t>(depthView), depthSampleLayout, depth, depthSlot)) {
                    if (memoizes && !depthFeedback && key->view.baseArray == 0u) {
                        if (sampledMemos.size() >= SampledMemosKept) {
                            sampledMemos.clear();
                            sampledFastPtrs.fill(nullptr);
                        }
                        SampledMemo memo;
                        memo.depth = depth;
                        memo.depthAddress = surface.address;
                        memo.view = reinterpret_cast<std::uint64_t>(depthView);
                        memo.depths = depthGeneration;
                        memo.stencil = stencilPlane;
                        memo.slot = depthSlot;
                        memo.heap = Resolve::HeapDevice();
                        auto& stored = (sampledMemos[memoKey] = std::move(memo));
                        sampledFastKeys[fastSlot] = memoKey;
                        sampledFastPtrs[fastSlot] = &stored;
                    }
                    boundSlot = depthSlot;
                    if (bound != nullptr) *bound = depth;
                    if (boundRecord != nullptr) boundRecord->reset();
                    if (boundDepth != nullptr) *boundDepth = depth;
                    if (boundDepthStencil != nullptr) *boundDepthStencil = stencilPlane;
                    if (context.recorder != nullptr) context.recorder->Keep(depth);
                    totals.depthRecordsSampled++;
                    return true;
                }
            }
        }
        std::uint32_t layer = 0;
        Absorbed absorbed;
        askOrigin = "sampled";
        auto record = creates ? ownedRecord(context, *table, surface, why, &layer, &absorbed, nullptr, hoist != nullptr && hoist->deferDrain) : heldRecord(context, *table, surface, layer);
        if (record == nullptr && !creates) return false;
        if (record == nullptr && why.empty()) {
            layer = 0;
            const bool needStorage = (!Images::ColorOptimalLayoutEnabled() && Graphics::BlockWidth(surface.format) == 1u) || storageSurfaceAddresses.contains(surface.address);
            record = table->Create(surface, deferred.request.words, why, needStorage);
            poisonRecord(context, record.get());
            record = table->Seed(record);
            if (record != nullptr) {
                if (context.recorder != nullptr && (hoist == nullptr || !hoist->deferDrain || !absorbed.empty())) drainSurfaces(context, *context.recorder);
                absorbLayers(context, *table, record, absorbed);
                totals.sampledRecordsCreated++;
                const bool fromTable = hoist != nullptr && hoist->deferDrain;
                const bool overGpu = Events::GpuWrites().ChangedSince(surface.address, surface.bytes, 0u);
                totals.sampledCreatedBy[(fromTable ? 2u : 0u) + (overGpu ? 1u : 0u)]++;
                if (Downgrades::Active()) {
                    char shape[200];
                    std::snprintf(shape, sizeof(shape), "0x%llx+0x%llx %ux%u depth %u mips %u format %u dimension %u tile %u pitch %u xor %u by %016llx", static_cast<unsigned long long>(surface.address), static_cast<unsigned long long>(surface.bytes), surface.width, surface.height, surface.depth, surface.mips, surface.format, surface.dimension, surface.tileMode, surface.pitch, surface.pipeBankXor, static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)));
                    totals.sampledCreations[shape]++;
                }
                if (!overGpu && surface.bytes <= (256ull << 10u)) MemoryCore::Get().OpenWhole(surface.address, surface.bytes);
                Downgrades::WatchTouch("a record made from memory for a sampled read", surface.address, surface.bytes);
            }
        }
        if (Downgrades::Watching()) Downgrades::WatchProgramRead(codeAddress, surface.address, surface.bytes);
        applyMetadataClear(context, record, codeAddress);
        flushPendingSurfaceClear(context, record);
        auto viewKey = key->view;
        viewKey.baseArray += layer;
        viewKey.lastArray += layer;
        if (record != nullptr) noteSampledSource(Downgrades::ProgramHash(codeAddress), record->key.address, record->key.bytes);
        if (record != nullptr && context.recorder != nullptr) maybeDumpSampled(context, *context.recorder, record, Downgrades::ProgramHash(codeAddress));
        if (record != nullptr && context.recorder == nullptr && dumpsSampled(Downgrades::ProgramHash(codeAddress)) && pendingSampledDumps.size() < 64u) pendingSampledDumps.emplace_back(record, Downgrades::ProgramHash(codeAddress));
        if (record != nullptr && sourcesOfProgram() == 0 && !targetTraceList().empty() && tracedProgram(Downgrades::ProgramHash(codeAddress)) && targetTraceLines.fetch_add(1, std::memory_order_relaxed) < (targetTraceList() == "all" ? 20000u : 400u)) {
            std::fprintf(stderr, "[recode-sampled] program %016llx slot %u kind %u 0x%llx %ux%u mips %u view levels %u-%u layers %u-%u format %u -> record 0x%llx mips %u\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), deferred.index, deferred.request.kind, static_cast<unsigned long long>(surface.address), surface.width, surface.height, surface.mips, viewKey.baseLevel, viewKey.lastLevel, viewKey.baseArray, viewKey.lastArray, viewKey.format, static_cast<unsigned long long>(record->key.address), record->key.mips);
        }
        auto view = record != nullptr ? record->device->View(viewKey, deferred.request.kind, why) : std::uint64_t{0};
        if (view == 0u && record != nullptr) {
            if (auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get()); vulkan != nullptr && !vulkan->AllowsAllFormats()) {
                promoteSurfaceToStorage(context, record, 4u);
                why.clear();
                view = record->device->View(viewKey, deferred.request.kind, why);
            }
        }
        std::uint32_t slot = 0;
        if (view == 0u || record == nullptr || record->device == nullptr || !Resolve::BindViewSlot(deferred.request, view, record->device->Layout(), record->device, slot)) {
            noteRefusedImage("sampled: " + (why.empty() ? std::string("another shape of a recode record") : why));
            return false;
        }
        if (auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get()); vulkan != nullptr && vulkan->OptimalLayout() && vulkan->CurrentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            noteColorInAttachmentLayout(record);
        }
        boundSlot = slot;
        if (memoizes && record->seeded && !record->retired) {
            if (sampledMemos.size() >= SampledMemosKept) {
                sampledMemos.clear();
                sampledFastPtrs.fill(nullptr);
            }
            const auto sharedNow = Events::Shared().Serial();
            const auto cleanNow = (!record->gpuNewer && !record->mirrorStale) ? sharedNow : 0u;
            auto& stored = (sampledMemos[memoKey] = SampledMemo{record, view, depthGeneration, 0u, sharedNow, ResidencyService::Get().Frame(), slot, Resolve::HeapDevice(), {}, 0, false, 0u, VK_NULL_HANDLE, cleanNow, record->generation});
            sampledFastKeys[fastSlot] = memoKey;
            sampledFastPtrs[fastSlot] = &stored;
        }
        if (bound != nullptr) *bound = record->device;
        if (boundRecord != nullptr) *boundRecord = record;
        if (context.recorder != nullptr) context.recorder->Keep(record->device);
        if (context.recorder != nullptr && nanCensus().draws != 0u && censusReadsOf(Downgrades::ProgramHash(codeAddress))) censusRecord(context, *context.recorder, record, Downgrades::ProgramHash(codeAddress), true);
        if (context.recorder != nullptr && frameCapture().ops != 0u) captureRecord(context, *context.recorder, record, Downgrades::ProgramHash(codeAddress), true);
        totals.recordSampled++;
        return true;
    }

    bool targetsFromMemo(const Context& context, const Graphics::Recorder& recorder, const Graphics::State& state, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Graphics::StorageTexture>>& residents) {
        const auto& memo = targetMemo;
        if (recorder.Id() != memo.recorder || !recorder.RenderPassOpen() || recorder.RenderPassGeneration() != memo.generation) return false;
        if (GuestMemory::CollectEpoch() != memo.epoch || GuestMemory::ProofSerial() != memo.proof || Graphics::StorageTexture::PendingSerial() != memo.pending) return false;
        if (state.colors.size() != memo.colors.size() || !std::equal(state.colors.begin(), state.colors.end(), memo.colors.begin())) return false;
        if (state.depth.has_value() != memo.depth.has_value()) return false;
        if (state.depth && (!(*state.depth == *memo.depth) || state.depthWrite != memo.depthWrite || state.stencilTest != memo.stencilTest || writesStencil(state) != memo.stencilWritten || Graphics::DepthSurfacesSerial() != memo.depthSerial || Graphics::DepthSurfacesReleased() != memo.depthReleased)) return false;
        for (std::size_t index = 0; index < memo.residents.size(); ++index) {
            auto resident = memo.residents[index].lock();
            if (resident == nullptr || resident->Version() != memo.versions[index] || !Graphics::StorageImageCached(context, resident.get()) || !Graphics::StorageImageServesKeys(*resident, Graphics::SurfaceForTarget(state.colors[index]).dccAddress)) return false;
            views.push_back(memo.views[index]);
            owners.push_back(resident);
            residents.push_back(std::move(resident));
        }
        if (state.depth) views.push_back(memo.depthView);
        return true;
    }

    void rememberTargets(const Graphics::Recorder& recorder, const Graphics::State& state, std::span<const VkImageView> views, std::span<const std::shared_ptr<Graphics::StorageTexture>> residents) {
        auto& memo = targetMemo;
        const auto epoch = GuestMemory::CollectEpoch();
        const bool eligible = epoch != 0 && recorder.RenderPassOpen() && views.size() == residents.size() + (state.depth ? 1u : 0u) && (!state.depth || state.depth->samples == 1u) && std::ranges::all_of(state.colors, [](const Graphics::ColorTarget& color) { return color.samples == 1u && !color.staged && color.partialWriteMask == 0u; }) && std::ranges::all_of(residents, [](const std::shared_ptr<Graphics::StorageTexture>& resident) { return resident->Cached() && resident->Descriptor().tileMode != Graphics::TextureTileMode::kLinear; });
        if (!eligible) return;
        memo.valid = true;
        memo.recorder = recorder.Id();
        memo.generation = recorder.RenderPassGeneration();
        memo.epoch = epoch;
        memo.proof = GuestMemory::ProofSerial();
        memo.pending = Graphics::StorageTexture::PendingSerial();
        memo.depthSerial = Graphics::DepthSurfacesSerial();
        memo.depthReleased = Graphics::DepthSurfacesReleased();
        memo.colors.assign(state.colors.begin(), state.colors.end());
        memo.residents.assign(residents.begin(), residents.end());
        memo.versions.clear();
        for (const auto& resident : residents) memo.versions.push_back(resident->Version());
        memo.views.assign(views.begin(), views.begin() + static_cast<std::ptrdiff_t>(residents.size()));
        memo.depth = state.depth;
        memo.depthWrite = state.depthWrite;
        memo.stencilTest = state.stencilTest;
        memo.stencilWritten = state.depth ? writesStencil(state) : false;
        memo.depthView = state.depth ? views.back() : VK_NULL_HANDLE;
    }

    bool refusesTargetMemo(std::size_t why) {
        totals.targetMemoRefusals[why]++;
        return false;
    }

    bool recordTargetsFromMemo(Graphics::Recorder& recorder, const Graphics::State& state, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Images::Surface>>& targetRecords, std::shared_ptr<Images::DepthRecord>& depthRecord) {
        const auto& memo = recordTargetMemo;
        if (recorder.Id() != memo.recorder || !recorder.RenderPassOpen() || recorder.RenderPassGeneration() != memo.generation) return refusesTargetMemo(1);
        if (targetDetailOn() || !targetTraceList().empty() || frameCapture().ops != 0u || dumpsRecords()) return refusesTargetMemo(2);
        if (metadataClears != nullptr && metadataClears->AnyPending()) {
            for (const auto& record : memo.targetRecords) {
                if (record != nullptr && metadataClears->Pending(record->key.address, record->key.bytes)) return refusesTargetMemo(3);
            }
        }
        auto* table = Resolve::Surfaces();
        if (table == nullptr || table->Retirements() != memo.surfaceRetirements) return refusesTargetMemo(4);
        if (state.colors.size() != memo.colors.size() || !std::equal(state.colors.begin(), state.colors.end(), memo.colors.begin())) return refusesTargetMemo(5);
        if (state.depth.has_value() != memo.depth.has_value()) return refusesTargetMemo(6);
        if (state.depth && (!(*state.depth == *memo.depth) || state.depthWrite != memo.depthWrite || state.stencilTest != memo.stencilTest || writesStencil(state) != memo.stencilWritten || memo.depthRecord == nullptr || (Images::DepthRecordsOn() && Images::Depths().Generation() != memo.depthGeneration) || memo.depthRecord->HasPendingUpdates())) return refusesTargetMemo(6);
        for (const auto& record : memo.targetRecords) {
            if (record == nullptr || record->retired || record->device == nullptr) return refusesTargetMemo(7);
        }
        views = memo.views;
        targetRecords = memo.targetRecords;
        owners.clear();
        owners.reserve(targetRecords.size());
        for (const auto& record : targetRecords) owners.push_back(record->device);
        if (state.depth) {
            depthRecord = memo.depthRecord;
            depthRecord->MarkDrawn();
            views.push_back(memo.depthView);
        } else {
            depthRecord.reset();
        }
        return true;
    }

    void rememberRecordTargets(const Graphics::Recorder& recorder, const Graphics::State& state, std::span<const VkImageView> views, const std::vector<std::shared_ptr<Images::Surface>>& targetRecords, const std::shared_ptr<Images::DepthRecord>& depthRecord) {
        auto* table = Resolve::Surfaces();
        if (table == nullptr || !recorder.RenderPassOpen() || views.size() != targetRecords.size() + (state.depth ? 1u : 0u)) return;
        if (targetRecords.empty() && depthRecord == nullptr) return;
        auto& memo = recordTargetMemo;
        memo.valid = true;
        memo.recorder = recorder.Id();
        memo.generation = recorder.RenderPassGeneration();
        memo.surfaceRetirements = table->Retirements();
        memo.depthGeneration = Images::DepthRecordsOn() ? Images::Depths().Generation() : std::uint64_t{0};
        memo.colors.assign(state.colors.begin(), state.colors.end());
        memo.targetRecords = targetRecords;
        memo.views.assign(views.begin(), views.begin() + static_cast<std::ptrdiff_t>(targetRecords.size()));
        memo.depth = state.depth;
        memo.depthWrite = state.depthWrite;
        memo.stencilTest = state.stencilTest;
        memo.stencilWritten = state.depth ? writesStencil(state) : false;
        memo.depthRecord = depthRecord;
        memo.depthView = state.depth ? views.back() : VK_NULL_HANDLE;
        if (!targetDetailOn() && targetTraceList().empty() && frameCapture().ops == 0u && !dumpsRecords() && !MetadataWatch::Active() && !tracesFlips()) {
            const auto fp = crossPassTargetFingerprint(state);
            const auto frame = ResidencyService::Get().Frame();
            bool hasMeta = false;
            for (const auto& color : state.colors) {
                if (color.dccAddress != 0u || (color.cmaskAddress != 0u && color.cmaskFastClear)) {
                    hasMeta = true;
                    break;
                }
            }
            CrossPassTargetMemo* slot = nullptr;
            for (auto& entry : crossPassTargets) {
                if (entry.valid && entry.fingerprint == fp && entry.colors.size() == state.colors.size() && entry.depth.has_value() == state.depth.has_value() && std::equal(state.colors.begin(), state.colors.end(), entry.colors.begin()) && (!state.depth || *state.depth == *entry.depth)) {
                    slot = &entry;
                    break;
                }
            }
            if (slot == nullptr) slot = &crossPassTargets[crossPassTargetNext++ & (crossPassTargets.size() - 1u)];
            slot->valid = true;
            slot->hasMetadata = hasMeta;
            slot->fingerprint = fp;
            slot->surfaceRetirements = memo.surfaceRetirements;
            slot->depthGeneration = memo.depthGeneration;
            slot->frame = frame;
            slot->colors.assign(state.colors.begin(), state.colors.end());
            slot->targetRecords = targetRecords;
            slot->views.assign(views.begin(), views.begin() + static_cast<std::ptrdiff_t>(targetRecords.size()));
            slot->depth = state.depth;
            slot->depthRecord = depthRecord;
            slot->depthView = state.depth ? views.back() : VK_NULL_HANDLE;
        }
    }

    bool crossPassTargetsFromCache(const Context& context, Graphics::Recorder& recorder, const Graphics::State& state, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Images::Surface>>& targetRecords, std::shared_ptr<Images::DepthRecord>& depthRecord) {
        if (!recordsTargets() || !memoizesTargets() || targetDetailOn() || !targetTraceList().empty() || frameCapture().ops != 0u || dumpsRecords() || MetadataWatch::Active() || tracesFlips()) return false;
        auto* table = Resolve::Surfaces();
        if (table == nullptr) return false;
        const auto fp = crossPassTargetFingerprint(state);
        for (auto& entry : crossPassTargets) {
            if (!entry.valid) continue;
            if (entry.depthRecord != nullptr && entry.depthRecord->Retired()) {
                entry = {};
                continue;
            }
            bool anyRetired = false;
            for (const auto& record : entry.targetRecords) {
                if (record == nullptr || record->retired || !record->seeded) {
                    anyRetired = true;
                    break;
                }
            }
            if (anyRetired) {
                entry = {};
                continue;
            }
            if (entry.fingerprint != fp || entry.colors.size() != state.colors.size() || entry.depth.has_value() != state.depth.has_value()) continue;
            if (!std::equal(state.colors.begin(), state.colors.end(), entry.colors.begin())) continue;
            if (state.depth && (!(*state.depth == *entry.depth) || entry.depthRecord == nullptr || !Images::DepthRecordsOn())) continue;
            if (entry.hasMetadata && Images::MetadataClearsOn()) {
                if (metadataClears == nullptr) metadataClears = std::make_unique<Images::MetadataClears>(context);
                for (const auto& color : state.colors) metadataClears->NoteTarget(color);
            }
            const auto frame = ResidencyService::Get().Frame();
            for (std::size_t idx = 0; idx < entry.targetRecords.size(); ++idx) {
                auto record = entry.targetRecords[idx];
                if (record == nullptr || record->retired || record->device == nullptr) {
                    entry = {};
                    return false;
                }
                if (entry.frame != frame) table->Touch(*record);
                if (!record->gpuNewer && !record->mirrorStale && refreshesRecords() && table->RefreshIfChanged(record)) {
                    totals.recordsRefreshed++;
                    drainSurfaces(context, recorder);
                }
                const auto genBefore = record->generation;
                if (metadataClears != nullptr && metadataClears->AnyPending()) applyMetadataClear(context, record, recordingProgram);
                if (record->retired || record->generation != genBefore || !entry.valid) {
                    entry = {};
                    return false;
                }
            }
            entry.frame = frame;
            views = entry.views;
            targetRecords = entry.targetRecords;
            owners.clear();
            owners.reserve(targetRecords.size());
            for (const auto& r : targetRecords) owners.push_back(r->device);
            if (!targetRecords.empty()) totals.recordTargetDraws++;
            if (state.depth) {
                depthRecord = entry.depthRecord;
                prepareDepth(context, recorder, depthRecord, *state.depth, recordingProgram);
                maybeDumpDepth(context, recorder, depthRecord, Downgrades::ProgramHash(recordingProgram));
                depthRecord->MarkDrawn();
                views.push_back(entry.depthView);
                recorder.Keep(depthRecord);
                totals.depthRecordDraws++;
            } else {
                depthRecord.reset();
            }
            return true;
        }
        return false;
    }

    std::mutex mutex;
    std::atomic<std::uint64_t> drawPrebuildNanoseconds{0};
    std::atomic<std::uint64_t> drawPipelinesParked{0};
    struct LargeKnown {
        std::uint64_t bytes = 0;
        std::uint64_t mapped = 0;
        std::uint64_t removals = 0;
    };
    std::unordered_map<std::uint64_t, LargeKnown> largeKnown;
    struct CopiedKnownEntry {
        std::uint64_t serial = 0;
        std::uint64_t sharedStamp = 0;
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t deviceAddress = 0;
        std::uint64_t digestLo = 0;
        std::uint64_t digestHi = 0;
        bool hasDigest = false;
    };
    std::array<CopiedKnownEntry, 8192> copiedKnownCache{};
    struct TapCopyDigest {
        std::uint64_t device = 0;
        std::uint64_t length = 0;
        std::pair<std::uint64_t, std::uint64_t> digest{};
    };
    std::array<TapCopyDigest, 64> tapCopyDigests{};
    struct ReadableRangeEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t allocGen = 0;
        std::uint64_t forgetSerial = 0;
    };
    std::array<ReadableRangeEntry, 4096> readableRangeCache{};
    struct MappedKnownEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t removals = 0;
        std::uint64_t mapped = 0;
        bool gpuWritten = false;
    };
    struct OwnedKnownEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t removals = 0;
        std::uint64_t frame = 0;
        std::uint64_t mapped = 0;
        std::uint64_t gpuWrittenEpoch = 0;
    };
    void consumeDirtyReads(std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges, std::uint64_t submission = 0u) {
        static const bool rehashEveryDraw = std::getenv("APS5_RECODE_REHASH_EVERY_DRAW") != nullptr;
        const bool canCache = !rehashEveryDraw;
        const auto& pages = MemoryCore::Get().Pages();
        const auto epoch = canCache ? MemoryCore::Get().ConsumeEpoch() : 0u;
        if (canCache) {
            std::size_t kept = 0;
            for (const auto& range : ranges) {
                if (range.second == 0u) continue;
                const auto& entry = cleanConsumeCache[static_cast<std::size_t>(((range.first * 11400714819323198485ull) ^ (range.second * 14029467366897019727ull)) >> 51u) & (cleanConsumeCache.size() - 1u)];
                if (((entry.epoch != 0u && entry.epoch == epoch) || (submission != 0u && entry.submission == submission)) && entry.address == range.first && entry.size == range.second && pages.NoFaultsIn(range.first, range.second, 32768u)) continue;
                ranges[kept++] = range;
            }
            ranges.resize(kept);
            if (ranges.empty()) return;
        }
        if (!rehashEveryDraw) {
            std::size_t kept = 0;
            for (const auto& range : ranges) {
                if (pages.NoDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&range, 1u), 32768u)) {
                    if (canCache && MemoryCore::Get().ConsumeEpoch() == epoch) {
                        cleanConsumeCache[static_cast<std::size_t>(((range.first * 11400714819323198485ull) ^ (range.second * 14029467366897019727ull)) >> 51u) & (cleanConsumeCache.size() - 1u)] = {range.first, range.second, epoch, submission};
                    }
                    continue;
                }
                ranges[kept++] = range;
            }
            ranges.resize(kept);
            if (ranges.empty()) return;
        }
        const auto consumed = RouteMemory::ConsumeIn(ranges, true);
        if (canCache && ((consumed == 0u && MemoryCore::Get().ConsumeEpoch() == epoch) || (consumed != 0u && submission != 0u))) {
            const auto storedEpoch = consumed == 0u ? epoch : 0u;
            for (const auto& range : ranges) {
                if (range.second == 0u || !pages.NoFaultsIn(range.first, range.second, 32768u)) continue;
                cleanConsumeCache[static_cast<std::size_t>(((range.first * 11400714819323198485ull) ^ (range.second * 14029467366897019727ull)) >> 51u) & (cleanConsumeCache.size() - 1u)] = {range.first, range.second, storedEpoch, submission};
            }
        }
    }

    struct CleanConsumeEntry {
        std::uint64_t address = 0;
        std::uint64_t size = 0;
        std::uint64_t epoch = 0;
        std::uint64_t submission = 0;
    };
    struct StoresThroughAddrEntry {
        const ShaderRecompiler::RecompileResult* result = nullptr;
        bool stores = false;
    };
    struct UnattributedBdaStoreEntry {
        const ShaderRecompiler::RecompileResult* result = nullptr;
        const ShaderRecompiler::CompiledVariant* variant = nullptr;
        bool unattributedStore = false;
    };
    bool shaderStoresThroughAddresses(const ShaderRecompiler::RecompileResult* result) {
        if (result == nullptr) return false;
        auto& entry = storesThroughAddrCache[(reinterpret_cast<std::uintptr_t>(result) >> 4u) & (storesThroughAddrCache.size() - 1u)];
        if (entry.result == result) return entry.stores;
        const bool stores = Graphics::ShaderStoresThroughAddresses(result->spirv);
        entry = {result, stores};
        return stores;
    }
    bool shaderHasUnattributedBdaStore(const Resolve::ResolvedStage& stage) {
        const auto* result = stage.program.result.get();
        if (result == nullptr) return false;
        const auto* variant = stage.program.variant.get();
        bool unattributed = false;
        auto& entry = unattributedBdaStoreCache[((reinterpret_cast<std::uintptr_t>(result) ^ reinterpret_cast<std::uintptr_t>(variant)) >> 4u) & (unattributedBdaStoreCache.size() - 1u)];
        if (entry.result == result && entry.variant == variant) {
            unattributed = entry.unattributedStore;
        } else {
            const std::uint32_t kbDword = variant != nullptr ? variant->info.bindings.KnownBufferDword() : 0u;
            const std::uint32_t kbCount = variant != nullptr ? variant->info.bindings.knownBufferCount : 0u;
            unattributed = Graphics::ShaderAnalyzeKnownBuffers(result->spirv, kbDword, kbCount).unattributedStore;
            entry = {result, variant, unattributed};
        }
        if (unattributed) return true;
        for (const auto& kb : stage.knownBuffers) {
            if (kb.written && kb.address != 0u && kb.bytes == 0u) return true;
        }
        return false;
    }
    void processDecodeReads(std::span<const std::pair<std::uint64_t, std::uint64_t>> decodeReads, std::uint64_t submission, bool splitTimers) {
        auto& core = MemoryCore::Get();
        const auto& pages = core.Pages();
        auto hMark = splitTimers ? TickClock::now() : TickClock::time_point{};
        if (servesFaultPages()) {
            if (const auto unmapped = ResidencyService::Get().UnmappedPagesIn(decodeReads); !unmapped.empty()) {
                RouteMemory::ServeFaultPages(unmapped);
            }
        }
        if (splitTimers) {
            totals.hotSplit[0] += elapsed(hMark);
            hMark = TickClock::now();
        }
        static const bool quietFirst = std::getenv("APS5_RECODE_NO_QUIET_READS") == nullptr;
        pages.DirtyRangesIn(decodeReads, quietFirst, dirtyDecodeReadsScratch, totals.quietDecodeReads, totals.lockedDecodeReads);
        if (splitTimers) totals.hotSplit[1] += elapsed(hMark);
        if (!dirtyDecodeReadsScratch.empty()) {
            if (splitTimers) hMark = TickClock::now();
            consumeDirtyReads(dirtyDecodeReadsScratch, submission);
            if (splitTimers) totals.hotSplit[2] += elapsed(hMark);
        }
    }
    std::array<StoresThroughAddrEntry, 256> storesThroughAddrCache{};
    std::array<UnattributedBdaStoreEntry, 256> unattributedBdaStoreCache{};
    std::array<CleanConsumeEntry, 8192> cleanConsumeCache{};
    std::unordered_map<std::uint64_t, LineageMap> lineageMaps;
    std::vector<VkBufferCopy> deltaRunsScratch;
    std::vector<std::uint32_t> deltaWordsScratch;
    std::uint64_t keptMirrorTableRecorder = 0;
    std::uint64_t keptMirrorTableSerial = 0;
    std::shared_ptr<void> keptMirrorTable;
    std::uint64_t keptTableMapRecorder = 0;
    std::uint64_t keptTableMapSerial = 0;
    const Tables::Mirror* keptTableMap = nullptr;
    std::array<std::pair<std::uint64_t, std::uint32_t>, 512> knownNullNotedCache{};
    std::array<MappedKnownEntry, 8192> mappedKnownCache{};
    std::array<OwnedKnownEntry, 8192> ownedKnownCache{};
    std::array<MappedKnownEntry, 4096> mirrorSpanCache{};
    std::array<StaticSetEntry, 1024> staticSetCache{};
    PFN_vkAllocateDescriptorSets allocateDescriptorSetsFn = nullptr;
    std::uint64_t cachedSetSerial = 0;
    std::unordered_map<VkDescriptorSetLayout, std::vector<VkDescriptorSet>> cachedSets;
    PFN_vkUpdateDescriptorSets updateDescriptorSetsFn = nullptr;
    PFN_vkCmdPushConstants cmdPushConstantsFn = nullptr;
    PFN_vkCmdCopyBuffer cmdCopyBufferFn = nullptr;
    std::vector<VkDescriptorBufferInfo> writeSetInfos;
    std::vector<VkWriteDescriptorSet> writeSetWrites;
    std::vector<std::byte> writeSetBytes;
    [[nodiscard]] const std::shared_ptr<const Tables::Mirror>& stageTableMap(std::size_t index, const Resolve::ResolvedStage& stage) const {
        return hasStageOverrides && index < stageOverridesScratch.size() && stageOverridesScratch[index].tableMap != nullptr ? stageOverridesScratch[index].tableMap : stage.tableMap;
    }

    [[nodiscard]] const decltype(Resolve::StageProgram::words)& stageWords(std::size_t index, const Resolve::ResolvedStage& stage) const {
        return hasStageOverrides && index < stageOverridesScratch.size() && stageOverridesScratch[index].hasWords ? stageOverridesScratch[index].words : stage.program.words;
    }

    std::vector<StageOverride> stageOverridesScratch;
    bool hasStageOverrides = false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> readerRangesScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> dirtyDecodeReadsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> passReadsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> passWritesScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> drawTargetsScratch;
    std::vector<Graphics::PassAttachment> attachmentsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> writtenRangesScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> writerRangesScratch;

    struct ShadowGhost {
        std::uint64_t begin = 0;
        std::uint64_t bytes = 0;
        std::uint64_t frame = 0;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> live;
    };
    std::vector<ShadowGhost> shadowGhosts;
    std::uint64_t shadowFrame = 0;
    std::size_t shadowPeak = 0;
    std::uint64_t shadowPeakBytes = 0;

    static bool shadowsGhosts() {
        static const bool enabled = std::getenv("APS5_RECODE_GHOST_SHADOW") != nullptr;
        return enabled;
    }

    static void subtractRange(std::vector<std::pair<std::uint64_t, std::uint64_t>>& live, std::uint64_t begin, std::uint64_t end) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> kept;
        kept.reserve(live.size() + 1u);
        for (const auto& [liveBegin, liveEnd] : live) {
            if (liveEnd <= begin || liveBegin >= end) {
                kept.emplace_back(liveBegin, liveEnd);
                continue;
            }
            if (liveBegin < begin) kept.emplace_back(liveBegin, begin);
            if (liveEnd > end) kept.emplace_back(end, liveEnd);
        }
        live = std::move(kept);
    }

    static std::uint64_t liveBytesOf(const ShadowGhost& ghost) {
        std::uint64_t bytes = 0;
        for (const auto& [begin, end] : ghost.live) bytes += end - begin;
        return bytes;
    }

    void flushShadow(std::size_t index, std::size_t kind) {
        totals.shadowFlushes[kind]++;
        totals.shadowFlushRecordBytes[kind] += shadowGhosts[index].bytes;
        totals.shadowFlushLiveBytes[kind] += liveBytesOf(shadowGhosts[index]);
        shadowGhosts[index] = std::move(shadowGhosts.back());
        shadowGhosts.pop_back();
    }

    void ageShadows() {
        const auto frame = ResidencyService::Get().Frame();
        if (frame == shadowFrame) return;
        shadowFrame = frame;
        for (std::size_t index = 0; index < shadowGhosts.size();) {
            if (shadowGhosts[index].frame + 2u < frame) {
                flushShadow(index, 2u);
                continue;
            }
            ++index;
        }
    }

    void clobberShadows(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
        if (!shadowsGhosts() || shadowGhosts.empty()) return;
        ageShadows();
        for (std::size_t index = 0; index < shadowGhosts.size();) {
            auto& ghost = shadowGhosts[index];
            for (const auto& [address, size] : ranges) {
                if (address < ghost.begin + ghost.bytes && ghost.begin < address + size) subtractRange(ghost.live, address, address + size);
            }
            if (ghost.live.empty()) {
                totals.shadowsClobbered++;
                totals.shadowClobberedBytes += ghost.bytes;
                shadowGhosts[index] = std::move(shadowGhosts.back());
                shadowGhosts.pop_back();
                continue;
            }
            ++index;
        }
    }

    void triggerShadows(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, std::size_t kind) {
        if (!shadowsGhosts() || shadowGhosts.empty()) return;
        ageShadows();
        for (std::size_t index = 0; index < shadowGhosts.size();) {
            bool hit = false;
            for (const auto& [liveBegin, liveEnd] : shadowGhosts[index].live) {
                for (const auto& [address, size] : ranges) {
                    if (address < liveEnd && liveBegin < address + size) {
                        hit = true;
                        break;
                    }
                }
                if (hit) break;
            }
            if (hit) {
                flushShadow(index, kind);
                continue;
            }
            ++index;
        }
    }

    void makeShadow(const Images::Surface& record, std::span<const std::pair<std::uint64_t, std::uint64_t>> writers) {
        ShadowGhost ghost{record.key.address, record.key.bytes, ResidencyService::Get().Frame(), {{record.key.address, record.key.address + record.key.bytes}}};
        for (const auto& [address, size] : writers) subtractRange(ghost.live, address, address + size);
        const auto live = liveBytesOf(ghost);
        totals.shadowsMade++;
        totals.shadowRecordBytes += ghost.bytes;
        totals.shadowOverlapBytes += ghost.bytes - live;
        if (ghost.live.empty()) {
            totals.shadowsWhole++;
            return;
        }
        shadowGhosts.push_back(std::move(ghost));
        shadowPeak = std::max(shadowPeak, shadowGhosts.size());
        std::uint64_t held = 0;
        for (const auto& each : shadowGhosts) held += each.bytes;
        shadowPeakBytes = std::max(shadowPeakBytes, held);
    }

    std::vector<std::shared_ptr<Images::DepthRecord>> depthsInAttachmentLayout;

    void noteDepthInAttachmentLayout(const std::shared_ptr<Images::DepthRecord>& record) {
        if (record == nullptr || !Images::DepthOptimalLayoutEnabled()) return;
        if (std::ranges::find(depthsInAttachmentLayout, record) == depthsInAttachmentLayout.end()) {
            depthsInAttachmentLayout.push_back(record);
        }
    }

    void transitionDepthsForSamplingCommands(VkCommandBuffer commands, const Images::DepthRecord* keepWritable = nullptr) {
        if (!Images::DepthOptimalLayoutEnabled() || depthsInAttachmentLayout.empty()) return;
        std::size_t kept = 0;
        for (std::size_t index = 0; index < depthsInAttachmentLayout.size(); ++index) {
            auto& record = depthsInAttachmentLayout[index];
            if (record == nullptr || record->Retired()) continue;
            if (record.get() == keepWritable) {
                if (kept != index) depthsInAttachmentLayout[kept] = std::move(record);
                ++kept;
                continue;
            }
            if (record->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED && record->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                record->EnsureLayout(commands, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            }
        }
        depthsInAttachmentLayout.resize(kept);
    }

    void transitionDepthsForSampling(Graphics::Recorder& recorder, const Images::DepthRecord* keepWritable = nullptr) {
        if (!Images::DepthOptimalLayoutEnabled() || depthsInAttachmentLayout.empty()) return;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        std::size_t kept = 0;
        for (std::size_t index = 0; index < depthsInAttachmentLayout.size(); ++index) {
            auto& record = depthsInAttachmentLayout[index];
            if (record == nullptr || record->Retired()) continue;
            if (record.get() == keepWritable) {
                if (kept != index) depthsInAttachmentLayout[kept] = std::move(record);
                ++kept;
                continue;
            }
            if (record->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED && record->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                if (commands == VK_NULL_HANDLE) commands = recorder.Commands();
                record->EnsureLayout(commands, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            }
        }
        depthsInAttachmentLayout.resize(kept);
    }

    std::vector<std::shared_ptr<Images::Surface>> colorsInAttachmentLayout;
    std::unordered_set<std::uint64_t> storageSurfaceAddresses;

    void noteColorInAttachmentLayout(const std::shared_ptr<Images::Surface>& record) {
        if (record == nullptr || !Images::ColorOptimalLayoutEnabled()) return;
        if (std::ranges::find(colorsInAttachmentLayout, record) == colorsInAttachmentLayout.end()) {
            colorsInAttachmentLayout.push_back(record);
        }
    }

    void transitionColorsForSamplingCommands(const Context& context, VkCommandBuffer commands, std::span<const std::shared_ptr<Images::Surface>> keepAttached = {}) {
        if (!Images::ColorOptimalLayoutEnabled() || colorsInAttachmentLayout.empty()) return;
        std::vector<VkImageMemoryBarrier> barriers;
        barriers.reserve(colorsInAttachmentLayout.size());
        VkPipelineStageFlags srcStages = 0u;
        std::size_t kept = 0;
        for (std::size_t index = 0; index < colorsInAttachmentLayout.size(); ++index) {
            auto& record = colorsInAttachmentLayout[index];
            if (record == nullptr || record->retired || record->device == nullptr) continue;
            auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
            if (vulkan == nullptr || !vulkan->OptimalLayout()) continue;
            bool isTarget = false;
            for (const auto& target : keepAttached) {
                if (target.get() == record.get()) {
                    isTarget = true;
                    break;
                }
            }
            if (isTarget) {
                if (kept != index) colorsInAttachmentLayout[kept] = std::move(record);
                ++kept;
                continue;
            }
            const VkImageLayout from = vulkan->CurrentLayout();
            if (from == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) continue;
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            if (from == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                srcStages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            } else if (from == VK_IMAGE_LAYOUT_UNDEFINED) {
                const bool reused = vulkan->TakeRecycled() || vulkan->Initialized();
                barrier.srcAccessMask = reused ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT) : 0u;
                srcStages |= reused ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            } else {
                barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                srcStages |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            }
            barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            barrier.oldLayout = from;
            barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = vulkan->Image();
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
            barriers.push_back(barrier);
            vulkan->SetLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        colorsInAttachmentLayout.resize(kept);
        if (!barriers.empty()) {
            context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, srcStages != 0u ? srcStages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, static_cast<std::uint32_t>(barriers.size()), barriers.data());
        }
    }

    void transitionColorsForSampling(const Context& context, Graphics::Recorder& recorder) {
        if (!Images::ColorOptimalLayoutEnabled() || colorsInAttachmentLayout.empty()) return;
        bool anyTransition = false;
        for (const auto& record : colorsInAttachmentLayout) {
            if (record == nullptr || record->retired || record->device == nullptr) continue;
            auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
            if (vulkan != nullptr && vulkan->OptimalLayout() && vulkan->CurrentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                anyTransition = true;
                break;
            }
        }
        if (!anyTransition) {
            colorsInAttachmentLayout.clear();
            return;
        }
        transitionColorsForSamplingCommands(context, recorder.Commands());
    }

    void promoteSurfaceToStorage(const Context& context, const std::shared_ptr<Images::Surface>& record, std::uint32_t cause = 0u) {
        if (record == nullptr || record->device == nullptr) return;
        auto* oldVulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (oldVulkan == nullptr || (oldVulkan->SupportsStorage() && oldVulkan->AllowsAllFormats())) return;
        if (storageSurfaceAddresses.size() >= 65536u) storageSurfaceAddresses.clear();
        storageSurfaceAddresses.insert(record->key.address);
        auto replacement = std::make_shared<Images::VulkanSurface>(oldVulkan->DeviceContext(), oldVulkan->Resource(), oldVulkan->Geometry(), oldVulkan->Format(), true);
        if (context.recorder != nullptr) {
            const auto commands = context.recorder->Commands();
            if (oldVulkan->PendingClear()) oldVulkan->FlushPendingClear(commands);
            if (oldVulkan->Initialized() && oldVulkan->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED) {
                const auto levels = static_cast<std::uint32_t>(std::max<std::size_t>(oldVulkan->Geometry().mips.size(), 1u));
                const auto layers = oldVulkan->Volume() ? 1u : std::max(oldVulkan->Geometry().imageLayers, 1u);
                Images::CopySurfaceContent(context, commands, *oldVulkan, *replacement, levels, layers, 0u);
                if (oldVulkan->OptimalLayout()) oldVulkan->EnsureLayout(commands, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                replacement->EnsureLayout(commands, VK_IMAGE_LAYOUT_GENERAL);
            } else {
                replacement->EnsureGeneral(commands);
            }
            context.recorder->Keep(record->device);
        }
        record->device = std::move(replacement);
        Images::RaiseGeneration(*record);
        std::erase_if(colorsInAttachmentLayout, [&](const std::shared_ptr<Images::Surface>& held) { return held.get() == record.get(); });
        recordTargetMemo = {};
        crossPassTargets = {};
        sampledMemos.clear();
        sampledFastPtrs.fill(nullptr);
        storageMemos.clear();
        storageFastPtrs.fill(nullptr);
        const auto invalidateTablePos = [&](TableImages& held, std::size_t position) {
            if (position < held.records.size() && held.records[position].get() == record.get()) {
                held.records[position].reset();
                if (position < held.slots.size()) held.slots[position] = 0u;
                if (position < held.owners.size()) held.owners[position].reset();
                const auto block = position / TableImages::OwnerBlockSize;
                if (block < held.ownerBlocks.size()) held.ownerBlocks[block].reset();
                if (position < held.indexedRecords.size()) held.indexedRecords[position] = nullptr;
                if (!held.retiredScanAll) held.retiredPositions.push_back(position);
                if (held.bound != nullptr) {
                    retireMapId(held.bound->id);
                    held.bound.reset();
                }
            }
        };
        if (const auto rt = recordTables.find(record.get()); rt != recordTables.end()) {
            for (const auto& [lineage, position] : rt->second) {
                if (const auto held = tableImages.find(lineage); held != tableImages.end()) invalidateTablePos(held->second, position);
            }
            recordTables.erase(rt);
        } else {
            for (auto& [lineage, held] : tableImages) {
                for (std::size_t pos = 0; pos < held.records.size(); ++pos) invalidateTablePos(held, pos);
            }
        }
        totals.surfacesPromoted++;
        if (cause < totals.surfacesPromotedBy.size()) totals.surfacesPromotedBy[cause]++;
    }

public:
    void PrepareDisplayRecord(const Context& context, const std::shared_ptr<void>& owner, bool needsR32UintView, VkImage& imageOut, VkImageLayout& layoutOut) {
        std::lock_guard lock(mutex);
        auto record = std::static_pointer_cast<Images::Surface>(owner);
        if (record == nullptr || record->device == nullptr) return;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan == nullptr) return;
        if (vulkan->PendingClear() && context.recorder != nullptr) vulkan->FlushPendingClear(context.recorder->Commands());
        if (vulkan->CurrentLayout() == VK_IMAGE_LAYOUT_UNDEFINED && context.recorder != nullptr) vulkan->EnsureLayout(context.recorder->Commands(), vulkan->DefaultLayout());
        if (needsR32UintView && !vulkan->AllowsFormat(VK_FORMAT_R32_UINT)) {
            promoteSurfaceToStorage(context, record, 5u);
            vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
            if (vulkan == nullptr) return;
        }
        imageOut = vulkan->Image();
        layoutOut = vulkan->CurrentLayout();
    }

private:

    struct PendingGhost {
        std::shared_ptr<Images::Surface> record;
        std::uint64_t begin = 0;
        std::uint64_t bytes = 0;
        std::uint64_t stamp = 0;
        std::uint64_t frame = 0;
        bool writesBackAnyway = false;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> live;
    };
    static constexpr std::size_t PendingGhostMaxEntries = 48;
    static constexpr std::uint64_t PendingGhostMaxBytes = std::uint64_t{384} << 20u;
    std::vector<PendingGhost> pendingGhosts;
    std::uint64_t pendingGhostBytes = 0;
    std::uint64_t pendingGhostFrame = 0;
    std::atomic<std::size_t> pendingGhostCount{0};

    static bool pendingGhostsEnabled() {
        static const bool enabled = [] {
            const char* value = std::getenv("APS5_RECODE_PENDING_GHOSTS");
            return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
        }();
        return enabled;
    }

    bool pendingGhostsOverlap(std::span<const std::pair<std::uint64_t, std::uint64_t>> a, std::span<const std::pair<std::uint64_t, std::uint64_t>> b = {}) const {
        if (pendingGhosts.empty()) return false;
        const auto hits = [&](std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
            for (const auto& [address, size] : ranges) {
                if (size == 0u) continue;
                const auto end = address + size;
                for (const auto& ghost : pendingGhosts) {
                    if (address < ghost.begin + ghost.bytes && ghost.begin < end) return true;
                }
            }
            return false;
        };
        return hits(a) || hits(b);
    }

    PendingGhost takePendingGhostAt(std::size_t index) {
        PendingGhost taken = std::move(pendingGhosts[index]);
        pendingGhostBytes -= taken.bytes;
        if (index + 1u < pendingGhosts.size()) pendingGhosts[index] = std::move(pendingGhosts.back());
        pendingGhosts.pop_back();
        pendingGhostCount.store(pendingGhosts.size(), std::memory_order_release);
        return taken;
    }

    void clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
        if (pendingGhosts.empty()) return;
        for (std::size_t index = 0; index < pendingGhosts.size();) {
            auto& ghost = pendingGhosts[index];
            for (const auto& [address, size] : ranges) {
                if (size != 0u && address < ghost.begin + ghost.bytes && ghost.begin < address + size) {
                    subtractRange(ghost.live, address, address + size);
                }
            }
            if (ghost.live.empty()) {
                totals.pendingGhostsDropped++;
                totals.pendingGhostsSavedBytes += ghost.bytes;
                static_cast<void>(takePendingGhostAt(index));
                continue;
            }
            ++index;
        }
    }

    void clobberPendingGhostsBounded(const Context& context, Graphics::Recorder& recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
        if (pendingGhosts.empty()) return;
        for (std::size_t index = 0; index < pendingGhosts.size();) {
            auto& ghost = pendingGhosts[index];
            const auto maxBound = std::max(ghost.bytes * 2u, ghost.bytes + 65536u);
            bool needsFlush = false;
            for (const auto& [address, size] : ranges) {
                if (size == 0u || address >= ghost.begin + ghost.bytes || ghost.begin >= address + size) continue;
                if (size > maxBound) {
                    needsFlush = true;
                    break;
                }
            }
            if (needsFlush) {
                flushPendingGhostAt(context, recorder, index, 2u);
                continue;
            }
            for (const auto& [address, size] : ranges) {
                if (size != 0u && address < ghost.begin + ghost.bytes && ghost.begin < address + size) {
                    subtractRange(ghost.live, address, address + size);
                }
            }
            if (ghost.live.empty()) {
                totals.pendingGhostsDropped++;
                totals.pendingGhostsSavedBytes += ghost.bytes;
                static_cast<void>(takePendingGhostAt(index));
                continue;
            }
            ++index;
        }
    }

    bool flushPendingGhostAt(const Context& context, Graphics::Recorder& recorder, std::size_t index, std::uint32_t cause = 6u) {
        if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Fallback);
        PendingGhost ghost = takePendingGhostAt(index);
        if (ghost.record == nullptr || ghost.live.empty()) return false;
        if (Events::Shared().ChangedSince(ghost.begin, ghost.bytes, ghost.stamp)) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> changed;
            if (!Events::Shared().ChangedRangesSince(ghost.begin, ghost.bytes, ghost.stamp, 0u, changed)) {
                totals.pendingGhostsDropped++;
                totals.pendingGhostsSavedBytes += ghost.bytes;
                return false;
            }
            for (const auto& [cBegin, cEnd] : changed) subtractRange(ghost.live, cBegin, cEnd);
            if (ghost.live.empty()) {
                totals.pendingGhostsDropped++;
                totals.pendingGhostsSavedBytes += ghost.bytes;
                return false;
            }
        }
        if (auto* table = Resolve::Surfaces(); table != nullptr) {
            for (const auto& other : table->Overlapping(ghost.begin, ghost.bytes)) {
                if (other == nullptr || other->retired || !other->gpuNewer || other->stamp <= ghost.stamp) continue;
                subtractRange(ghost.live, other->key.address, other->key.address + other->key.bytes);
            }
            if (ghost.live.empty()) {
                totals.pendingGhostsDropped++;
                totals.pendingGhostsSavedBytes += ghost.bytes;
                return false;
            }
        }
        if (Images::DepthRecordsOn()) {
            std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{ghost.begin, ghost.bytes}}};
            for (const auto& depth : Images::Depths().OverlappingIn(span)) {
                if (depth == nullptr || depth->Retired() || !depth->Initialized() || !depth->Drawn()) continue;
                if (depth->PlaneBytes() != 0u) subtractRange(ghost.live, depth->Key().address, depth->Key().address + depth->PlaneBytes());
                if (depth->Key().stencilAddress != 0u && depth->StencilBytes() != 0u) subtractRange(ghost.live, depth->Key().stencilAddress, depth->Key().stencilAddress + depth->StencilBytes());
            }
            if (ghost.live.empty()) {
                totals.pendingGhostsDropped++;
                totals.pendingGhostsSavedBytes += ghost.bytes;
                return false;
            }
        }
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        std::string reason;
        if (!surfaceDetiler->WriteBackRanges(recorder, ghost.record, ghost.live, reason)) {
            totals.writeBacksUnserved++;
            return false;
        }
        std::uint64_t liveBytes = 0;
        for (const auto& [liveBegin, liveEnd] : ghost.live) {
            const auto len = liveEnd - liveBegin;
            liveBytes += len;
            noteWrittenBack(recorder, liveBegin, len, ghost.writesBackAnyway, "ghost write-backs");
        }
        if (auto* table = Resolve::Surfaces(); table != nullptr) {
            for (const auto& [liveBegin, liveEnd] : ghost.live) {
                for (const auto& other : table->Overlapping(liveBegin, liveEnd - liveBegin)) {
                    if (other->retired || !other->gpuNewer || other->stamp <= ghost.stamp) continue;
                    table->MarkGpuWritten(*other);
                    totals.writeBackNewerRestamps++;
                }
            }
        }
        totals.pendingGhostsFlushed++;
        totals.pendingGhostsFlushedBytes += liveBytes;
        if (cause < totals.pendingGhostsFlushCount.size()) {
            totals.pendingGhostsFlushCount[cause]++;
            totals.pendingGhostsFlushBytes[cause] += liveBytes;
        }
        totals.writeBacks++;
        totals.writeBackBytes += liveBytes;
        return true;
    }

    void agePendingGhosts(const Context& context, Graphics::Recorder& recorder) {
        if (pendingGhosts.empty()) return;
        const auto frame = ResidencyService::Get().Frame();
        if (frame == pendingGhostFrame) return;
        pendingGhostFrame = frame;
        for (std::size_t index = 0; index < pendingGhosts.size();) {
            if (pendingGhosts[index].frame + 2u < frame) {
                static_cast<void>(flushPendingGhostAt(context, recorder, index, 5u));
                continue;
            }
            ++index;
        }
    }

    void flushPendingGhostsIn(const Context& context, Graphics::Recorder& recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, std::uint32_t cause = 6u) {
        if (pendingGhosts.empty()) return;
        if (!recorder.RenderPassOpen()) agePendingGhosts(context, recorder);
        for (std::size_t index = 0; index < pendingGhosts.size();) {
            bool hit = false;
            for (const auto& [liveBegin, liveEnd] : pendingGhosts[index].live) {
                for (const auto& [address, size] : ranges) {
                    if (size != 0u && address < liveEnd && liveBegin < address + size) {
                        hit = true;
                        break;
                    }
                }
                if (hit) break;
            }
            if (hit) {
                static_cast<void>(flushPendingGhostAt(context, recorder, index, cause));
                continue;
            }
            ++index;
        }
    }

    std::uint64_t flushAllPendingGhosts(const Context& context, Graphics::Recorder& recorder, std::uint32_t cause = 6u) {
        std::uint64_t flushed = 0;
        while (!pendingGhosts.empty()) {
            if (flushPendingGhostAt(context, recorder, 0u, cause)) ++flushed;
        }
        return flushed;
    }

    bool deferGhost(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, std::span<const std::pair<std::uint64_t, std::uint64_t>> clobberSpans) {
        if (context.recorder == nullptr || record == nullptr) return false;
        if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Fallback);
        Images::RaiseGeneration(*record);
        applyMetadataClear(context, record, recordingProgram);
        static const bool dropsChangedByLive = std::getenv("APS5_RECODE_DROP_CHANGED_BY_LIVE") != nullptr;
        const bool changed = record->gpuNewer && table.ChangedSinceWrite(*record);
        const bool writesBackAnyway = changed && !dropsChangedByLive && table.ChangedOnlyByLiveRecords(*record);
        if (writesBackAnyway) totals.writtenBackUnderLive++;
        if (changed && !writesBackAnyway) {
            totals.staleShapes++;
            record->handedToWrite = true;
            noteOverwrittenShape(record->key);
            table.Retire(record, "dropped stale at deferred hand-over");
            totals.shapesHandedOver++;
            return true;
        }
        if (!record->gpuNewer) {
            record->handedToWrite = true;
            noteOverwrittenShape(record->key);
            table.Retire(record, "retired clean at deferred hand-over");
            totals.shapesHandedOver++;
            return true;
        }
        writeBackOlderFirst(context, table, record);
        const auto writtenStamp = record->stamp;
        record->handedToWrite = true;
        noteOverwrittenShape(record->key);
        table.Retire(record, "deferred as ghost");
        totals.shapesHandedOver++;
        PendingGhost ghost;
        ghost.record = record;
        ghost.begin = record->key.address;
        ghost.bytes = record->key.bytes;
        ghost.stamp = writtenStamp;
        ghost.frame = ResidencyService::Get().Frame();
        ghost.writesBackAnyway = writesBackAnyway;
        ghost.live.emplace_back(ghost.begin, ghost.begin + ghost.bytes);
        for (const auto& [address, size] : clobberSpans) {
            if (size != 0u) subtractRange(ghost.live, address, address + size);
        }
        totals.pendingGhostsDeferred++;
        if (ghost.live.empty()) {
            totals.pendingGhostsDropped++;
            totals.pendingGhostsSavedBytes += ghost.bytes;
            return true;
        }
        while (!pendingGhosts.empty() && (pendingGhosts.size() >= PendingGhostMaxEntries || pendingGhostBytes + ghost.bytes > PendingGhostMaxBytes)) {
            static_cast<void>(flushPendingGhostAt(context, *context.recorder, 0u, 4u));
        }
        pendingGhostBytes += ghost.bytes;
        pendingGhosts.push_back(std::move(ghost));
        pendingGhostCount.store(pendingGhosts.size(), std::memory_order_release);
        return true;
    }

    bool handOverPartialAndDeferGhost(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, std::span<const std::pair<std::uint64_t, std::uint64_t>> overlapIntervals, std::string& reason) {
        if (context.recorder == nullptr || record == nullptr || overlapIntervals.empty()) return false;
        if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Fallback);
        Images::RaiseGeneration(*record);
        applyMetadataClear(context, record, recordingProgram);
        static const bool dropsChangedByLive = std::getenv("APS5_RECODE_DROP_CHANGED_BY_LIVE") != nullptr;
        const bool changed = record->gpuNewer && table.ChangedSinceWrite(*record);
        const bool writesBackAnyway = changed && !dropsChangedByLive && table.ChangedOnlyByLiveRecords(*record);
        if (writesBackAnyway) totals.writtenBackUnderLive++;
        if (changed && !writesBackAnyway) {
            totals.staleShapes++;
            record->handedToWrite = true;
            noteOverwrittenShape(record->key);
            table.Retire(record, "dropped stale at partial hand-over");
            totals.shapesHandedOver++;
            return true;
        }
        if (!record->gpuNewer) {
            record->handedToWrite = true;
            noteOverwrittenShape(record->key);
            table.Retire(record, "retired clean at partial hand-over");
            totals.shapesHandedOver++;
            return true;
        }
        writeBackOlderFirst(context, table, record);
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        if (!surfaceDetiler->WriteBackRanges(*context.recorder, record, overlapIntervals, reason)) {
            return false;
        }
        const auto writtenStamp = record->stamp;
        std::uint64_t writtenBytes = 0;
        for (const auto& [lo, hi] : overlapIntervals) {
            const auto len = hi - lo;
            writtenBytes += len;
            noteWrittenBack(*context.recorder, lo, len, writesBackAnyway, "partial writer hand-over");
            for (const auto& other : table.Overlapping(lo, len)) {
                if (other.get() == record.get() || other->retired || !other->gpuNewer || other->stamp <= writtenStamp) continue;
                table.MarkGpuWritten(*other);
                totals.writeBackNewerRestamps++;
            }
        }
        totals.writeBacks++;
        totals.writeBackBytes += writtenBytes;
        record->handedToWrite = true;
        noteOverwrittenShape(record->key);
        table.Retire(record, "partial hand-over deferred as ghost");
        totals.shapesHandedOver++;
        PendingGhost ghost;
        ghost.record = record;
        ghost.begin = record->key.address;
        ghost.bytes = record->key.bytes;
        ghost.stamp = writtenStamp;
        ghost.frame = ResidencyService::Get().Frame();
        ghost.writesBackAnyway = writesBackAnyway;
        ghost.live.emplace_back(ghost.begin, ghost.begin + ghost.bytes);
        for (const auto& [lo, hi] : overlapIntervals) subtractRange(ghost.live, lo, hi);
        totals.pendingGhostsDeferred++;
        if (ghost.live.empty()) {
            totals.pendingGhostsDropped++;
            totals.pendingGhostsSavedBytes += ghost.bytes;
            return true;
        }
        while (!pendingGhosts.empty() && (pendingGhosts.size() >= PendingGhostMaxEntries || pendingGhostBytes + ghost.bytes > PendingGhostMaxBytes)) {
            static_cast<void>(flushPendingGhostAt(context, *context.recorder, 0u, 4u));
        }
        pendingGhostBytes += ghost.bytes;
        pendingGhosts.push_back(std::move(ghost));
        pendingGhostCount.store(pendingGhosts.size(), std::memory_order_release);
        return true;
    }

public:
    void FlushPendingGhosts(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes) {
        if (bytes == 0u || pendingGhostCount.load(std::memory_order_acquire) == 0u) return;
        std::lock_guard lock(mutex);
        if (pendingGhosts.empty() || device != context.device) return;
        const std::pair<std::uint64_t, std::uint64_t> range{address, bytes};
        flushPendingGhostsIn(context, recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>>(&range, 1u), 6u);
    }

    void ClobberPendingGhosts(std::uint64_t address, std::uint64_t bytes) {
        if (bytes == 0u || pendingGhostCount.load(std::memory_order_acquire) == 0u) return;
        std::lock_guard lock(mutex);
        if (pendingGhosts.empty()) return;
        const std::pair<std::uint64_t, std::uint64_t> range{address, bytes};
        clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&range, 1u));
    }

private:
    std::vector<std::pair<std::uint64_t, std::uint64_t>> metadataWritesScratch;
    std::vector<Graphics::CompiledShader> shadersScratch;
    std::vector<VkBuffer> vertexBuffersScratch;
    std::vector<VkDeviceSize> vertexOffsetsScratch;
    std::vector<InputCopy> inputCopiesScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> streamAllowedScratch;
    std::vector<std::uint64_t> streamPointedScratch;
    struct StreamScan {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t stamp = 0;
        std::uint64_t generation = 0;
        std::uint64_t submission = 0;
    };
    std::array<StreamScan, 512> streamScans{};
    struct VertexInputAttrKey {
        std::uint32_t location = 0;
        std::uint32_t meta = 0;
        std::uint32_t word1High = 0;
        std::uint32_t word3 = 0;
        bool operator==(const VertexInputAttrKey&) const = default;
    };
    struct VertexInputCacheEntry {
        VkDevice device = VK_NULL_HANDLE;
        std::uint32_t count = 0;
        bool widened = false;
        std::array<VertexInputAttrKey, 16> keys{};
        std::array<std::uint8_t, 16> alignments{};
        Graphics::VertexInputLayout layout;
    };
    std::array<VertexInputCacheEntry, 512> vertexInputCache{};
    std::vector<InputRange> inputRangesScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> inputUnionsScratch;
    std::vector<DrawInput> unionInputsScratch;
    std::vector<InputSource> unionSourcesScratch;
    std::vector<VkImageView> viewsScratch;
    std::vector<std::shared_ptr<void>> ownersScratch;
    std::vector<std::shared_ptr<Graphics::StorageTexture>> residentsScratch;
    std::vector<std::shared_ptr<Images::Surface>> targetRecordsScratch;
    VkDescriptorSetLayout setLayoutFast(const Context& context, const Resolve::ResolvedDraw& draw, std::uint32_t set) {
        const auto key = layoutKeyFor(draw, set);
        std::size_t hash = key.size();
        for (const auto word : key) hash = hash * 1315423911u + word;
        auto& entry = layoutFastCache[hash & (layoutFastCache.size() - 1u)];
        if (entry.valid && entry.key == key) return entry.layout;
        const auto layout = setLayout(context, draw, set);
        entry.key = key;
        entry.layout = layout;
        entry.valid = true;
        return layout;
    }

    struct LayoutFastEntry {
        std::vector<std::uint32_t> key;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        bool valid = false;
    };
    std::shared_ptr<ComputePipeline> builtPipelineFast(const Resolve::ResolvedDraw& dispatch) {
        const auto key = pipelineKey(dispatch);
        std::size_t hash = key.size();
        for (const auto w : key) hash = hash * 1315423911u + w;
        auto& entry = computePipelineFastCache[hash & (computePipelineFastCache.size() - 1u)];
        if (entry.pipeline != nullptr && entry.key == key) return entry.pipeline;
        auto found = builtPipeline(key);
        if (found != nullptr) {
            entry.key = key;
            entry.pipeline = found;
        }
        return found;
    }

    struct ComputePipelineFastEntry {
        std::vector<std::uint64_t> key;
        std::shared_ptr<ComputePipeline> pipeline;
    };
    std::array<ComputePipelineFastEntry, 64> computePipelineFastCache{};
    std::array<LayoutFastEntry, 32> layoutFastCache{};
    struct PlannedOperation {
        bool active = false;
        bool replay = false;
        bool learn = false;
        bool verify = false;
        bool dispatch = false;
        RecordPlans::Miss miss = RecordPlans::Miss::None;
        RecordPlans::Key key;
        RecordPlans::Plan* plan = nullptr;
        RecordPlans::Generations generations{};
        const Resolve::ResolvedDraw* work = nullptr;
        std::uint32_t queue = 0;
        std::shared_ptr<void> pipeline;
        std::weak_ptr<void> drawPipeline;
        std::uint64_t pipelineHash = 0;
        std::uint64_t mainLayout = 0;
        std::uint64_t fragmentLayout = 0;
        std::uint64_t vertexHash = 0;
        std::shared_ptr<const void> vertexInput;
        std::array<std::uint8_t, 16> vertexAlignments{};
        std::uint8_t vertexAlignmentCount = 0;
        bool vertexAlignmentsValid = false;
        std::uint32_t vertexZeroNullMask = 0;
        std::uint64_t vertexFormatKey = 0;
        std::shared_ptr<const void> masked;
        bool tape = false;
        bool partial = false;
        bool tapping = false;
        bool predicted = false;
        RecordPlans::Miss tapeMiss = RecordPlans::Miss::None;
        std::vector<RecordPlans::LearnedRecord> records;
        std::uint32_t keeps = 0;
        std::uint32_t owners = 0;
        const RecordPlans::PassFacts* facts = nullptr;
        std::uint64_t factsValue = 0;
        std::uint64_t keyShape = 0;
        RecordPlans::PassInputs passInputs;
        RecordPlans::PassDecision pass;
        RecordPlans::IndirectRules indirect;
        bool listing = false;
        bool emitting = false;
        bool emitted = false;
        bool relearnList = false;
        std::uint64_t emitShape = 0;
        std::vector<std::pair<std::uint32_t, RecordPlans::KnownPath>> knownPaths;
    };
    static constexpr std::uint16_t BatchSet0 = 0;
    static constexpr std::uint16_t BatchHeap = 2;
    static constexpr std::uint16_t BatchWorkgroup = 3;
    static constexpr std::size_t BatchSlots = 4;
    static constexpr std::uint16_t PatchDynamic = 0;
    static constexpr std::uint16_t PatchVertexBuffer = 16;
    static constexpr std::uint16_t PatchVertexOffset = 48;
    static constexpr std::uint32_t EmitVertexBuffers = 32;
    static constexpr std::uint16_t PatchIndexBuffer = 80;
    static constexpr std::uint16_t PatchParameters = 83;
    static constexpr std::uint16_t PatchArguments = 88;
    static constexpr std::uint16_t PatchArgumentPatch = 90;
    static constexpr std::size_t ArgumentPatchOperands = 12;
    static constexpr std::size_t PatchSlots = 101;
    RecordPlans::CommandList emitList;
    std::vector<RecordPlans::Operand> emitOperands;
    std::array<std::uint64_t, BatchSlots> emitBatch{};
    std::array<std::uint64_t, PatchSlots> emitPatch{};
    std::array<std::uint64_t, PatchSlots> emitDry{};
    std::array<std::uint64_t, RecordPlans::EmitOperands> emitValues{};
    RecordPlans::IssuedLog emitExpected;
    RecordPlans::IssuedLog emitActual;
    std::array<std::uint64_t, 16> emitRingNormals{};
    std::array<std::uint64_t, 16> emitDryNormals{};
    std::array<std::uint64_t, PatchSlots> emitVerifyPatch{};
    std::vector<std::byte> emitScratch;
    std::array<VkBuffer, EmitVertexBuffers> emitBuffers{};
    std::array<VkDeviceSize, EmitVertexBuffers> emitOffsets{};
    struct RunStream {
        std::uint32_t queue = ~std::uint32_t{0};
        std::uint64_t run = ~std::uint64_t{0};
        std::uint64_t serial = ~std::uint64_t{0};
        bool built = false;
        std::uint64_t base = 0;
        RecordPlans::Batch batch;
        std::vector<RecordPlans::StreamRange> ranges;
    };
    static constexpr std::size_t RunStreamRanges = 4096;
    struct TapeRun {
        bool open = false;
        std::uint32_t queue = 0;
        std::uint64_t run = 0;
        RecordPlans::RunStamp stamp;
        std::uint64_t depthGeneration = ~std::uint64_t{0};
        RecordPlans::SpanIndex depth;
    };
    PlannedOperation planned;
    RecordPlans::Capture plannedCapture;
    RunStream runStream;
    TapeRun tapeRun;
    RecordPlans::RunNotes runNotes;
    RecordPlans::Decisions tapDecisions;
    RecordPlans::Decisions predictedDecisions;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeReadersScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeWritersScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeDepthScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeKnownScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeInputsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> tapeTargetsScratch;
    std::vector<const Images::Surface*> tapeOwnScratch;
    std::vector<RecordPlans::KnownSpan> tapeKnownSpans;
    RecordPlans::PassFacts tapeFactsScratch;
    RecordPlans::PassTargets tapePass;
    std::uint64_t recordEpoch = 0;
    VkBuffer mirrorTableHandle() {
        const auto& residency = ResidencyService::Get();
        const auto gen = residency.Detaches();
        if (cachedMirrorTable == nullptr || cachedMirrorDetaches != gen) {
            cachedMirrorTable = residency.MirrorTable();
            cachedMirrorDetaches = gen;
        }
        return cachedMirrorTable != nullptr ? cachedMirrorTable->Handle() : VK_NULL_HANDLE;
    }

    std::shared_ptr<Graphics::Buffer> cachedMirrorTable;
    std::uint64_t cachedMirrorDetaches = ~std::uint64_t{0};
    std::uint64_t lastMapId = 0;
    VkBuffer lastMapHandle = VK_NULL_HANDLE;
    std::vector<const Heap::DeferredImage*> sampledDeferredScratch;
    std::vector<std::shared_ptr<Graphics::StorageTexture>> writtenTexturesScratch;
    std::vector<CopiedSpan> copiedInputsScratch;
    VkDevice device = VK_NULL_HANDLE;
    std::uint64_t alignment = 16;
    std::shared_ptr<Graphics::Buffer> ring;
    std::uint64_t ringAddress = 0;
    struct PrepatchedArgumentKey {
        std::uint32_t queue = 0;
        std::uint64_t submission = 0;
        std::uint32_t packetOffset = 0;
        bool operator==(const PrepatchedArgumentKey&) const = default;
    };
    struct PrepatchedArgumentHash {
        std::size_t operator()(const PrepatchedArgumentKey& k) const noexcept {
            std::uint64_t h = 14695981039346656037ull;
            h = (h ^ k.queue) * 1099511628211ull;
            h = (h ^ k.submission) * 1099511628211ull;
            h = (h ^ k.packetOffset) * 1099511628211ull;
            return static_cast<std::size_t>(h);
        }
    };
    struct PrepatchedArgument {
        VkDeviceSize ringOffset = 0;
        std::uint64_t bytes = 0;
        std::uint64_t serial = 0;
    };
    std::unordered_map<PrepatchedArgumentKey, PrepatchedArgument, PrepatchedArgumentHash> prepatchedArguments;
    std::uint64_t prepatchedSerial = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> passTargets;
    TargetMemo targetMemo;
    RecordTargetMemo recordTargetMemo;
    std::uint64_t lastNotedPassRecorder = 0;
    std::uint64_t lastNotedPassGen = 0;
    std::uint64_t lastNotedPassSerial = 0;
    std::uint64_t lastNotedWriteSerial = 0;
    std::uint64_t lastNotedSharedSerial = 0;
    std::uint64_t lastNotedDepthGen = 0;
    const Images::DepthRecord* lastNotedDepthRecord = nullptr;
    VkImageAspectFlags lastNotedDepthAspects = 0;
    std::array<CrossPassTargetMemo, 32> crossPassTargets{};
    std::size_t crossPassTargetNext = 0;
    struct WordsRingCacheEntry {
        std::uint64_t serial = 0;
        std::uint64_t hash = 0;
        std::uint32_t offset = 0;
        std::uint32_t size = 0;
        std::array<std::byte, 512> data{};
    };
    std::array<WordsRingCacheEntry, 64> wordsRingCache{};
    std::unordered_map<SampledMemoKey, SampledMemo, SampledMemoHash> sampledMemos;
    std::array<SampledMemoKey, 16384> sampledFastKeys{};
    std::array<SampledMemo*, 16384> sampledFastPtrs{};
    std::unordered_map<SampledMemoKey, SampledMemo, SampledMemoHash> storageMemos;
    std::array<SampledMemoKey, 2048> storageFastKeys{};
    std::array<SampledMemo*, 2048> storageFastPtrs{};
    std::shared_ptr<BatchedWrites> openLanding;
    std::uint64_t openLandingRecorder = 0;
    std::uint64_t openLandingSerial = 0;
    std::deque<FaultBuffer> faults;
    std::deque<KnownWrite> knownWrites;
    std::vector<std::shared_ptr<Images::Surface>> writtenRecords;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> drawTargets;
    std::vector<std::pair<VkImage, bool>> stageStorageImages;
    std::string lastTargetRefusal;
    std::set<std::uint64_t> usesNoted;
    std::map<std::string, std::uint64_t> recordTargetReasons;
    std::unordered_map<std::uint64_t, std::uint32_t> smallWrites;
    std::vector<std::shared_ptr<Graphics::Buffer>> spareFaults;
    std::vector<std::uint64_t> pendingTableStores;
    std::shared_ptr<Graphics::Buffer> groupReads;
    std::uint32_t nextGroupRead = 0;
    std::shared_ptr<Graphics::Buffer> argumentReads;
    std::uint32_t nextArgumentRead = 0;
    std::unordered_map<std::uint64_t, std::uint32_t> argumentProbes;
    std::map<std::uint32_t, std::uint64_t> faultReasons;
    std::optional<RingSpace> space;
    std::map<std::vector<std::uint32_t>, VkDescriptorSetLayout> layouts;
    std::deque<std::pair<VkDescriptorPool, std::uint64_t>> pools;
    std::vector<VkDescriptorPool> spare;
    std::vector<VkDescriptorPool> staticPools;
    std::uint64_t mapRetireEpoch = 0;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint32_t> outputs;
    std::unordered_map<std::uint64_t, MapBuffer> maps;
    std::vector<MapBuffer> retiredMaps;
    std::unordered_map<std::size_t, std::vector<std::shared_ptr<Graphics::Buffer>>> spareMaps;
    std::vector<std::uint32_t> mapUploadScratch;
    MapBuffer* lastMapEntry = nullptr;
    std::uint64_t mapUseClock = 0;
    std::uint64_t mapBytes = 0;
    std::uint64_t spareMapBytes = 0;
    struct DrawPipelineFastEntry {
        VkDevice device = VK_NULL_HANDLE;
        VkDescriptorSetLayout heap = VK_NULL_HANDLE;
        const Graphics::State* stateRaw = nullptr;
        std::weak_ptr<const Graphics::State> state;
        std::uint32_t stageCount = 0;
        bool split = false;
        std::array<const ShaderRecompiler::RecompileResult*, 4> resultRaws{};
        std::array<std::weak_ptr<const ShaderRecompiler::RecompileResult>, 4> results{};
        std::array<std::uint32_t, 4> stages{};
        std::array<std::uint32_t, 4> pushOffsets{};
        std::uint64_t vertexHash = 0;
        Graphics::VertexInputLayout vertexInput;
        std::vector<std::uint32_t> key0;
        std::vector<std::uint32_t> key1;
        VkDescriptorSetLayout mainLayout = VK_NULL_HANDLE;
        VkDescriptorSetLayout fragmentLayout = VK_NULL_HANDLE;
        std::uint64_t pipelineHash = 0;
        std::weak_ptr<Graphics::Pipeline> pipeline;
    };
    std::array<DrawPipelineFastEntry, 2048> drawPipelineFastCache{};
    std::unordered_map<std::uint64_t, TableImages> tableImages;
    std::unordered_map<std::uint64_t, std::uint64_t> lineageLastId;
    std::uint64_t tableImagesClock = 0;
    std::size_t tableImagesSweepAt = TableImagesBound;
    std::uint64_t lastTableLineage = 0;
    TableImages* lastTableEntry = nullptr;
    std::uint64_t tableRetirements = 0;
    std::uint64_t retiredCursor = 0;
    std::vector<const Images::Surface*> retiredScratch;
    std::uint64_t createdCursor = 0;
    std::vector<Graphics::Recorder::RunAccess> runAccessScratch;
    std::vector<std::uint64_t> createdScratch;
    std::unordered_map<std::uint64_t, std::vector<std::pair<std::uint64_t, std::uint32_t>>> overwrittenWaiting;
    std::unordered_map<std::uint64_t, std::uint64_t> overwrittenShapes;
    std::vector<bool> staleScratch;
    std::vector<std::size_t> rebindScratch;
    static constexpr std::uint32_t RebaseEmptyKey = ~std::uint32_t{0};
    std::vector<std::pair<std::uint32_t, std::size_t>> rebaseMapScratch;
    std::vector<Images::DepthRecords::PrimaryEntry> depthSnapshotScratch;
    std::uint64_t depthPrimaryGeneration = ~std::uint64_t{0};
    std::vector<std::uint64_t> depthPrimaryAddresses;
    void ensureDepthSnapshot(std::uint64_t generation) {
        if (depthPrimaryGeneration == generation) return;
        Images::Depths().SnapshotPrimary(depthSnapshotScratch);
        depthPrimaryAddresses.clear();
        for (const auto& entry : depthSnapshotScratch) {
            if (entry.address != 0u) depthPrimaryAddresses.push_back(entry.address);
            if (entry.stencilAddress != 0u) depthPrimaryAddresses.push_back(entry.stencilAddress);
        }
        depthPrimaryGeneration = generation;
    }
    bool isPrimaryDepthAddress(std::uint64_t address, std::uint64_t generation) {
        ensureDepthSnapshot(generation);
        for (const auto candidate : depthPrimaryAddresses) {
            if (candidate == address) return true;
        }
        return false;
    }
    struct NotedWriteEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t serial = 0;
        std::uint64_t allocGen = 0;
        bool gpuOnly = false;
    };
    std::array<NotedWriteEntry, 8192> notedWriteCache{};
    std::array<NotedWriteEntry, 256> notedOpenWriteCache{};
    std::vector<std::uint32_t> touchedScratch;
    std::vector<std::uint32_t> elementCandidatesScratch;
    std::vector<std::uint32_t> depthQueryScratch;
    const char* askOrigin = "other";
    bool askWrites = false;
    std::string handOverAsk;
    const Images::SurfaceKey* askKey = nullptr;
    std::unordered_map<const Images::Surface*, std::vector<std::pair<std::uint64_t, std::size_t>>> recordTables;
    TickClock::time_point tableRetirementSweep{};
    std::shared_ptr<Graphics::Buffer> gpuWatchBuffer;
    std::uint32_t nextGpuWatch = 0;
    std::shared_ptr<Graphics::Buffer> inputCompares;
    std::vector<PendingCompare> pendingCompares;
    std::uint32_t nextInputCompare = 0;
    std::uint64_t inputCompareTick = 0;
    std::shared_ptr<Graphics::Buffer> hangArguments;
    std::uint32_t nextHangArgument = 0;
    const std::byte* lastHangArguments = nullptr;
    std::uint64_t lastHangDrawWork = 0;
    VkCommandBuffer lastGraphicsHeapCmd = VK_NULL_HANDLE;
    std::uint64_t lastGraphicsHeapSerial = 0;
    VkPipelineLayout lastGraphicsHeapLayout = VK_NULL_HANDLE;
    VkDescriptorSet lastGraphicsHeapSet = VK_NULL_HANDLE;
    std::uint64_t lastArgumentsAddress = 0;
    std::array<std::uint32_t, 8> lastArgumentsCpu{};
    bool lastArgumentsGpu = false;
    std::uint64_t nextTableImagesId = std::uint64_t{1} << 62u;
    std::set<std::string> seen;
    std::uint32_t depthSampledLines = 0;
    TickClock::time_point dumpClock = processStart();
    std::set<std::uint64_t> dumpedRecords;
    std::set<std::uint64_t> sampledDumps;
    std::uint32_t depthDumps = 0;
    std::uint32_t depthSeen = 0;
    std::uint64_t traceAddress = 0;
    std::uint32_t traceDumps = 0;
    std::uint32_t traceSeen = 0;
    TickClock::time_point censusClock = TickClock::now();
    std::uint32_t censusDraws = 0;
    std::uint32_t captureOp = 0;
    std::uint64_t captureBytes = 0;
    std::FILE* captureManifest = nullptr;
    TickClock::time_point captureStart{};
    std::unordered_map<const Images::Surface*, std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::string>> capturedRecords;
    struct CaptureRun {
        std::shared_ptr<Images::Surface> record;
        std::uint32_t op = 0;
        bool touched = false;
    };
    std::vector<CaptureRun> captureRuns;
    bool captureArmed = false;
    std::shared_ptr<Images::DepthRecord> captureDrawDepth;
    std::shared_ptr<Images::DepthRecord> captureDepth;
    std::uint32_t captureDepthOp = 0;
    std::set<std::uint32_t> seenFaults;
    std::unique_ptr<Images::SurfaceDetiler> surfaceDetiler;
    std::uint64_t drawingDepth = 0;
    std::set<std::pair<std::uint64_t, std::uint64_t>> writersSeen;
    std::map<std::pair<std::uint64_t, std::uint32_t>, std::uint32_t> knownDumps;
    std::uint32_t depthArrayDumps = 0;
    std::vector<std::pair<std::shared_ptr<Images::Surface>, std::uint64_t>> pendingSampledDumps;
    std::unique_ptr<Images::MetadataClears> metadataClears;
    std::unique_ptr<Images::HtileClears> htileClears;
    std::uint64_t recordingProgram = 0;
    std::map<std::vector<std::uint64_t>, std::shared_ptr<ComputePipeline>> computePipelines;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> landing;
    std::vector<std::uint64_t> landingSerials;
    std::vector<KnownWrite> pendingDiffs;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t> extents;
    std::set<std::vector<std::uint64_t>> buildingPipelines;
    std::map<std::vector<std::uint64_t>, std::string> failedPipelines;
    std::deque<PipelineJob> pipelineJobs;
    std::set<std::string> pipelineFailuresSeen;
    std::uint64_t builtPipelines = 0;
    std::uint64_t buildNanoseconds = 0;
    std::uint64_t unsavedBuildNanoseconds = 0;
    BuildBudget::Running runningBuilds;
    std::uint32_t framesWaiting = 0;
    std::uint32_t listedJobs = 0;
    std::atomic<bool> listReplayStarted{false};
    std::atomic<bool> listReplaying{false};
    std::atomic<bool> listReplayStops{false};
    std::atomic<std::uint64_t> pipelinesReplayed{0};
    std::uint32_t mostBuildsAtOnce = 0;
    std::mutex pipelineMutex;
    std::mutex layoutMutex;
    std::atomic<VkDevice> attachedDevice{VK_NULL_HANDLE};
    std::atomic<VulkanDevice*> attachedOwner{nullptr};
    std::atomic<std::uint64_t> pipelinesQueued{0};
    std::atomic<std::uint64_t> pipelinesPrebuilt{0};
    std::condition_variable jobsReady;
    std::condition_variable pipelinesDone;
    std::vector<std::thread> builders;
    VkDescriptorSetLayout emptyLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout workgroupLayout = VK_NULL_HANDLE;
    std::shared_ptr<WorkgroupMemoryBuffer> workgroupMemory;
    Totals totals;
};

DrawRecorder& shared() {
    static auto* recorder = new DrawRecorder();
    return *recorder;
}

}

bool RecordActive() {
    static const bool enabled = [] {
        const auto* value = RouteValue("APS5_RECODE_DRAW");
        return value != nullptr && std::string_view(value) == "record";
    }();
    return enabled;
}

bool DropsUnrecorded() {
    return RecordActive() && Downgrades::ExistingPathMode() == Downgrades::ExistingPath::Drop;
}

bool RecordsKernels(std::uint32_t queue) {
    static const bool records = std::getenv("APS5_RECODE_NO_KERNEL_RECORD") == nullptr;
    return records && RecordActive() && Resolve::DispatchesRoutedOn(queue);
}

bool LandingsPending() {
    if (batchLandings().pending.load(std::memory_order_acquire) == 0u) return false;
    Releases::NoteLabelBehindLandings();
    return true;
}

namespace {

void runLanding(const std::function<void()>& landing) {
    const auto started = TickClock::now();
    try {
        landing();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
    }
    StageCosts::Note(StageCosts::Stage::HostCopy, elapsed(started));
    batchLandings().pending.fetch_sub(1, std::memory_order_acq_rel);
}

struct HostCopyItem {
    std::function<void()> action;
    std::shared_ptr<BatchedWrites> writes;
};

struct HostCopies {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable drained;
    std::deque<HostCopyItem> queue;
    bool running = false;
    bool started = false;
    std::uint64_t landings = 0;
    std::uint64_t busyNanoseconds = 0;
    std::size_t deepest = 0;
    TickClock::time_point reported = TickClock::now();
};

HostCopies& hostCopies() {
    static auto& copies = *new HostCopies();
    return copies;
}

thread_local bool onHostCopyThread = false;

bool usesHostCopyThread() {
    static const bool uses = [] {
        const char* value = std::getenv("APS5_RECODE_HOST_COPY_THREAD");
        return value != nullptr ? std::string_view(value) != "0" : RecordActive();
    }();
    return uses;
}

bool inlineReadBackEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_INLINE_READBACK");
        return value == nullptr || *value == '\0' || std::string_view(value) != "0";
    }();
    return enabled;
}

void hostCopyLoop() {
    AgcDriver::DriverDetail::NameDriverThread("rc host copy");
    onHostCopyThread = true;
    StartHostCopySampler();
    auto& copies = hostCopies();
    std::deque<HostCopyItem> batch;
    struct InFlightLanding {
        ResidencyService::AsyncReadBack ticket;
        std::vector<KnownWrite> writes;
        std::vector<std::uint64_t> ahead;
        std::size_t itemCount = 0;
    };
    std::deque<InFlightLanding> inFlight;
    const auto drainInFlight = [&](bool waitAll, bool waitOne) {
        while (!inFlight.empty()) {
            const bool shouldWait = waitAll || waitOne;
            if (!ResidencyService::Get().PollReadBack(inFlight.front().ticket, shouldWait)) break;
            auto done = std::move(inFlight.front());
            inFlight.pop_front();
            try {
                applyLandedPieces(done.writes, done.ahead, done.ticket.pieces);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
            }
            if (done.itemCount > 1u) batchLandings().ran.fetch_add(done.itemCount - 1u, std::memory_order_relaxed);
            batchLandings().pending.fetch_sub(done.itemCount, std::memory_order_acq_rel);
            if (waitOne && !waitAll) break;
        }
    };
    static const bool coalesceWrites = std::getenv("APS5_RECODE_NO_COALESCE_LANDINGS") == nullptr;
    static const bool asyncReadBack = std::getenv("APS5_RECODE_NO_ASYNC_READBACK") == nullptr;
    std::unique_lock lock(copies.mutex);
    for (;;) {
        copies.wake.wait(lock, [&] { return !copies.queue.empty() || !inFlight.empty(); });
        if (copies.queue.empty()) {
            copies.running = true;
            lock.unlock();
            const auto started = TickClock::now();
            drainInFlight(true, false);
            const auto finished = TickClock::now();
            const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count());
            StageCosts::Note(StageCosts::Stage::HostCopy, spent);
            lock.lock();
            copies.busyNanoseconds += spent;
            copies.running = !inFlight.empty();
            if (copies.queue.empty() && inFlight.empty()) copies.drained.notify_all();
            continue;
        }
        batch.swap(copies.queue);
        copies.running = true;
        copies.deepest = std::max(copies.deepest, batch.size());
        lock.unlock();
        const auto started = TickClock::now();
        const auto count = batch.size();
        std::size_t retiredNow = 0;
        drainInFlight(false, false);
        for (std::size_t i = 0; i < batch.size();) {
            if (batch[i].writes != nullptr) {
                if (batch[i].writes->inlineRecorded) {
                    auto held = std::move(batch[i].writes);
                    try {
                        applyLandedInline(held->writes, held->inlineAhead, *held->inlineReadBack);
                    } catch (const std::exception& error) {
                        std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                    }
                    retiredNow += 1u;
                    ++i;
                    continue;
                }
                if (coalesceWrites) {
                    std::size_t j = i;
                    std::vector<KnownWrite> merged;
                    while (j < batch.size() && batch[j].writes != nullptr && !batch[j].writes->inlineRecorded) {
                        auto held = std::move(batch[j].writes);
                        std::lock_guard heldLock(held->mutex);
                        for (auto& written : held->writes) merged.push_back(std::move(written));
                        held->writes.clear();
                        ++j;
                    }
                    const auto groupCount = j - i;
                    if (asyncReadBack && ResidencyService::Get().ReadsOffGpuMutex()) {
                        if (inFlight.size() >= 8u) drainInFlight(false, true);
                        auto ahead = MemoryCore::Get().TakeLandAheadPages();
                        const auto ranges = buildLandingRanges(merged, ahead);
                        if (auto ticket = ResidencyService::Get().SubmitReadBack(ranges)) {
                            if (ticket->slot == ~std::uint32_t{0}) {
                                try {
                                    applyLandedPieces(merged, ahead, ticket->pieces);
                                } catch (const std::exception& error) {
                                    std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                                }
                                if (groupCount > 1u) batchLandings().ran.fetch_add(groupCount - 1u, std::memory_order_relaxed);
                                retiredNow += groupCount;
                            } else {
                                inFlight.push_back({std::move(*ticket), std::move(merged), std::move(ahead), groupCount});
                            }
                        } else {
                            drainInFlight(false, false);
                            try {
                                landInCompletionWith(merged, ahead, ranges);
                            } catch (const std::exception& error) {
                                std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                            }
                            if (groupCount > 1u) batchLandings().ran.fetch_add(groupCount - 1u, std::memory_order_relaxed);
                            retiredNow += groupCount;
                        }
                    } else {
                        try {
                            landInCompletion(merged);
                        } catch (const std::exception& error) {
                            std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                        }
                        if (groupCount > 1u) batchLandings().ran.fetch_add(groupCount - 1u, std::memory_order_relaxed);
                        retiredNow += groupCount;
                    }
                    i = j;
                } else {
                    auto held = std::move(batch[i].writes);
                    std::vector<KnownWrite> writes;
                    {
                        std::lock_guard heldLock(held->mutex);
                        writes = std::move(held->writes);
                    }
                    try {
                        landInCompletion(writes);
                    } catch (const std::exception& error) {
                        std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                    }
                    retiredNow += 1u;
                    ++i;
                }
            } else {
                drainInFlight(true, false);
                try {
                    batch[i].action();
                } catch (const std::exception& error) {
                    std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                }
                retiredNow += 1u;
                ++i;
            }
        }
        batch.clear();
        drainInFlight(false, false);
        const auto finished = TickClock::now();
        const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count());
        StageCosts::Note(StageCosts::Stage::HostCopy, spent);
        if (retiredNow != 0u) batchLandings().pending.fetch_sub(retiredNow, std::memory_order_acq_rel);
        lock.lock();
        copies.running = !inFlight.empty();
        copies.landings += count;
        copies.busyNanoseconds += spent;
        if (finished - copies.reported >= std::chrono::seconds(10)) {
            std::fprintf(stderr, "[recode-host-copy] stage (10 s): %llu landings, busy %.0f ms, deepest queue %zu\n", static_cast<unsigned long long>(copies.landings), static_cast<double>(copies.busyNanoseconds) / 1e6, copies.deepest);
            copies.reported = finished;
            copies.landings = 0;
            copies.busyNanoseconds = 0;
            copies.deepest = 0;
        }
        if (copies.queue.empty() && inFlight.empty()) copies.drained.notify_all();
    }
}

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

void queueHostCopyWrites(std::shared_ptr<BatchedWrites> held) {
    auto& copies = hostCopies();
    {
        std::lock_guard lock(copies.mutex);
        copies.queue.push_back(HostCopyItem{{}, std::move(held)});
        if (!copies.started) {
            copies.started = true;
            std::thread(hostCopyLoop).detach();
        }
    }
    copies.wake.notify_one();
}

void landWritesAfterBatch(Graphics::Recorder& recorder, std::shared_ptr<BatchedWrites> held) {
    auto& landings = batchLandings();
    landings.pending.fetch_add(1, std::memory_order_acq_rel);
    landings.scheduled.fetch_add(1, std::memory_order_relaxed);
    if (inlineReadBackEnabled()) {
        const auto batchSerial = recorder.OpenBatchSerial();
        recorder.OnBeforeSubmit([held, batchSerial](const Graphics::Context& ctx, VkCommandBuffer commands) {
            std::lock_guard lock(held->mutex);
            held->inlineChecked = true;
            held->inlineAhead = MemoryCore::Get().TakeHotPagesForBatch(batchSerial);
            if (held->writes.empty() && held->inlineAhead.empty()) return;
            const auto ranges = buildLandingRanges(held->writes, held->inlineAhead);
            if (ranges.empty()) return;
            if (auto recorded = ResidencyService::Get().RecordInlineReadBack(ctx, commands, ranges)) {
                held->inlineReadBack = std::move(*recorded);
                held->inlineRecorded = true;
            }
        });
    }
    if (usesHostCopyThread()) {
        recorder.OnComplete([held = std::move(held)]() mutable {
            if (held->inlineChecked && !held->inlineRecorded && held->writes.empty()) {
                batchLandings().pending.fetch_sub(1, std::memory_order_acq_rel);
                return;
            }
            queueHostCopyWrites(std::move(held));
        });
        return;
    }
    recorder.OnComplete([held = std::move(held)] {
        runLanding([held] {
            if (held->inlineRecorded) {
                applyLandedInline(held->writes, held->inlineAhead, *held->inlineReadBack);
                return;
            }
            if (held->inlineChecked && held->writes.empty()) return;
            std::vector<KnownWrite> writes;
            {
                std::lock_guard lock(held->mutex);
                writes = std::move(held->writes);
            }
            landInCompletion(writes);
        });
    });
}

}

bool RecordsHtileClears() {
    return Images::DepthRecordsOn() && Images::HtileClearsOn();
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

bool OnHostCopyThread() {
    return onHostCopyThread;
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

std::optional<DisplaySource> DisplayRecord(std::uint64_t address, std::uint64_t bytes) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr || !RecordActive() || !presentsRecords()) return std::nullopt;
    static const long catchUp = [] {
        const char* value = std::getenv("APS5_RECODE_PRESENT_CATCH_UP_MS");
        return value != nullptr ? std::strtol(value, nullptr, 10) : 0l;
    }();
    if (catchUp > 0 && !Loop::WaitCaughtUp(std::chrono::milliseconds(catchUp))) presentCatchUpTimeouts.fetch_add(1, std::memory_order_relaxed);
    for (const auto& record : table->Overlapping(address, bytes)) {
        if (!record->gpuNewer || record->retired || record->key.address != address) continue;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan == nullptr || vulkan->Compressed() || vulkan->Geometry().mips.size() > 1u || vulkan->Geometry().imageLayers > 1u) continue;
        if (flipsPresentedFromRecords.fetch_add(1, std::memory_order_relaxed) < 6u && Downgrades::Active()) std::fprintf(stderr, "[recode-flip] presented from record 0x%llx+0x%llx %ux%u format %u at %.2f s\n", static_cast<unsigned long long>(record->key.address), static_cast<unsigned long long>(record->key.bytes), record->key.width, record->key.height, record->key.format, static_cast<double>(elapsed(processStart())) / 1e9);
        noteFlipTracePresent(record.get(), address);
        return DisplaySource{vulkan->Image(), vulkan->Format(), vulkan->Resource(), record};
    }
    if (tracesFlips()) noteFlipTracePresent(nullptr, address);
    return std::nullopt;
}

void PrepareDisplayRecord(const Graphics::Context& context, const std::shared_ptr<void>& owner, bool needsR32UintView, VkImage& imageOut, VkImageLayout& layoutOut) {
    if (owner == nullptr) return;
    shared().PrepareDisplayRecord(context, owner, needsR32UintView, imageOut, layoutOut);
}

struct SampleLandingSlots {
    static constexpr std::uint64_t SlotBytes = 256;
    static constexpr std::uint64_t Slots = 4096;
    std::shared_ptr<Graphics::Buffer> buffer;
    std::uint64_t next = 0;
    std::mutex mutex;
};

SampleLandingSlots& sampleLandingSlots() {
    static SampleLandingSlots slots;
    return slots;
}

bool DumpSamplesToMirror(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes, std::uint32_t blocks) {
    const auto span = ResidencyService::Get().MirrorSpan(address, bytes);
    if (!span || span->address == 0u || bytes > SampleLandingSlots::SlotBytes || !context.bufferDeviceAddress) {
        static std::atomic<std::uint32_t> missing{0};
        if (missing.fetch_add(1, std::memory_order_relaxed) < 8u) std::fprintf(stderr, "[recode-fatal] occlusion dump at 0x%llx+0x%llx dropped: no mirror span or landing slot\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
        return false;
    }
    auto& slots = sampleLandingSlots();
    std::shared_ptr<Graphics::Buffer> buffer;
    std::uint64_t slot = 0;
    {
        std::lock_guard lock(slots.mutex);
        if (slots.buffer == nullptr) slots.buffer = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(SampleLandingSlots::SlotBytes * SampleLandingSlots::Slots), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        buffer = slots.buffer;
        slot = slots.next++ % SampleLandingSlots::Slots;
    }
    const auto offset = slot * SampleLandingSlots::SlotBytes;
    if (!recorder.DumpSamples(span->address, address, blocks)) return false;
    if (!recorder.DumpSamples(buffer->DeviceAddress() + offset, address, blocks)) return false;
    recorder.Keep(buffer);
    const std::array written{std::pair{address, address + bytes}};
    RouteMemory::NoteGpuWrites(written);
    Events::NoteRanges(written, 0, "sample dumps");
    LandAfterBatch(recorder, [buffer, offset, address, bytes] {
        buffer->Invalidate();
        MemoryCore::Get().LandGpuWrite(address, std::span<const std::byte>(buffer->Bytes().data() + offset, static_cast<std::size_t>(bytes)));
        static const long traced = [] {
            const char* value = std::getenv("APS5_RECODE_TRACE_DUMP_VALUES");
            return value != nullptr ? std::strtol(value, nullptr, 0) : 0L;
        }();
        static std::atomic<long> lines{0};
        if (traced > 0 && elapsed(processStart()) > 60'000'000'000ull && lines.fetch_add(1, std::memory_order_relaxed) < traced) {
            std::string line;
            const auto* values = reinterpret_cast<const std::uint64_t*>(buffer->Bytes().data() + offset);
            for (std::uint64_t db = 0; db < bytes / 16u + 1u && db < 16u; ++db) {
                char text[24];
                std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(values[db * 2u]));
                line += text;
            }
            std::fprintf(stderr, "[recode-dump-values] 0x%llx per DB:%s\n", static_cast<unsigned long long>(address), line.c_str());
        }
    });
    sampleDumpsLanded.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void DeviceReplaced(const Context& context, Graphics::Recorder& recorder) {
    if (!RecordActive()) {
        shared().Detach(context);
        Images::Depths().Clear();
        ResidencyService::Get().Detach();
        return;
    }
    const auto written = shared().WriteBackAll(context, recorder);
    recorder.Sync();
    DrainHostCopies();
    auto& core = MemoryCore::Get();
    std::uint64_t landed = 0;
    for (const auto& piece : core.Written().In(MirrorGuestBase(), MirrorWindow())) {
        core.FlushGpuWrites(piece.begin, piece.end - piece.begin);
        landed += piece.end - piece.begin;
    }
    shared().Detach(context);
    Images::Depths().Clear();
    ResidencyService::Get().Detach();
    std::fprintf(stderr, "[recode-device] replaced: %llu records written back, %llu GPU-written bytes landed\n", static_cast<unsigned long long>(written), static_cast<unsigned long long>(landed));
}

int StoreToMirror(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue) {
    if (recorder.Idle()) {
        storesAtOnce.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    const auto span = ResidencyService::Get().MirrorSpan(address, bytes.size());
    const auto imported = LabelImports::Enabled() ? LabelImports::For(context, address, bytes.size()) : std::nullopt;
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
        static const std::pair<std::uint64_t, std::uint64_t> tracedRange = [] {
            const char* value = std::getenv("APS5_RECODE_TRACE_STORE_RANGE");
            if (value == nullptr) return std::pair<std::uint64_t, std::uint64_t>{0u, 0u};
            const char* colon = std::strchr(value, ':');
            return std::pair<std::uint64_t, std::uint64_t>{std::strtoull(value, nullptr, 16), colon != nullptr ? std::strtoull(colon + 1, nullptr, 16) : ~0ull};
        }();
        if (address >= tracedRange.first && address < tracedRange.second) {
            static std::atomic<std::uint32_t> lines{0};
            if (lines.fetch_add(1, std::memory_order_relaxed) < 20000u) {
                std::uint64_t value = 0;
                std::uint64_t previous = 0;
                std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
                if (Protector::Readable(address)) std::memcpy(&previous, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), std::min<std::size_t>(bytes.size(), sizeof(previous)));
                std::fprintf(stderr, "[recode-store] %.3f s q%u 0x%llx+0x%llx value %llx over guest %llx\n", static_cast<double>(elapsed(processStart())) / 1e9, queue, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes.size()), static_cast<unsigned long long>(value), static_cast<unsigned long long>(previous));
            }
        }
        return 0;
    }
    if (!span || span->handle == 0u) {
        storesBesideMirror.fetch_add(1, std::memory_order_relaxed);
        recorder.NoteLabel(address, bytes, stamp, queue);
        LandAfterBatch(recorder, [address, stored = std::vector<std::byte>(bytes.begin(), bytes.end())] { MemoryCore::Get().LandGpuWrite(address, stored); });
        return 0;
    }
    static const char* tracing = std::getenv("APS5_RECODE_TRACE_MIRROR_STORES");
    static const bool traced = tracing != nullptr;
    static const bool everyAddress = traced && std::strcmp(tracing, "all") == 0;
    if (everyAddress) {
        static std::mutex seenMutex;
        static std::set<std::uint64_t> seen;
        std::lock_guard seenLock(seenMutex);
        if (seen.size() < 50000u && seen.insert(address).second) {
            std::uint64_t value = 0;
            std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
            std::fprintf(stderr, "[recode-mirror-store] %.2f s q%u 0x%llx+0x%llx first value 0x%llx\n", static_cast<double>(elapsed(processStart())) / 1e9, queue, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes.size()), static_cast<unsigned long long>(value));
        }
    } else if (traced && bytes.size() >= 16u) {
        static std::atomic<std::uint32_t> lines{0};
        if (lines.fetch_add(1, std::memory_order_relaxed) < 300u) {
            std::uint32_t words[4] = {};
            std::memcpy(words, bytes.data(), sizeof(words));
            std::fprintf(stderr, "[recode-mirror-store] %.2f s q%u 0x%llx+0x%llx words %08x %08x %08x %08x\n", static_cast<double>(elapsed(processStart())) / 1e9, queue, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes.size()), words[0], words[1], words[2], words[3]);
        }
    }
    shared().ClobberPendingGhosts(address, bytes.size());
    recorder.RecordStore(reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span->handle)), static_cast<VkDeviceSize>(span->offset), bytes, address);
    const std::array written{std::pair{address, address + bytes.size()}};
    static const bool unmarked = std::getenv("APS5_RECODE_MIRROR_STORES_UNMARKED") != nullptr;
    std::uint64_t sequence = 0;
    if (!unmarked) {
        RouteMemory::NoteGpuWrites(written);
        static const bool takesDirty = std::getenv("APS5_RECODE_MIRROR_STORES_KEEP_DIRTY") == nullptr;
        const auto mark = MemoryCore::Get().NoteGpuWrite(address, bytes.size(), recorder.OpenBatchSerial(), takesDirty);
        if (!mark.upload.empty()) ResidencyService::Get().NoteDirty(mark.upload);
        sequence = mark.sequence;
    }
    Events::NoteRanges(written, 0, "packet stores");
    recorder.NoteLabel(address, bytes, stamp, queue);
    LandAfterBatch(recorder, [address, sequence, recorded = TickClock::now(), stored = std::vector<std::byte>(bytes.begin(), bytes.end())] {
        auto& core = MemoryCore::Get();
        core.LandGpuWrite(address, stored);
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

std::optional<Pm4::MemoryCopy> MirrorCopyOf(std::span<const std::uint32_t> packet) {
    if (packet.empty() || !StoresToMirror(0, 0)) return std::nullopt;
    const auto opcode = (packet[0] >> 8u) & 0xffu;
    if (opcode == 0x50) {
        const auto copy = Pm4::DecodeMemoryCopy(packet);
        if (!copy || !StoresToMirror(copy->bytes, copy->destination)) return std::nullopt;
        return copy;
    }
    if (opcode != 0x40 || packet.size() < 6 || Pm4::CopyDataToRegister(packet)) return std::nullopt;
    const auto source = Pm4::CopyDataSource(packet);
    const auto destination = Pm4::CopyDataDestination(packet);
    if ((source != 2 && source != 4) || (destination != 2 && destination != 4)) return std::nullopt;
    const Pm4::MemoryCopy copy{packet[2] | (static_cast<std::uint64_t>(packet[3]) << 32u), packet[4] | (static_cast<std::uint64_t>(packet[5]) << 32u), Pm4::CopyDataBytes(packet)};
    if (!StoresToMirror(copy.bytes, copy.destination)) return std::nullopt;
    return copy;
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

bool CopyInMirror(const Context& context, Graphics::Recorder& recorder, const Pm4::MemoryCopy& copy) {
    auto& residency = ResidencyService::Get();
    const auto from = residency.MirrorSpan(copy.source, copy.bytes);
    const auto to = residency.MirrorSpan(copy.destination, copy.bytes);
    if (!from || !to || from->handle == 0u || to->handle == 0u) {
        copiesBesideMirror.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (recorder.HasQueuedKeyStores()) recorder.FlushKeyStores();
    if (recorder.HasQueuedStores()) recorder.FlushStores();
    shared().FlushPendingGhosts(context, recorder, copy.source, copy.bytes);
    shared().ClobberPendingGhosts(copy.destination, copy.bytes);
    static const bool marksFirst = std::getenv("APS5_RECODE_COPY_MARKS_AFTER") == nullptr;
    const std::array written{std::pair{copy.destination, copy.destination + copy.bytes}};
    GpuWriteMark mark;
    if (marksFirst) {
        RouteMemory::NoteGpuWrites(written);
        mark = MemoryCore::Get().NoteGpuWrite(copy.destination, copy.bytes, recorder.OpenBatchSerial());
        if (!mark.upload.empty()) ResidencyService::Get().NoteDirty(mark.upload);
    }
    if (RouteMemory::UploadsPending()) {
        std::vector<std::shared_ptr<void>> kept;
        static_cast<void>(RouteMemory::RecordUploads(recorder.Commands(), kept));
        for (auto& object : kept) recorder.Keep(std::move(object));
    }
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
    if (!marksFirst) {
        RouteMemory::NoteGpuWrites(written);
        mark = MemoryCore::Get().NoteGpuWrite(copy.destination, copy.bytes, recorder.OpenBatchSerial());
        if (!mark.upload.empty()) ResidencyService::Get().NoteDirty(mark.upload);
    }
    Events::NoteRanges(written, 0, "packet copies");
    LandAfterBatch(recorder, [landing, sequence = mark.sequence, address = copy.destination, bytes = copy.bytes] {
        landing->Invalidate();
        auto& core = MemoryCore::Get();
        core.LandGpuWrite(address, std::span<const std::byte>(landing->Bytes().data(), bytes));
        core.ReleaseLandedWrite(address, bytes, sequence);
    });
    copiesInMirror.fetch_add(1, std::memory_order_relaxed);
    return true;
}

namespace {

struct GdsLanding {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::shared_ptr<Graphics::Buffer> buffer;
};

struct GdsLandings {
    std::mutex mutex;
    std::vector<GdsLanding> pending;
};

GdsLandings& gdsLandings() {
    static auto& landings = *new GdsLandings();
    return landings;
}

std::atomic<std::uint64_t> gdsTransfers{0};
std::atomic<std::uint64_t> gdsFills{0};
std::atomic<std::uint64_t> gdsFromLandings{0};
std::atomic<std::uint64_t> gdsFromMirror{0};
std::atomic<std::uint64_t> gdsRefused{0};

}

std::string GdsTransferLine() {
    char text[256];
    std::snprintf(text, sizeof(text), "GDS transfers recorded in stream order %llu (%llu fills, %llu read from a pending GDS copy, %llu read from the mirror), left to the CPU %llu", static_cast<unsigned long long>(gdsTransfers.load(std::memory_order_relaxed)), static_cast<unsigned long long>(gdsFills.load(std::memory_order_relaxed)), static_cast<unsigned long long>(gdsFromLandings.load(std::memory_order_relaxed)), static_cast<unsigned long long>(gdsFromMirror.load(std::memory_order_relaxed)), static_cast<unsigned long long>(gdsRefused.load(std::memory_order_relaxed)));
    return text;
}

bool TransferGds(const Context& context, Graphics::Recorder& recorder, std::span<const std::uint32_t> packet, const GdsTransferHooks& hooks) {
    static const bool enabled = std::getenv("APS5_RECODE_GDS_ON_CPU") == nullptr;
    if (!enabled || packet.size() != 7u || ((packet[0] >> 8u) & 0xffu) != 0x50u || recorder.Idle()) return false;
    const auto sourceSelect = Pm4::DmaSource(packet);
    const auto destinationSelect = Pm4::DmaDestination(packet);
    const std::uint64_t bytes = Pm4::DmaBytes(packet);
    const bool fromGds = sourceSelect == Pm4::DmaSelectGds;
    const bool toGds = destinationSelect == Pm4::DmaSelectGds;
    const auto memory = [](std::uint32_t select) { return select == 0u || select == 3u; };
    const auto inGds = [&](std::uint32_t low, std::uint32_t high) { return high == 0u && low <= Pm4::GdsBytes && bytes <= Pm4::GdsBytes - low; };
    if ((!fromGds && !toGds) || bytes == 0u) return false;
    const auto refuse = [] {
        gdsRefused.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    if (fromGds && !inGds(packet[2], packet[3])) return refuse();
    if (toGds && !inGds(packet[4], packet[5])) return refuse();
    if (fromGds && !toGds && !memory(destinationSelect)) return refuse();
    if (toGds && !fromGds && !memory(sourceSelect) && sourceSelect != Pm4::DmaSourceData) return refuse();
    const auto gds = Pm4::GdsAddress();
    const auto sourceAddress = fromGds ? gds + packet[2] : packet[2] | (static_cast<std::uint64_t>(packet[3]) << 32u);
    const auto destinationAddress = toGds ? gds + packet[4] : packet[4] | (static_cast<std::uint64_t>(packet[5]) << 32u);
    if (fromGds && toGds && sourceAddress < destinationAddress + bytes && destinationAddress < sourceAddress + bytes) return refuse();
    if (toGds && sourceSelect == Pm4::DmaSourceData && (bytes % 4u != 0u || packet[4] % 4u != 0u)) return refuse();

    std::shared_ptr<Graphics::Buffer> landed;
    std::uint64_t landedOffset = 0;
    std::optional<DeviceSpan> mirrored;
    std::vector<std::byte> current;
    if (toGds && memory(sourceSelect)) {
        bool overlapped = false;
        {
            auto& landings = gdsLandings();
            std::lock_guard lock(landings.mutex);
            for (auto entry = landings.pending.rbegin(); entry != landings.pending.rend(); ++entry) {
                if (sourceAddress >= entry->address + entry->bytes || entry->address >= sourceAddress + bytes) continue;
                overlapped = true;
                if (sourceAddress >= entry->address && sourceAddress + bytes <= entry->address + entry->bytes) {
                    landed = entry->buffer;
                    landedOffset = sourceAddress - entry->address;
                }
                break;
            }
        }
        if (overlapped && landed == nullptr) return refuse();
        if (landed == nullptr) {
            if (MemoryCore::Get().GpuWritesPending(sourceAddress, bytes)) {
                const std::array range{DirtyRange{sourceAddress, bytes}};
                if (!MemoryCore::Get().WithoutGpuWritten(range).empty()) return refuse();
                mirrored = ResidencyService::Get().MirrorSpan(sourceAddress, bytes);
                if (!mirrored || mirrored->handle == 0u) return refuse();
            } else {
                if (hooks.busy != nullptr && hooks.busy(sourceAddress, bytes)) return refuse();
                if (bytes > 0x10000u || !GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(sourceAddress)), static_cast<std::size_t>(bytes), false)) return refuse();
                current.resize(static_cast<std::size_t>(bytes));
                std::memcpy(current.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(sourceAddress)), current.size());
            }
        }
    }

    MemoryCore::Get().Protection().NeverArm(gds, Pm4::GdsBytes);
    static_cast<void>(MemoryCore::Get().OpenCleanForImport(gds, Pm4::GdsBytes));
    const auto* import = Graphics::HostImportFor(context, gds, Pm4::GdsBytes);
    if (import == nullptr) return refuse();
    const auto gdsBuffer = import->buffer;
    const auto gdsBase = Graphics::HostImportOffset(*import, gds);

    if (recorder.HasQueuedKeyStores()) recorder.FlushKeyStores();
    if (recorder.HasQueuedStores()) recorder.FlushStores();
    if (mirrored) shared().FlushPendingGhosts(context, recorder, sourceAddress, bytes);
    if (mirrored && RouteMemory::UploadsPending()) {
        std::vector<std::shared_ptr<void>> kept;
        static_cast<void>(RouteMemory::RecordUploads(recorder.Commands(), kept));
        for (auto& object : kept) recorder.Keep(std::move(object));
    }
    if (!current.empty()) {
        recorder.RecordStore(gdsBuffer, gdsBase + (destinationAddress - gds), current, destinationAddress);
        recorder.FlushStores();
        const std::array written{std::pair{destinationAddress, destinationAddress + bytes}};
        Events::NoteRanges(written, 0, "GDS transfers");
        recorder.NotePendingWrite(destinationAddress, static_cast<std::size_t>(bytes));
        gdsTransfers.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    const auto commands = recorder.Commands();
    const auto copy = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    const auto close = [&] { Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT); };
    if (toGds) {
        const auto destinationOffset = gdsBase + (destinationAddress - gds);
        if (fromGds) {
            const VkBufferCopy region{gdsBase + (sourceAddress - gds), destinationOffset, bytes};
            copy(commands, gdsBuffer, gdsBuffer, 1, &region);
        } else if (sourceSelect == Pm4::DmaSourceData) {
            context.Function<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(commands, gdsBuffer, destinationOffset, bytes, packet[2]);
            gdsFills.fetch_add(1, std::memory_order_relaxed);
        } else if (landed != nullptr) {
            const VkBufferCopy region{landedOffset, destinationOffset, bytes};
            copy(commands, landed->Handle(), gdsBuffer, 1, &region);
            recorder.Keep(landed);
            gdsFromLandings.fetch_add(1, std::memory_order_relaxed);
        } else {
            const VkBufferCopy region{mirrored->offset, destinationOffset, bytes};
            copy(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(mirrored->handle)), gdsBuffer, 1, &region);
            gdsFromMirror.fetch_add(1, std::memory_order_relaxed);
        }
        close();
        const std::array written{std::pair{destinationAddress, destinationAddress + bytes}};
        Events::NoteRanges(written, 0, "GDS transfers");
        recorder.NotePendingWrite(destinationAddress, static_cast<std::size_t>(bytes));
        gdsTransfers.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    auto landing = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(bytes), VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    const VkBufferCopy toLanding{gdsBase + (sourceAddress - gds), 0, bytes};
    copy(commands, gdsBuffer, landing->Handle(), 1, &toLanding);
    const auto to = ResidencyService::Get().MirrorSpan(destinationAddress, bytes);
    const bool inMirror = to && to->handle != 0u;
    if (inMirror) {
        const VkBufferCopy toMirror{gdsBase + (sourceAddress - gds), to->offset, bytes};
        copy(commands, gdsBuffer, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(to->handle)), 1, &toMirror);
    }
    close();
    recorder.Keep(landing);
    std::uint64_t sequence = 0;
    if (inMirror) {
        const std::array written{std::pair{destinationAddress, destinationAddress + bytes}};
        RouteMemory::NoteGpuWrites(written);
        const auto mark = MemoryCore::Get().NoteGpuWrite(destinationAddress, bytes, recorder.OpenBatchSerial());
        if (!mark.upload.empty()) ResidencyService::Get().NoteDirty(mark.upload);
        sequence = mark.sequence;
        Events::NoteRanges(written, 0, "GDS transfers");
    }
    {
        auto& landings = gdsLandings();
        std::lock_guard lock(landings.mutex);
        landings.pending.push_back({destinationAddress, bytes, landing});
    }
    if (hooks.pending != nullptr) hooks.pending(destinationAddress, bytes);
    LandAfterBatch(recorder, [landing, inMirror, sequence, address = destinationAddress, bytes, done = hooks.landed] {
        landing->Invalidate();
        auto& core = MemoryCore::Get();
        const std::span<const std::byte> stored(landing->Bytes().data(), static_cast<std::size_t>(bytes));
        if (inMirror) {
            core.LandGpuWrite(address, stored);
            core.ReleaseLandedWrite(address, bytes, sequence);
        } else if (GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), stored.size(), true)) {
            std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(address)), stored.data(), stored.size());
            RouteMemory::NoteDriverStore(address, stored.size());
        } else {
            GuestMemory::Write(address, stored, 1);
        }
        {
            auto& landings = gdsLandings();
            std::lock_guard lock(landings.mutex);
            std::erase_if(landings.pending, [&](const GdsLanding& entry) { return entry.buffer == landing; });
        }
        if (done != nullptr) done(address, bytes);
    });
    gdsTransfers.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool StoresToMirror(std::size_t bytes, std::uint64_t address) {
    static const bool stores = RecordActive() && std::getenv("APS5_RECODE_MIRROR_STORES") != nullptr;
    static const std::size_t smallest = [] {
        const char* value = std::getenv("APS5_RECODE_MIRROR_STORES_FROM");
        return value != nullptr ? static_cast<std::size_t>(std::strtoull(value, nullptr, 0)) : std::size_t{0};
    }();
    static const std::pair<std::uint64_t, std::uint64_t> range = [] {
        const char* value = std::getenv("APS5_RECODE_MIRROR_STORES_RANGE");
        if (value == nullptr) return std::pair<std::uint64_t, std::uint64_t>{0u, ~0ull};
        const char* colon = std::strchr(value, ':');
        return std::pair<std::uint64_t, std::uint64_t>{std::strtoull(value, nullptr, 16), colon != nullptr ? std::strtoull(colon + 1, nullptr, 16) : ~0ull};
    }();
    static const std::pair<std::uint64_t, std::uint64_t> skipped = [] {
        const char* value = std::getenv("APS5_RECODE_MIRROR_STORES_SKIP");
        if (value == nullptr) return std::pair<std::uint64_t, std::uint64_t>{0u, 0u};
        const char* colon = std::strchr(value, ':');
        return std::pair<std::uint64_t, std::uint64_t>{std::strtoull(value, nullptr, 16), colon != nullptr ? std::strtoull(colon + 1, nullptr, 16) : ~0ull};
    }();
    const bool skip = address != 0u && address >= skipped.first && address < skipped.second;
    return stores && !skip && bytes >= smallest && (address == 0u || (address >= range.first && address < range.second));
}

static void censusMemoryPacket(std::span<const std::uint32_t> packet, std::uint32_t queue, std::uint32_t opcode) {
    static const char* filter = std::getenv("APS5_RECODE_PACKET_CENSUS");
    if (filter == nullptr) return;
    std::uint64_t source = 0;
    std::uint64_t destination = 0;
    std::uint64_t bytes = 0;
    std::uint32_t sourceSelect = 0;
    std::uint32_t destinationSelect = 0;
    if (opcode == 0x40 && packet.size() >= 6) {
        sourceSelect = Pm4::CopyDataSource(packet);
        destinationSelect = Pm4::CopyDataDestination(packet);
        if (Pm4::CopyDataToRegister(packet)) return;
        source = packet[2] | (static_cast<std::uint64_t>(packet[3]) << 32u);
        destination = packet[4] | (static_cast<std::uint64_t>(packet[5]) << 32u);
        bytes = Pm4::CopyDataBytes(packet);
    } else if (opcode == 0x37 && packet.size() >= 5) {
        destinationSelect = (packet[1] >> 8u) & 0xfu;
        destination = packet[2] | (static_cast<std::uint64_t>(packet[3]) << 32u);
        bytes = (packet.size() - 4u) * 4u;
    } else if (opcode == 0x50 && packet.size() >= 7) {
        sourceSelect = (packet[1] >> 29u) & 3u;
        destinationSelect = (packet[1] >> 20u) & 3u;
        source = packet[2] | (static_cast<std::uint64_t>(packet[3]) << 32u);
        destination = packet[4] | (static_cast<std::uint64_t>(packet[5]) << 32u);
        bytes = packet[6] & 0x3ffffffu;
    } else {
        return;
    }
    if (*filter != '\0') {
        const auto low = std::strtoull(filter, nullptr, 16);
        const char* colon = std::strchr(filter, ':');
        const auto high = colon != nullptr ? std::strtoull(colon + 1, nullptr, 16) : low + 0x100000u;
        const bool touches = (destination < high && destination + bytes > low) || (source != 0 && source < high && source + bytes > low);
        if (!touches) return;
    }
    static std::mutex mutex;
    static std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint64_t, std::uint64_t>, std::uint64_t> seen;
    static std::uint64_t lines = 0;
    const auto key = std::tuple{opcode, sourceSelect, destinationSelect, source >> 8u, destination >> 8u};
    std::lock_guard lock(mutex);
    if (seen[key]++ != 0 || lines >= 400) return;
    ++lines;
    const auto& pages = MemoryCore::Get().Pages();
    const bool sourceGpu = source != 0 && bytes != 0 && pages.GpuWrittenIn(source, bytes);
    const bool destinationGpu = destination != 0 && bytes != 0 && pages.GpuWrittenIn(destination, bytes);
    std::uint64_t sourceValue = 0;
    if (source != 0 && GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(source)), 8, false)) std::memcpy(&sourceValue, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(source)), 8);
    std::fprintf(stderr, "[recode-packet-census] q%u %s src sel %u 0x%llx (gpu-written %d, guest 0x%016llx) dst sel %u 0x%llx+0x%llx (gpu-written %d) word1 0x%08x data0 0x%08x\n", queue, opcode == 0x40 ? "COPY_DATA" : opcode == 0x37 ? "WRITE_DATA" : "DMA_DATA", sourceSelect, static_cast<unsigned long long>(source), sourceGpu ? 1 : 0, static_cast<unsigned long long>(sourceValue), destinationSelect, static_cast<unsigned long long>(destination), static_cast<unsigned long long>(bytes), destinationGpu ? 1 : 0, packet[1], packet.size() > 4 ? packet[4] : 0u);
}

void NoteExistingPacket(std::span<const std::uint32_t> packet, std::uint32_t queue) {
    if (!RecordActive() || packet.empty()) return;
    const auto header = packet[0];
    const auto opcode = (header >> 8u) & 0xffu;
    censusMemoryPacket(packet, queue, opcode);
    if (!Downgrades::Active()) return;
    const auto key = (static_cast<std::uint64_t>(queue) << 32u) | (header & 0x0000ff00u);
    const char* served = nullptr;
    switch (opcode) {
        case 0x37: served = "WRITE_DATA"; break;
        case 0x3c: served = "WAIT_REG_MEM"; break;
        case 0x40: served = "COPY_DATA"; break;
        case 0x46: served = "EVENT_WRITE"; break;
        case 0x49: served = "RELEASE_MEM"; break;
        case 0x50: served = "DMA_DATA"; break;
        case 0x58: served = "ACQUIRE_MEM"; break;
        case 0x93: served = "WAIT_REG_MEM_64"; break;
        default: break;
    }
    if (served != nullptr) Downgrades::NoteHashed(0u, Downgrades::Kind::ExistingPacket, opcode | (queue << 8u), served);
    std::lock_guard lock(existingPacketMutex);
    existingPackets[key]++;
}

void NoteSampleDumpBefore(std::uint64_t address) {
    static const bool traced = std::getenv("APS5_RECODE_TRACE_SAMPLE_DUMPS") != nullptr;
    if (!traced) return;
    static std::atomic<std::uint64_t> seen{0};
    static std::atomic<std::uint64_t> zero{0};
    static std::atomic<std::uint64_t> notReady{0};
    static std::atomic<std::uint64_t> counted{0};
    std::uint64_t value = 0;
    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), sizeof(value), false)) return;
    std::memcpy(&value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), sizeof(value));
    const auto samples = value & ~(1ull << 63u);
    if ((value >> 63u) == 0u) notReady.fetch_add(1, std::memory_order_relaxed);
    else if (samples == 0u) zero.fetch_add(1, std::memory_order_relaxed);
    else counted.fetch_add(1, std::memory_order_relaxed);
    const auto total = seen.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (total % 2000u == 0u) std::fprintf(stderr, "[recode-sample-values] %llu dumps: block held before the dump: not ready %llu, ready with 0 samples %llu, ready with samples %llu; last 0x%llx = 0x%016llx\n", static_cast<unsigned long long>(total), static_cast<unsigned long long>(notReady.load()), static_cast<unsigned long long>(zero.load()), static_cast<unsigned long long>(counted.load()), static_cast<unsigned long long>(address), static_cast<unsigned long long>(value));
}

bool PresentsExistingResidents() {
    static const bool presents = !RecordActive();
    return presents;
}

void FlipSource(const Graphics::Context& context, std::uint64_t address, std::uint64_t bytes) {
    Downgrades::NoteFrame();
    auto* table = Resolve::Surfaces();
    if (table != nullptr && RecordActive()) {
        const auto overlapping = table->Overlapping(address, bytes);
        const bool newer = std::ranges::any_of(overlapping, [](const std::shared_ptr<Images::Surface>& record) { return record->gpuNewer; });
        auto& counter = overlapping.empty() ? flipsWithoutRecords : newer ? flipsFromNewRecords : flipsFromOldRecords;
        if (counter.fetch_add(1, std::memory_order_relaxed) == 0u && flipNotes.fetch_add(1, std::memory_order_relaxed) < 8u) {
            std::fprintf(stderr, "[recode-flip] first flip of 0x%llx+0x%llx %s", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), overlapping.empty() ? "with no record" : newer ? "from a GPU-written record" : "over a record that is not GPU-written");
            for (const auto& record : overlapping) std::fprintf(stderr, " [0x%llx+0x%llx %ux%u format %u]", static_cast<unsigned long long>(record->key.address), static_cast<unsigned long long>(record->key.bytes), record->key.width, record->key.height, record->key.format);
            std::fputc(10, stderr);
            if (newer) std::fprintf(stderr, "[recode-flip] SEVERE: this flip is not presented from its GPU-written record; the existing presenter shows guest memory\n");
        }
        if (overlapping.empty() && Downgrades::Active() && flipMemoryNotes.fetch_add(1, std::memory_order_relaxed) < 6u) {
            std::array<std::uint32_t, 4> head{};
            std::array<std::uint32_t, 4> middle{};
            const auto* base = reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(address));
            const bool readable = GuestMemory::Accessible(base, sizeof(head), false) && GuestMemory::Accessible(base + bytes / 2u, sizeof(middle), false);
            if (readable) {
                std::memcpy(head.data(), base, sizeof(head));
                std::memcpy(middle.data(), base + bytes / 2u, sizeof(middle));
            }
            auto& pages = MemoryCore::Get().Pages();
            std::fprintf(stderr, "[recode-flip] flip without a record at %.1f s: memory %s head %08x %08x %08x %08x middle %08x %08x %08x %08x; GPU-written %d, GPU-owned pages %zu\n", static_cast<double>(elapsed(processStart())) / 1e9, readable ? "readable" : "unreadable", head[0], head[1], head[2], head[3], middle[0], middle[1], middle[2], middle[3], pages.GpuWrittenIn(address, bytes) ? 1 : 0, pages.GpuOwnedIn(address, bytes).size());
        }
    }
    static_cast<void>(context);
}

void NoteKernel(Kernel kernel) {
    (kernel == Kernel::Fill ? recordedFills : recordedCopies).fetch_add(1, std::memory_order_relaxed);
}

bool IdleStores() {
    static const bool idle = !RecordActive() || std::getenv("APS5_RECODE_IDLE_STORE") != nullptr;
    return idle;
}

bool NeedsIndirectPrepatch(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    if (!RecordActive()) return false;
    return shared().NeedsIndirectPrepatch(context, draw, parameters);
}

void PrepatchIndirectArguments(const Context& context, std::span<const IndirectPrepatchItem> items) {
    if (!RecordActive()) return;
    shared().PrepatchIndirectArguments(context, items);
}

bool RecordPrecheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads, std::string& reason) {
    return shared().Precheck(draw, parameters, &reads, reason);
}

bool RecordPrecheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason) {
    return shared().Precheck(draw, parameters, nullptr, reason);
}

bool RecordResolved(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason) {
    const auto costStarted = Downgrades::CostStart();
    std::array<std::uint64_t, 12> parts{};
    if (costStarted != 0) std::copy(shared().RecordSplits().begin(), shared().RecordSplits().end(), parts.begin());
    const auto passesBefore = costStarted != 0 ? shared().PassCounts() : std::pair<std::uint64_t, std::uint64_t>{};
    const bool recorded = shared().Record(context, draw, parameters, reason);
    if (costStarted != 0 && !draw.stages.empty()) {
        std::uint64_t inside = 0;
        for (std::size_t part = 0; part < 9; ++part) {
            const auto now = shared().RecordSplits()[part];
            parts[part] = now >= parts[part] ? now - parts[part] : 0;
            inside += parts[part];
        }
        const auto whole = Downgrades::CostStart() - costStarted;
        parts[9] = whole > inside ? whole - inside : 0;
        const auto passesAfter = shared().PassCounts();
        parts[10] = passesAfter.first >= passesBefore.first ? passesAfter.first - passesBefore.first : 0;
        parts[11] = passesAfter.second >= passesBefore.second ? passesAfter.second - passesBefore.second : 0;
        Downgrades::NoteCost(draw.stages.back().program.codeAddress, Downgrades::Cost::Record, costStarted, parts.data(), parts.size());
    }
    return recorded;
}

bool RecordColorMetadataPass(const Context& context, const Graphics::ColorMetadataPass& pass, std::string& reason) {
    return shared().RecordColorMetadataPass(context, pass, reason);
}

void NoteRecordFrame() {
    if (!RecordPlans::Enabled()) return;
    shared().NoteRecordFrame();
}

bool RunNotesPending() {
    return pendingRunNotes().load(std::memory_order_acquire);
}

void NoteLoopItem(std::uint32_t queue, std::uint64_t run, bool operation) {
    if (!RunNotesPending()) return;
    shared().NoteLoopItem(queue, run, operation);
}

void FlushRunNotes() {
    if (!RunNotesPending()) return;
    shared().FlushRunNotes();
}

void PrebuildDraw(const Context& context, const Resolve::ResolvedDraw& draw) {
    if (!RecordActive()) return;
    shared().PrebuildDraw(context, draw);
}

bool RecordDrawPipelinePending(const Context& context, const Resolve::ResolvedDraw& draw) {
    if (!RecordActive()) return false;
    return shared().DrawPipelinePending(context, draw);
}

bool RecordDispatchPrecheck(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::string& reason) {
    return shared().DispatchPrecheck(context, owner, dispatch, reason);
}

bool RecordDispatchPipelinePending(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch) {
    return shared().DispatchPipelinePending(context, owner, dispatch);
}

bool RecordDispatch(const Context& context, const Resolve::ResolvedDraw& dispatch, const std::array<std::uint32_t, 3>& groups, std::string& reason) {
    const auto started = TickClock::now();
    const auto costStarted = Downgrades::CostStart();
    const bool recorded = shared().RecordDispatch(context, dispatch, groups, reason);
    if (costStarted != 0 && !dispatch.stages.empty()) Downgrades::NoteCost(dispatch.stages.back().program.codeAddress, Downgrades::Cost::Record, costStarted);
    StageCosts::Note(StageCosts::Stage::Record, elapsed(started));
    return recorded;
}

void PrebuildDispatch(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch) {
    static const bool prebuilds = std::getenv("APS5_RECODE_NO_PIPELINE_PREBUILD") == nullptr;
    if (!prebuilds || !RecordActive()) return;
    shared().Prebuild(context, owner, dispatch);
}

void RefuseUnrecorded(std::string_view work, std::uint64_t codeAddress, std::string_view reason) {
    if (!RecordActive()) return;
    if (!reason.empty()) {
        Downgrades::RefuseExistingPath(codeAddress, work, reason);
        return;
    }
    const auto refusal = Resolve::TakeRefusal();
    if (refusal == "no device" || (refusal.empty() && Resolve::Surfaces() == nullptr)) return;
    Downgrades::RefuseExistingPath(codeAddress, work, refusal.empty() ? std::string("not resolved in time") : "resolve refused it: " + refusal);
}

void ProbeExistingWrites(Graphics::Recorder& recorder, std::uint64_t codeAddress, std::span<const std::pair<std::uint64_t, std::uint64_t>> writes, std::span<const std::pair<std::uint64_t, std::uint64_t>> reads) {
    if (RecordActive() || writes.empty() || !probesOutput(codeAddress) || !outputProbeDue(codeAddress)) return;
    const auto print = [&](std::uint64_t begin, std::uint64_t end, const char* where) {
        if (end <= begin || end - begin > OutputProbeLimitBytes) return;
        recorder.OnComplete([codeAddress, address = begin, size = end - begin, where] {
            if (!GuestMemory::Accessible(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(size), false)) return;
            printOutput(codeAddress, where, address, std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(size)));
        });
    };
    for (const auto& [begin, end] : writes) print(begin, end, "old-path");
    if (!probesInputs()) return;
    for (const auto& [begin, end] : reads) {
        if (std::ranges::any_of(writes, [&](const auto& write) { return write.first < end && begin < write.second; })) continue;
        print(begin, end, "old-path-input");
    }
}

void NoteExistingDraw(std::uint64_t firstCode, std::uint64_t lastCode, const Pm4::DrawParameters& parameters) {
    Downgrades::NoteDrawWork(firstCode, lastCode, static_cast<std::uint64_t>(parameters.indexCount) * std::max(parameters.instanceCount, 1u), static_cast<bool>(parameters.indirect));
}

void NoteExistingDispatch(std::uint64_t codeAddress, std::uint64_t arguments, std::uint64_t groups) {
    if (!Downgrades::Active()) return;
    Downgrades::Note(codeAddress, Downgrades::Kind::ExistingPath, 0, "dispatch on the existing path");
    if (arguments == 0u) {
        Downgrades::NoteWork(codeAddress, Downgrades::Work::Dispatch, groups);
        return;
    }
    if (!GuestMemory::Accessible(reinterpret_cast<const std::byte*>(arguments), 3u * sizeof(std::uint32_t), false)) return;
    std::uint32_t counts[3] = {};
    std::memcpy(counts, reinterpret_cast<const void*>(arguments), sizeof(counts));
    Downgrades::NoteWork(codeAddress, Downgrades::Work::IndirectDispatch, 0);
    Downgrades::NoteGroups(codeAddress, static_cast<std::uint64_t>(counts[0]) * counts[1] * counts[2]);
}

std::string RecordLine() {
    return shared().Line();
}

}
